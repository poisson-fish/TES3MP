#include "character_construction.hpp"
#include "door_tests.hpp"
#include "environment_tests.hpp"
#include "loadout.hpp"
#include "placement_tests.hpp"

#include <tes3mp/test_support/test_runner.hpp>

#include <components/esm/records.hpp>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/formatversion.hpp>
#include <components/files/conversion.hpp>

#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace TES3MP::Native::Testing
{
    const std::filesystem::path& integrationConfigDir();
    std::filesystem::path integrationSettingsFile();
    std::filesystem::path freshIntegrationScratch(std::string_view tag);

    void checkMeleePresentation(const std::filesystem::path&, const std::filesystem::path&, bool, bool);
    void checkCastPresentation(const std::filesystem::path&, const std::filesystem::path&);
    void checkCustomBodyResources(const std::filesystem::path&, const std::filesystem::path&);
}

namespace
{
    void require(bool condition, const char* message)
    {
        if (!condition)
            throw std::runtime_error(message);
    }

    struct ScopedScratch
    {
        std::filesystem::path path;
        explicit ScopedScratch(std::string_view tag)
            : path(TES3MP::Native::Testing::freshIntegrationScratch(tag))
        {
        }
        ~ScopedScratch()
        {
            std::error_code ignored;
            std::filesystem::remove_all(path, ignored);
        }
    };

    template <class T>
    T record(std::string_view id)
    {
        T result;
        result.blank();
        result.mId = ESM::RefId::stringRefId(id);
        return result;
    }

    template <class T>
    void writeRecord(ESM::ESMWriter& writer, const T& value, bool deleted = false)
    {
        writer.startRecord(T::sRecordId, value.mRecordFlags);
        value.save(writer, deleted);
        writer.endRecord(T::sRecordId);
    }

    void writePlugin(
        const std::filesystem::path& path, bool master, const std::function<void(ESM::ESMWriter&)>& body)
    {
        std::ofstream stream(path, std::ios::binary);
        stream.exceptions(std::ios::badbit | std::ios::failbit);
        ToUTF8::Utf8Encoder encoder(ToUTF8::calculateEncoding("win1251"));
        ESM::ESMWriter writer;
        writer.setVersion();
        writer.setType(master ? 1 : 0);
        writer.setFormatVersion(ESM::DefaultFormatVersion);
        writer.setEncoder(&encoder);
        writer.setAuthor("TES3MP synthetic test");
        writer.setDescription("");
        writer.setRecordCount(0);
        if (!master)
            writer.addMaster("bAsE.eSm", 0);
        writer.save(stream);
        body(writer);
        writer.close();
    }

    void writeConfig(const std::filesystem::path& path, std::string_view text)
    {
        std::ofstream stream(path);
        stream.exceptions(std::ios::badbit | std::ios::failbit);
        stream << text;
    }

    void writeLayeredFixture(const std::filesystem::path& root)
    {
        for (const char* dir : { "low", "high", "local", "extra", "userdata" })
            std::filesystem::create_directories(root / dir);
        writeConfig(root / "openmw.cfg",
            "replace=data\nreplace=content\ndata=low\ncontent=Base.esm\n"
            "config=extra\nuser-data=userdata\n");
        writeConfig(root / "extra/openmw.cfg",
            "data=../high\ndata-local=../local\nencoding=win1251\n"
            "content=empty.omwscripts\ncontent=Patch.esp\n");
        writeConfig(root / "local/empty.omwscripts", "# Synthetic; stored, never executed\n");
        writePlugin(root / "low/Base.esm", true, [](ESM::ESMWriter& writer) {
            writeRecord(writer, record<ESM::Class>("test_class"));
            writeRecord(writer, record<ESM::Race>("test_race"));
            auto item = record<ESM::Miscellaneous>("MiXeD_Item");
            item.mName = "base";
            item.mData.mValue = 10;
            writeRecord(writer, item);
            item.mId = ESM::RefId::stringRefId("ignored_override");
            writeRecord(writer, item);
            item.mId = ESM::RefId::stringRefId("deleted_item");
            writeRecord(writer, item);
            auto gmst = record<ESM::GameSetting>("fTestSetting");
            gmst.mValue = ESM::Variant(1.0f);
            writeRecord(writer, gmst);

            auto effect = record<ESM::MagicEffect>("RestoreHealth");
            writeRecord(writer, effect);
            auto spell = record<ESM::Spell>("normalized_spell");
            ESM::ENAMstruct valid{};
            valid.mEffectID = ESM::MagicEffect::RestoreHealth;
            valid.mSkill = ESM::Skill::Block;
            valid.mAttribute = ESM::Attribute::Strength;
            valid.mRange = 2;
            valid.mArea = 7;
            valid.mDuration = 13;
            valid.mMagnMin = 5;
            valid.mMagnMax = 9;
            ESM::ENAMstruct missing{};
            missing.mEffectID = ESM::MagicEffect::FireDamage;
            spell.mEffects.populate({ missing, valid });
            writeRecord(writer, spell);
            auto enchantment = record<ESM::Enchantment>("normalized_enchantment");
            enchantment.mEffects = spell.mEffects;
            writeRecord(writer, enchantment);
        });
        for (const auto& [directory, value] : { std::pair{ "low", 20 }, { "high", 30 }, { "local", 40 } })
        {
            writePlugin(root / directory / "Patch.esp", false, [value](ESM::ESMWriter& writer) {
                auto item = record<ESM::Miscellaneous>("mixed_ITEM");
                item.mName = "\xd0\x9c\xd0\xb5\xd1\x87";
                item.mData.mValue = value;
                writeRecord(writer, item);
                item.mId = ESM::RefId::stringRefId("ignored_override");
                item.mRecordFlags = ESM::FLAG_Ignored;
                writeRecord(writer, item);
                item.mId = ESM::RefId::stringRefId("deleted_item");
                item.mRecordFlags = 0;
                writeRecord(writer, item, true);
                auto gmst = record<ESM::GameSetting>("FTESTSETTING");
                gmst.mValue = ESM::Variant(2.5f);
                writeRecord(writer, gmst);
            });
        }
    }

    void checkInvalidLoadout(std::string_view tag, const std::function<void(const std::filesystem::path&)>& mutate,
        std::string_view expectedError)
    {
        ScopedScratch scratch(tag);
        writeLayeredFixture(scratch.path);
        mutate(scratch.path);
        const std::string directory = Files::pathToUnicodeString(scratch.path);
        const char* args[] = { "native-test", "--config", directory.c_str(), "--replace", "config" };
        bool failed = false;
        try
        {
            const auto options = TES3MP::Native::readLoadoutOptions(5, args);
            TES3MP::Native::Loadout loadout(options);
            (void)loadout;
        }
        catch (const std::exception& error)
        {
            failed = true;
            require(expectedError.empty() || std::string_view(error.what()).find(expectedError) != std::string_view::npos,
                "unexpected load failure reason");
        }
        require(failed, "invalid loadout accepted");
    }
}

TES3MP_TEST_CASE("native.integration.loadout.layered")
{
    ScopedScratch scratch("layered");
    writeLayeredFixture(scratch.path);
    const std::string directory = Files::pathToUnicodeString(scratch.path);
    const char* args[] = { "native-test", "--config", directory.c_str(), "--replace", "config" };
    const auto options = TES3MP::Native::readLoadoutOptions(5, args);
    require(options.mEncoding == "win1251", "nested config encoding not applied");
    require(options.mContent == std::vector<std::string>({ "Base.esm", "empty.omwscripts", "Patch.esp" }),
        "OpenMW composing content order changed");
    TES3MP::Native::Loadout loadout(options);
    const auto& store = loadout.store();
    const auto& items = store.get<ESM::Miscellaneous>();
    require(items.getSize() == 2, "winning/deleted/ignored item count mismatch");
    const auto* item = items.find(ESM::RefId::stringRefId("mixed_item"));
    require(item->mData.mValue == 40, "data-local or override priority mismatch");
    require(item->mName == "\xd0\x9c\xd0\xb5\xd1\x87", "engine encoding mismatch");
    require(items.find(ESM::RefId::stringRefId("ignored_override"))->mData.mValue == 10,
        "ignored record replaced its predecessor");
    require(items.search(ESM::RefId::stringRefId("deleted_item")) == nullptr, "deleted record survived");
    require(store.get<ESM::GameSetting>().find("ftestsetting")->mValue.getFloat() == 2.5f,
        "case-insensitive GMST override mismatch");
    for (const auto* effects : { &store.get<ESM::Spell>().find(ESM::RefId::stringRefId("normalized_spell"))->mEffects,
             &store.get<ESM::Enchantment>().find(ESM::RefId::stringRefId("normalized_enchantment"))->mEffects })
    {
        require(effects->mList.size() == 1, "engine did not remove missing magic effect");
        require(effects->mList.front().mData.mSkill.empty() && effects->mList.front().mData.mAttribute.empty(),
            "engine did not normalize effect arguments");
    }
}

TES3MP_TEST_CASE("native.integration.loadout.missing_content")
{
    checkInvalidLoadout(
        "missing-content",
        [](const std::filesystem::path& root) {
            writeConfig(root / "extra/openmw.cfg", "replace=content\ncontent=missing.esm\n");
        },
        "not found");
}

TES3MP_TEST_CASE("native.integration.loadout.master_order")
{
    checkInvalidLoadout(
        "master-order",
        [](const std::filesystem::path& root) {
            writeConfig(root / "extra/openmw.cfg", "replace=content\ncontent=Patch.esp\ncontent=Base.esm\n");
        },
        "not available or has been loaded in the wrong order");
}

TES3MP_TEST_CASE("native.integration.loadout.truncated")
{
    checkInvalidLoadout(
        "truncated",
        [](const std::filesystem::path& root) {
            const auto file = root / "local/Patch.esp";
            std::filesystem::resize_file(file, std::filesystem::file_size(file) - 2);
        },
        "");
}

TES3MP_TEST_CASE("native.integration.loadout.tes4")
{
    checkInvalidLoadout(
        "tes4", [](const std::filesystem::path& root) { writeConfig(root / "local/Patch.esp", "TES4"); },
        "supports TES3 only");
}

TES3MP_TEST_CASE("native.integration.loadout.character_appearances")
{
    using namespace TES3MP;
    const std::string cfg = Native::Testing::integrationConfigDir().string();
    const char* options[]{ "character-appearances", "--config", cfg.c_str() };
    Native::Loadout loadout(Native::readLoadoutOptions(3, options));
    const auto zero = Turn32::fromValue(0);
    const Transform spawn{ CellId::interior(CellSpaceId::fromValue(DerivedInteriorCellSpaceTag | 1).value()),
        Position3(0, 0, 0), { zero, zero, zero } };
    std::array<std::byte, ContentManifestIdBytes> testBinding;
    testBinding.fill(std::byte{ 1 });
    const auto catalog = Native::discoverNativeCharacterContent(
        ContentManifestId::fromBytes(testBinding).value(), spawn, spawn, {}, loadout.store());
    require(bool(catalog), "Winning character catalog rejected");
    std::optional<ClassRecordId> cls;
    std::optional<BirthsignRecordId> sign;
    for (const auto& r : loadout.store().get<ESM::Class>())
        if (auto id = ClassRecordId::fromValue(*characterRecordId(r.mId.getRefIdString())); catalog->find(*id))
        {
            cls = id;
            break;
        }
    for (const auto& r : loadout.store().get<ESM::BirthSign>())
        if (auto id = BirthsignRecordId::fromValue(*characterRecordId(r.mId.getRefIdString())); catalog->find(*id))
        {
            sign = id;
            break;
        }
    require(cls && sign, "Winning class/birthsign unavailable");
    ESM::NPC base;
    base.blank();
    std::size_t races = 0;
    std::size_t cases = 0;
    for (const auto& r : loadout.store().get<ESM::Race>())
    {
        const auto* race = catalog->find(RaceRecordId::fromValue(*characterRecordId(r.mId.getRefIdString())).value());
        if (!race)
            continue;
        ++races;
        for (const auto sex : { CharacterSex::Female, CharacterSex::Male })
        {
            std::vector<CharacterAppearance> choices;
            for (const auto& appearance : race->appearances)
                if (appearance.sex == sex)
                    choices.push_back(appearance);
            if (choices.empty())
                continue;
            for (const auto appearance : { choices.front(), choices.back() })
            {
                auto profile = CharacterProfile::fresh();
                for (CharacterCreationChoice choice : { CharacterCreationChoice{ SetCharacterName{ "Appearance check" } },
                         CharacterCreationChoice{ SetCharacterAppearance{ appearance } },
                         CharacterCreationChoice{ SetCharacterClass{ *cls } },
                         CharacterCreationChoice{ SetCharacterBirthsign{ *sign } },
                         CharacterCreationChoice{ CompleteCharacterCreation{} } })
                {
                    auto changed = applyCharacterCreation(profile, *catalog, { profile.revision(), std::move(choice) });
                    require(std::holds_alternative<CharacterProfile>(changed), "Winning appearance completion rejected");
                    profile = std::get<CharacterProfile>(std::move(changed));
                }
                const auto constructed = Native::constructNativeCharacter(profile, base, loadout.store());
                require(constructed.body.isMale() == (sex == CharacterSex::Male) && constructed.body.mRace == r.mId
                        && constructed.body.mInventory.mList.empty(),
                    "Winning body assembly changed sex/race or inherited items");
                ++cases;
            }
        }
    }
    require(races > 0 && cases > 0, "No winning race appearances verified");
}

TES3MP_TEST_CASE("native.integration.environment.clock")
{
    ScopedScratch scratch("env-clock");
    TES3MP::Native::Testing::checkEnvironment(scratch.path, "environment-clock");
}
TES3MP_TEST_CASE("native.integration.environment.weather")
{
    ScopedScratch scratch("env-weather");
    TES3MP::Native::Testing::checkEnvironment(scratch.path, "environment-weather");
}
TES3MP_TEST_CASE("native.integration.environment.durability")
{
    ScopedScratch scratch("env-durability");
    TES3MP::Native::Testing::checkEnvironment(scratch.path, "environment-durability");
}
TES3MP_TEST_CASE("native.integration.environment.sun")
{
    ScopedScratch scratch("env-sun");
    TES3MP::Native::Testing::checkEnvironment(scratch.path, "environment-sun");
}
TES3MP_TEST_CASE("native.integration.environment.loadout")
{
    TES3MP::Native::Testing::checkEnvironmentLoadout(TES3MP::Native::Testing::integrationConfigDir());
}

TES3MP_TEST_CASE("native.integration.door.ordinary") { TES3MP::Native::Testing::checkOrdinaryDoor(); }
TES3MP_TEST_CASE("native.integration.door.codec") { TES3MP::Native::Testing::checkDoorCodec(); }
TES3MP_TEST_CASE("native.integration.door.placed")
{
    ScopedScratch scratch("placed-door");
    TES3MP::Native::Testing::checkPlacedDoor(scratch.path);
}
TES3MP_TEST_CASE("native.integration.door.loadout")
{
    TES3MP::Native::Testing::checkDoorLoadout(TES3MP::Native::Testing::integrationConfigDir(), {});
}

TES3MP_TEST_CASE("native.integration.placement.item") { TES3MP::Native::Testing::checkItemPlacement(); }
TES3MP_TEST_CASE("native.integration.placement.scene_admission")
{
    ScopedScratch scratch("scene-admission");
    TES3MP::Native::Testing::checkSceneAdmission(scratch.path, TES3MP::Native::Testing::integrationConfigDir());
}

TES3MP_TEST_CASE("native.integration.presentation.cast")
{
    TES3MP::Native::Testing::checkCastPresentation(
        TES3MP::Native::Testing::integrationConfigDir(), TES3MP::Native::Testing::integrationSettingsFile());
}
TES3MP_TEST_CASE("native.integration.presentation.melee")
{
    TES3MP::Native::Testing::checkMeleePresentation(TES3MP::Native::Testing::integrationConfigDir(),
        TES3MP::Native::Testing::integrationSettingsFile(), false, false);
}
TES3MP_TEST_CASE("native.integration.presentation.knockout")
{
    TES3MP::Native::Testing::checkMeleePresentation(TES3MP::Native::Testing::integrationConfigDir(),
        TES3MP::Native::Testing::integrationSettingsFile(), true, false);
}
TES3MP_TEST_CASE("native.integration.presentation.npc_action")
{
    TES3MP::Native::Testing::checkMeleePresentation(TES3MP::Native::Testing::integrationConfigDir(),
        TES3MP::Native::Testing::integrationSettingsFile(), false, true);
}
TES3MP_TEST_CASE("native.integration.presentation.custom_body_resources")
{
    TES3MP::Native::Testing::checkCustomBodyResources(
        TES3MP::Native::Testing::integrationConfigDir(), TES3MP::Native::Testing::integrationSettingsFile());
}
