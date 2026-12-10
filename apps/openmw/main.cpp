#include <components/debug/debugging.hpp>
#include <components/fallback/fallback.hpp>
#include <components/fallback/validate.hpp>
#include <components/files/configurationmanager.hpp>
#include <components/misc/osgpluginchecker.hpp>
#include <components/misc/rng.hpp>
#include <components/platform/platform.hpp>
#include <components/version/version.hpp>

#ifndef OPENMW_VR
#include "mwbase/environment.hpp"
#include "mwbase/windowmanager.hpp"
#endif
#include "mwgui/debugwindow.hpp"

#include "engine.hpp"
#include "options.hpp"
#include "tes3mp/client_connection.hpp"
#ifndef OPENMW_VR
#include "tes3mp/desktop_providers.hpp"
#ifdef TES3MP_OPENMW_DESKTOP_AUTOMATION
#include "tes3mp/desktop_automation.hpp"
#endif
#endif

#include <boost/program_options/variables_map.hpp>

#if defined(_WIN32)
#include <components/misc/windows.hpp>
// makes __argc and __argv available on windows
#include <cstdlib>

extern "C" __declspec(dllexport) DWORD AmdPowerXpressRequestHighPerformance = 0x00000001;
#endif

#include <charconv>
#include <filesystem>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <variant>

#if (defined(__APPLE__) || defined(__linux) || defined(__unix) || defined(__posix))
#include <unistd.h>
#endif

/**
 * \brief Parses application command line and calls \ref Cfg::ConfigurationManager
 * to parse configuration files.
 *
 * Results are directly written to \ref Engine class.
 *
 * \retval true - Everything goes OK
 * \retval false - Error
 */
namespace
{
#ifndef OPENMW_VR
    const char* describe(TES3MP::OpenMWAdapter::ConnectionStatus status) noexcept
    {
        using Status = TES3MP::OpenMWAdapter::ConnectionStatus;
        switch (status)
        {
            case Status::ProtocolRejected:
                return "server sent an invalid or unexpected protocol message";
            case Status::ProtocolVersionMismatch:
                return "client and server protocol versions are incompatible";
            case Status::RequiredCapabilityMissing:
                return "server does not support a capability required by this client";
            case Status::ContentManifestMismatch:
                return "client and server content manifests do not match";
            case Status::AuthenticationRejected:
                return "server denied authentication";
            case Status::AuthenticationUnavailable:
                return "server authentication is temporarily unavailable";
            case Status::TimedOut:
                return "connection timed out";
            case Status::TransportFailed:
                return "network transport failed";
            case Status::Disconnected:
                return "server disconnected";
            case Status::Reconnecting:
                return "server disconnected; attempting session resume";
            case Status::Resumed:
                return "session resumed";
            case Status::ResumeFailed:
                return "session resume failed";
            case Status::ContentMappingFailed:
                return "desktop fixture content mapping is invalid";
            case Status::PresentationFailed:
                return "remote player presentation failed";
        }
        return "unknown connection failure";
    }
#endif

    const char* describe(TES3MP::OpenMWAdapter::ClientCompositionFailure failure) noexcept
    {
        using Failure = TES3MP::OpenMWAdapter::ClientCompositionFailure;
        switch (failure)
        {
            case Failure::ProvidersUnavailable:
                return "this build has no approved multiplayer providers";
            case Failure::InvalidEndpoint:
                return "tes3mp-host or tes3mp-port is invalid";
            case Failure::InvalidTimeout:
                return "tes3mp-timeout-ms must be between 1 and 60000";
            case Failure::CredentialReadFailed:
                return "tes3mp-password-file could not be read";
            case Failure::CredentialRejected:
                return "tes3mp-password-file exceeds the credential limit";
            case Failure::TransportUnavailable:
                return "this build has no usable multiplayer transport";
            case Failure::RuntimeUnavailable:
                return "multiplayer runtime initialization failed";
            case Failure::ConnectionRejected:
                return "the connection could not be started";
        }
        return "unknown startup failure";
    }

#ifndef OPENMW_VR
    class MultiplayerStatus final : public TES3MP::OpenMWAdapter::ConnectionStatusProvider
    {
        void report(TES3MP::OpenMWAdapter::ConnectionStatus status) noexcept override
        {
            using Status = TES3MP::OpenMWAdapter::ConnectionStatus;
            const std::string prefix = status == Status::Reconnecting || status == Status::Resumed
                ? "TES3MP connection status: "
                : "TES3MP connection stopped: ";
            const std::string message = prefix + describe(status);
            Log(Debug::Error) << message;
            try
            {
                MWBase::Environment::get().getWindowManager()->messageBox(message);
            }
            catch (...)
            {
                Log(Debug::Error) << "TES3MP connection status could not be shown in the OpenMW UI";
            }
        }
    };
#endif
}

bool parseOptions(int argc, char** argv, OMW::Engine& engine, Files::ConfigurationManager& cfgMgr
#ifndef OPENMW_VR
    ,
    TES3MP::OpenMWAdapter::DesktopSemanticInput& multiplayerInput,
    TES3MP::OpenMWAdapter::DesktopPresentation& multiplayerPresentation,
    TES3MP::OpenMWAdapter::ConnectionStatusProvider& multiplayerStatus,
    TES3MP::OpenMWAdapter::MovementMetricSink& multiplayerMovementMetrics
#ifdef TES3MP_OPENMW_DESKTOP_AUTOMATION
    ,
    std::unique_ptr<TES3MP::OpenMWAdapter::DesktopAutomation>& multiplayerAutomation
#endif
#endif
)
{
    // Create a local alias for brevity
    namespace bpo = boost::program_options;
    typedef std::vector<std::string> StringsVector;

    bpo::options_description desc = OpenMW::makeOptionsDescription();
    bpo::variables_map variables;

    Files::parseArgs(argc, argv, variables, desc);
    bpo::notify(variables);

    if (variables.count("help"))
    {
        Debug::getRawStdout() << desc << std::endl;
        return false;
    }

    if (variables.count("version"))
    {
        Debug::getRawStdout() << Version::getOpenmwVersionDescription() << std::endl;
        return false;
    }

    cfgMgr.processPaths(variables, std::filesystem::current_path());

    cfgMgr.readConfiguration(variables, desc);

    Debug::setupLogging(cfgMgr.getLogPath(), "OpenMW");
    Log(Debug::Info) << Version::getOpenmwVersionDescription();

    Settings::Manager::load(cfgMgr);

    MWGui::DebugWindow::startLogRecording();

    engine.setGrabMouse(!variables["no-grab"].as<bool>());

    // Font encoding settings
    std::string encoding(variables["encoding"].as<std::string>());
    Log(Debug::Info) << ToUTF8::encodingUsingMessage(encoding);
    engine.setEncoding(ToUTF8::calculateEncoding(encoding));

    Files::PathContainer dataDirs(asPathContainer(variables["data"].as<Files::MaybeQuotedPathContainer>()));

    Files::PathContainer::value_type local(variables["data-local"]
            .as<Files::MaybeQuotedPathContainer::value_type>()
            .u8string()); // This call to u8string is redundant, but required to
                          // build on MSVC 14.26 due to implementation bugs.
    if (!local.empty())
        dataDirs.push_back(std::move(local));

    cfgMgr.filterOutNonExistingPaths(dataDirs);

    engine.setResourceDir(variables["resources"]
            .as<Files::MaybeQuotedPath>()
            .u8string()); // This call to u8string is redundant, but required to build on MSVC 14.26
                          // due to implementation bugs.
    engine.setDataDirs(dataDirs);

    // fallback archives
    StringsVector archives = variables["fallback-archive"].as<StringsVector>();
    for (StringsVector::const_iterator it = archives.begin(); it != archives.end(); ++it)
    {
        engine.addArchive(*it);
    }

    StringsVector content = variables["content"].as<StringsVector>();
    if (content.empty())
    {
        Log(Debug::Error) << "No content file given (esm/esp, nor omwgame/omwaddon). Aborting...";
        return false;
    }
    engine.addContentFile("builtin.omwscripts");
    std::set<std::string> contentDedupe{ "builtin.omwscripts" };
    for (const auto& contentFile : content)
    {
        if (!contentDedupe.insert(contentFile).second)
        {
            Log(Debug::Error) << "Content file specified more than once: " << contentFile << ". Aborting...";
            return false;
        }
    }

    for (auto& file : content)
    {
        engine.addContentFile(file);
    }

    StringsVector groundcover = variables["groundcover"].as<StringsVector>();
    for (auto& file : groundcover)
    {
        engine.addGroundcoverFile(file);
    }

    if (variables.count("lua-scripts"))
    {
        Log(Debug::Warning) << "Lua scripts have been specified via the old lua-scripts option and will not be loaded. "
                               "Please update them to a version which uses the new omwscripts format.";
    }

    // startup-settings
    engine.setCell(variables["start"].as<std::string>());
    engine.setSkipMenu(variables["skip-menu"].as<bool>(), variables["new-game"].as<bool>());
    if (!variables["skip-menu"].as<bool>() && variables["new-game"].as<bool>())
        Log(Debug::Warning) << "Warning: new-game used without skip-menu -> ignoring it";

    // scripts
    engine.setCompileAll(variables["script-all"].as<bool>());
    engine.setCompileAllDialogue(variables["script-all-dialogue"].as<bool>());
    engine.setScriptConsoleMode(variables["script-console"].as<bool>());
    engine.setStartupScript(variables["script-run"].as<std::string>());
    engine.setWarningsMode(variables["script-warn"].as<int>());
    engine.setSaveGameFile(variables["load-savegame"].as<Files::MaybeQuotedPath>().u8string());

    // other settings
    Fallback::Map::init(variables["fallback"].as<Fallback::FallbackMap>().mMap);
    engine.setSoundUsage(!variables["no-sound"].as<bool>());
    engine.setActivationDistanceOverride(variables["activate-dist"].as<int>());
    engine.enableFontExport(variables["export-fonts"].as<bool>());
    engine.setRandomSeed(variables["random-seed"].as<unsigned int>());

    if (variables["tes3mp-enable"].as<bool>())
    {
        const auto manifestId
            = TES3MP::ContentManifestId::fromHex(variables["tes3mp-content-manifest-id"].as<std::string>());
        const auto cellSpacesText = variables["tes3mp-content-cell-spaces"].as<std::string>();
        const auto allowedCellsText = variables["tes3mp-content-allowed-cells"].as<std::string>();
        const bool openWorld = (cellSpacesText == "auto" && allowedCellsText == "auto");
        const auto cellSpaces = openWorld ? std::nullopt : TES3MP::parseCellSpaceDeclarations(cellSpacesText);
        const auto allowedCells = openWorld ? std::nullopt : TES3MP::parseContentCells(allowedCellsText);
        const auto appearanceId
            = TES3MP::AppearanceId::fromValue(variables["tes3mp-content-appearance-id"].as<unsigned long long>());
        const auto movementProfile
            = TES3MP::parseMovementProfile(variables["tes3mp-content-movement-profile"].as<std::string>());
        const auto contentManifest = [&]() -> std::optional<TES3MP::ContentManifest> {
            if (!manifestId || !appearanceId || !movementProfile)
                return std::nullopt;
            if (openWorld)
                return TES3MP::ContentManifest::createOpenWorld(
                    *manifestId, TES3MP::CellSpaceId::fromValue(1).value(), *appearanceId, *movementProfile);
            if (!cellSpaces || !allowedCells)
                return std::nullopt;
            return TES3MP::ContentManifest::create(
                *manifestId, *cellSpaces, *allowedCells, *appearanceId, *movementProfile);
        }();
        if (!contentManifest)
        {
            Log(Debug::Error) << "TES3MP startup failed: content manifest identity is invalid";
            return false;
        }
#ifndef OPENMW_VR
        std::vector<TES3MP::OpenMWAdapter::DesktopCellSpaceMapping> localMappings;
        if (!openWorld)
        {
            for (const auto& entry : variables["tes3mp-content-cell-space-map"].as<StringsVector>())
            {
                const auto equal = entry.find('=');
                std::uint64_t rawId = 0;
                const auto parsed = equal == std::string::npos
                    ? std::from_chars_result{}
                    : std::from_chars(entry.data(), entry.data() + equal, rawId);
                const auto id = equal != std::string::npos && parsed.ec == std::errc{}
                        && parsed.ptr == entry.data() + equal
                    ? TES3MP::CellSpaceId::fromValue(rawId)
                    : std::nullopt;
                const auto declaration = id
                    ? std::ranges::lower_bound(contentManifest->cellSpaces(), *id, {}, &TES3MP::CellSpaceDeclaration::id)
                    : contentManifest->cellSpaces().end();
                if (!id || declaration == contentManifest->cellSpaces().end() || declaration->id != *id)
                {
                    Log(Debug::Error) << "TES3MP startup failed: invalid content cell-space mapping";
                    return false;
                }
                localMappings.push_back({ *id, declaration->kind, entry.substr(equal + 1) });
            }
        }
        std::vector<TES3MP::OpenMWAdapter::DesktopActorPrototypeMapping> actorMappings;
        for (const auto& entry : variables["tes3mp-content-actor-prototype-map"].as<StringsVector>())
        {
            const auto equal = entry.find('=');
            std::uint64_t rawId = 0;
            const auto parsed = equal == std::string::npos ? std::from_chars_result{}
                                                           : std::from_chars(entry.data(), entry.data() + equal, rawId);
            const auto id = equal != std::string::npos && parsed.ec == std::errc{} && parsed.ptr == entry.data() + equal
                ? TES3MP::ActorPrototypeId::fromValue(rawId)
                : std::nullopt;
            if (!id || equal + 1 == entry.size())
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid actor prototype mapping";
                return false;
            }
            actorMappings.push_back({ *id, entry.substr(equal + 1) });
        }
        std::vector<TES3MP::OpenMWAdapter::DesktopInteractiveObjectMapping> interactiveObjectMappings;
        for (const auto& entry : variables["tes3mp-content-interactive-object-map"].as<StringsVector>())
        {
            const auto equal = entry.find('=');
            std::uint64_t rawId = 0;
            const auto parsed = equal == std::string::npos ? std::from_chars_result{}
                                                           : std::from_chars(entry.data(), entry.data() + equal, rawId);
            const auto id = equal != std::string::npos && parsed.ec == std::errc{} && parsed.ptr == entry.data() + equal
                ? TES3MP::InteractiveObjectId::fromValue(rawId)
                : std::nullopt;
            if (!id || equal + 1 == entry.size())
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid interactive object mapping";
                return false;
            }
            std::string_view refPart(entry.data() + equal + 1, entry.size() - equal - 1);
            const auto colon = refPart.find(':');
            std::uint32_t refNumIndex = 0;
            std::int32_t refNumFile = -1;
            auto parsedRef = std::from_chars(refPart.data(),
                colon == std::string_view::npos ? refPart.data() + refPart.size() : refPart.data() + colon,
                refNumIndex);
            const auto refNumEnd
                = colon == std::string_view::npos ? refPart.data() + refPart.size() : refPart.data() + colon;
            if (parsedRef.ec != std::errc{} || parsedRef.ptr != refNumEnd)
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid interactive object refNum";
                return false;
            }
            if (colon != std::string_view::npos)
            {
                auto parsedFile
                    = std::from_chars(refPart.data() + colon + 1, refPart.data() + refPart.size(), refNumFile);
                if (parsedFile.ec != std::errc{} || parsedFile.ptr != refPart.data() + refPart.size())
                {
                    Log(Debug::Error) << "TES3MP startup failed: invalid interactive object content file";
                    return false;
                }
            }
            interactiveObjectMappings.push_back({ *id, refNumIndex, refNumFile });
        }
        std::vector<TES3MP::OpenMWAdapter::DesktopItemPrototypeMapping> itemMappings;
        for (const auto& entry : variables["tes3mp-content-item-prototype-map"].as<StringsVector>())
        {
            const auto equal = entry.find('=');
            std::uint64_t rawId = 0;
            const auto parsed = equal == std::string::npos ? std::from_chars_result{}
                                                           : std::from_chars(entry.data(), entry.data() + equal, rawId);
            const auto id = equal != std::string::npos && parsed.ec == std::errc{} && parsed.ptr == entry.data() + equal
                ? TES3MP::ItemPrototypeId::fromValue(rawId)
                : std::nullopt;
            if (!id || equal + 1 == entry.size())
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid item prototype mapping";
                return false;
            }
            itemMappings.push_back({ *id, entry.substr(equal + 1) });
        }
        std::vector<TES3MP::OpenMWAdapter::DesktopContainerMapping> containerMappings;
        for (const auto& entry : variables["tes3mp-content-container-map"].as<StringsVector>())
        {
            const auto equal = entry.find('=');
            std::uint64_t rawId = 0;
            const auto parsed = equal == std::string::npos ? std::from_chars_result{}
                                                           : std::from_chars(entry.data(), entry.data() + equal, rawId);
            const auto id = equal != std::string::npos && parsed.ec == std::errc{} && parsed.ptr == entry.data() + equal
                ? TES3MP::ContainerId::fromValue(rawId)
                : std::nullopt;
            if (!id || equal + 1 == entry.size())
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid container mapping";
                return false;
            }
            std::string_view refPart(entry.data() + equal + 1, entry.size() - equal - 1);
            const auto colon = refPart.find(':');
            std::uint32_t refNumIndex = 0;
            std::int32_t refNumFile = -1;
            const auto refEnd
                = colon == std::string_view::npos ? refPart.data() + refPart.size() : refPart.data() + colon;
            auto parsedRef = std::from_chars(refPart.data(), refEnd, refNumIndex);
            if (parsedRef.ec != std::errc{} || parsedRef.ptr != refEnd)
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid container refNum";
                return false;
            }
            if (colon != std::string_view::npos)
            {
                auto parsedFile
                    = std::from_chars(refPart.data() + colon + 1, refPart.data() + refPart.size(), refNumFile);
                if (parsedFile.ec != std::errc{} || parsedFile.ptr != refPart.data() + refPart.size())
                {
                    Log(Debug::Error) << "TES3MP startup failed: invalid container content file";
                    return false;
                }
            }
            containerMappings.push_back({ *id, refNumIndex, refNumFile });
        }
        std::vector<TES3MP::OpenMWAdapter::DesktopQuestMapping> questMappings;
        for (const auto& entry : variables["tes3mp-content-quest-map"].as<StringsVector>())
        {
            const auto equal = entry.find('=');
            std::uint64_t rawId = 0;
            const auto parsed = equal == std::string::npos ? std::from_chars_result{}
                                                           : std::from_chars(entry.data(), entry.data() + equal, rawId);
            const auto id = equal != std::string::npos && parsed.ec == std::errc{} && parsed.ptr == entry.data() + equal
                ? TES3MP::QuestId::fromValue(rawId)
                : std::nullopt;
            if (!id || equal + 1 == entry.size())
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid quest mapping";
                return false;
            }
            questMappings.push_back({ *id, entry.substr(equal + 1) });
        }
        std::vector<TES3MP::OpenMWAdapter::DesktopDialogueChoiceMapping> dialogueChoiceMappings;
        for (const auto& entry : variables["tes3mp-content-dialogue-choice-map"].as<StringsVector>())
        {
            const auto equal = entry.find('=');
            std::uint64_t rawId = 0;
            const auto parsed = equal == std::string::npos ? std::from_chars_result{}
                                                           : std::from_chars(entry.data(), entry.data() + equal, rawId);
            const auto id = equal != std::string::npos && parsed.ec == std::errc{} && parsed.ptr == entry.data() + equal
                ? TES3MP::DialogueChoiceId::fromValue(rawId)
                : std::nullopt;
            std::int32_t localChoice = 0;
            const auto local = equal == std::string::npos
                ? std::from_chars_result{}
                : std::from_chars(entry.data() + equal + 1, entry.data() + entry.size(), localChoice);
            if (!id || local.ec != std::errc{} || local.ptr != entry.data() + entry.size())
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid dialogue choice mapping";
                return false;
            }
            dialogueChoiceMappings.push_back({ *id, localChoice });
        }
        std::vector<TES3MP::OpenMWAdapter::DesktopWeatherRegionMapping> weatherRegionMappings;
        for (const auto& entry : variables["tes3mp-content-weather-region-map"].as<StringsVector>())
        {
            const auto equal = entry.find('=');
            std::uint64_t rawId = 0;
            const auto parsed = equal == std::string::npos ? std::from_chars_result{}
                                                           : std::from_chars(entry.data(), entry.data() + equal, rawId);
            const auto id = equal != std::string::npos && parsed.ec == std::errc{} && parsed.ptr == entry.data() + equal
                ? TES3MP::WeatherRegionId::fromValue(rawId)
                : std::nullopt;
            if (!id || equal + 1 == entry.size())
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid weather region mapping";
                return false;
            }
            weatherRegionMappings.push_back({ *id, entry.substr(equal + 1) });
        }
        std::vector<TES3MP::OpenMWAdapter::DesktopWeatherMapping> weatherMappings;
        for (const auto& entry : variables["tes3mp-content-weather-map"].as<StringsVector>())
        {
            const auto equal = entry.find('=');
            std::uint64_t rawId = 0;
            const auto parsed = equal == std::string::npos ? std::from_chars_result{}
                                                           : std::from_chars(entry.data(), entry.data() + equal, rawId);
            const auto id = equal != std::string::npos && parsed.ec == std::errc{} && parsed.ptr == entry.data() + equal
                ? TES3MP::WeatherId::fromValue(rawId)
                : std::nullopt;
            if (!id || equal + 1 == entry.size())
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid weather mapping";
                return false;
            }
            weatherMappings.push_back({ *id, entry.substr(equal + 1) });
        }
        std::vector<TES3MP::OpenMWAdapter::DesktopSpellMapping> spellMappings;
        for (const auto& entry : variables["tes3mp-content-spell-map"].as<StringsVector>())
        {
            const auto equal = entry.find('=');
            std::uint64_t rawId = 0;
            const auto parsed = equal == std::string::npos ? std::from_chars_result{}
                                                           : std::from_chars(entry.data(), entry.data() + equal, rawId);
            const auto id = equal != std::string::npos && parsed.ec == std::errc{} && parsed.ptr == entry.data() + equal
                ? TES3MP::SpellRecordId::fromValue(rawId)
                : std::nullopt;
            if (!id || equal + 1 == entry.size())
            {
                Log(Debug::Error) << "TES3MP startup failed: invalid spell mapping";
                return false;
            }
            spellMappings.push_back({ *id, entry.substr(equal + 1) });
        }
        auto contentMapping = TES3MP::OpenMWAdapter::DesktopContentMapping::create(*contentManifest, localMappings,
            contentManifest->defaultAppearance(), variables["tes3mp-content-appearance-record"].as<std::string>(),
            actorMappings, interactiveObjectMappings, itemMappings, containerMappings, questMappings,
            dialogueChoiceMappings, weatherRegionMappings, weatherMappings, spellMappings);
        if (!contentMapping)
        {
            Log(Debug::Error) << "TES3MP startup failed: content record mappings are required";
            return false;
        }
        multiplayerInput.configure(*contentMapping, &multiplayerPresentation);
        multiplayerPresentation.configure(*contentMapping);

        TES3MP::OpenMWAdapter::SemanticInputProvider* input = &multiplayerInput;
        TES3MP::OpenMWAdapter::PresentationProvider* presentation = &multiplayerPresentation;
        TES3MP::OpenMWAdapter::ConnectionStatusProvider* status = &multiplayerStatus;
        TES3MP::OpenMWAdapter::ConnectionControlProvider* control = nullptr;
#ifdef TES3MP_OPENMW_DESKTOP_AUTOMATION
        const auto automationRole = variables["tes3mp-automation-role"].as<std::string>();
        const auto automationOutput = variables["tes3mp-automation-output"].as<Files::MaybeQuotedPath>().u8string();
        if (!automationRole.empty() || !automationOutput.empty())
        {
            const auto role = TES3MP::OpenMWAdapter::parseDesktopAutomationRole(automationRole);
            if (!role || automationOutput.empty())
            {
                Log(Debug::Error) << "TES3MP startup failed: automation role or output is invalid";
                return false;
            }
            multiplayerAutomation = std::make_unique<TES3MP::OpenMWAdapter::DesktopAutomation>(
                *role, automationOutput, *contentManifest, multiplayerPresentation, multiplayerStatus);
            multiplayerAutomation->setDesktopInput(&multiplayerInput);
            if (!multiplayerAutomation->valid())
            {
                Log(Debug::Error) << "TES3MP startup failed: automation evidence path is unavailable";
                return false;
            }
            input = multiplayerAutomation.get();
            presentation = multiplayerAutomation.get();
            status = multiplayerAutomation.get();
            control = multiplayerAutomation.get();
        }
#endif
        const TES3MP::OpenMWAdapter::ClientProviders providers{ input, presentation, status, control, nullptr,
            &multiplayerMovementMetrics };
#else
        const TES3MP::OpenMWAdapter::ClientProviders providers{};
#endif
        const bool automaticConnection = variables["skip-menu"].as<bool>()
#ifdef TES3MP_OPENMW_DESKTOP_AUTOMATION
            || multiplayerAutomation != nullptr
#endif
            ;
        std::unique_ptr<TES3MP::OpenMWAdapter::EngineCoordinator> coordinator;
        std::optional<TES3MP::OpenMWAdapter::ClientCompositionFailure> compositionFailure;
        const auto configuredPort = variables["tes3mp-port"].as<unsigned>();
        if (configuredPort == 0 || configuredPort > (std::numeric_limits<std::uint16_t>::max)())
        {
            Log(Debug::Error) << "TES3MP startup failed: tes3mp-port is invalid";
            return false;
        }
        if (automaticConnection)
        {
            auto created = TES3MP::OpenMWAdapter::makeClientCoordinator(variables["tes3mp-host"].as<std::string>(),
                variables["tes3mp-port"].as<unsigned>(), variables["tes3mp-timeout-ms"].as<unsigned>(),
                variables["tes3mp-password-file"].as<Files::MaybeQuotedPath>().u8string(),
                variables["tes3mp-player-credential-file"].as<Files::MaybeQuotedPath>().u8string(),
                contentManifest->id(), providers);
            if (auto* value = std::get_if<std::unique_ptr<TES3MP::OpenMWAdapter::EngineCoordinator>>(&created))
                coordinator = std::move(*value);
            else if (auto* failure = std::get_if<TES3MP::OpenMWAdapter::ClientCompositionFailure>(&created))
                compositionFailure = *failure;
        }
        else
        {
            std::filesystem::path credentialDirectory
                = variables["tes3mp-player-credential-directory"].as<Files::MaybeQuotedPath>();
            if (credentialDirectory.empty())
                credentialDirectory = cfgMgr.getUserDataPath() / "tes3mp" / "credentials";
            std::filesystem::path serverExecutable = variables["tes3mp-server-executable"].as<Files::MaybeQuotedPath>();
            if (serverExecutable.empty())
            {
                serverExecutable = std::filesystem::absolute(std::filesystem::u8path(argv[0])).parent_path()
#ifdef _WIN32
                    / "tes3mp_server.exe";
#else
                    / "tes3mp_server";
#endif
            }
            std::filesystem::path serverConfig = variables["tes3mp-server-config"].as<Files::MaybeQuotedPath>();
            if (serverConfig.empty())
                serverConfig = cfgMgr.getUserDataPath() / "tes3mp" / "server.cfg";
            coordinator = TES3MP::OpenMWAdapter::makeClientLauncher(
                { static_cast<std::uint16_t>(configuredPort), variables["tes3mp-timeout-ms"].as<unsigned>(),
                    variables["tes3mp-password-file"].as<Files::MaybeQuotedPath>().u8string(),
                    std::move(credentialDirectory), std::move(serverExecutable), std::move(serverConfig),
                    contentManifest->id(), providers });
        }
#ifdef TES3MP_OPENMW_DESKTOP_AUTOMATION
        if (multiplayerAutomation)
            multiplayerAutomation->setCoordinator(coordinator.get());
#endif
        if (!coordinator || !engine.attachMultiplayerCoordinator(std::move(coordinator)))
        {
            Log(Debug::Error) << "TES3MP startup failed: "
                              << (compositionFailure ? describe(*compositionFailure) : "coordinator attachment failed");
            return false;
        }
    }

    return true;
}

namespace
{
    class OSGLogHandler : public osg::NotifyHandler
    {
        void notify(osg::NotifySeverity severity, const char* msg) override
        {
            // Copy, because osg logging is not thread safe.
            std::string msgCopy(msg);
            if (msgCopy.empty())
                return;

            Debug::Level level;
            switch (severity)
            {
                case osg::ALWAYS:
                case osg::FATAL:
                    level = Debug::Error;
                    break;
                case osg::WARN:
                case osg::NOTICE:
                    level = Debug::Warning;
                    break;
                case osg::INFO:
                    level = Debug::Info;
                    break;
                case osg::DEBUG_INFO:
                case osg::DEBUG_FP:
                default:
                    level = Debug::Debug;
            }
            std::string_view s(msgCopy);
            if (s.size() < 1024)
                Log(level) << (s.back() == '\n' ? s.substr(0, s.size() - 1) : s);
            else
            {
                while (!s.empty())
                {
                    size_t lineSize = 1;
                    while (lineSize < s.size() && s[lineSize - 1] != '\n')
                        lineSize++;
                    Log(level) << s.substr(0, s[lineSize - 1] == '\n' ? lineSize - 1 : lineSize);
                    s = s.substr(lineSize);
                }
            }
        }
    };
}

int runApplication(int argc, char* argv[])
{
    Platform::init();

#ifdef __APPLE__
    setenv("OSG_GL_TEXTURE_STORAGE", "OFF", 0);
#endif

    osg::setNotifyHandler(new OSGLogHandler());
    Files::ConfigurationManager cfgMgr;
#ifndef OPENMW_VR
    TES3MP::OpenMWAdapter::DesktopSemanticInput multiplayerInput;
    TES3MP::OpenMWAdapter::BoundedMovementMetricSink multiplayerMotionMetrics;
    TES3MP::OpenMWAdapter::DesktopPresentation multiplayerPresentation(multiplayerMotionMetrics);
    MultiplayerStatus multiplayerStatus;
#ifdef TES3MP_OPENMW_DESKTOP_AUTOMATION
    std::unique_ptr<TES3MP::OpenMWAdapter::DesktopAutomation> multiplayerAutomation;
#endif
#endif
    std::unique_ptr<OMW::Engine> engine = std::make_unique<OMW::Engine>(cfgMgr);

    engine->setRecastMaxLogLevel(Debug::getRecastMaxLogLevel());

    if (parseOptions(argc, argv, *engine, cfgMgr
#ifndef OPENMW_VR
            ,
            multiplayerInput, multiplayerPresentation, multiplayerStatus, multiplayerMotionMetrics
#ifdef TES3MP_OPENMW_DESKTOP_AUTOMATION
            ,
            multiplayerAutomation
#endif
#endif
            ))
    {
        if (!Misc::checkRequiredOSGPluginsArePresent())
            return 1;

        engine->go();
#ifndef OPENMW_VR
        for (std::size_t index = 0; index < static_cast<std::size_t>(TES3MP::OpenMWAdapter::MovementMetricKey::Count);
            ++index)
        {
            const auto key = static_cast<TES3MP::OpenMWAdapter::MovementMetricKey>(index);
            const auto& summary = multiplayerMotionMetrics.summary(key);
            if (summary.samples != 0)
                Log(Debug::Info) << "TES3MP movement evidence: metric="
                                 << TES3MP::OpenMWAdapter::movementMetricName(key) << " samples=" << summary.samples
                                 << " min=" << summary.minimum << " max=" << summary.maximum
                                 << " total=" << summary.total;
        }
        if (multiplayerMotionMetrics.droppedCount() != 0)
            Log(Debug::Warning) << "TES3MP movement evidence dropped observations: "
                                << multiplayerMotionMetrics.droppedCount();
#endif
    }

    return 0;
}

#ifdef ANDROID
extern "C" int SDL_main(int argc, char** argv)
#else
int main(int argc, char** argv)
#endif
{
    return Debug::wrapApplication(&runApplication, argc, argv, "OpenMW");
}

// Platform specific for Windows when there is no console built into the executable.
// Windows will call the WinMain function instead of main in this case, the normal
// main function is then called with the __argc and __argv parameters.
#if defined(_WIN32) && !defined(_CONSOLE)
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR lpCmdLine, int nShowCmd)
{
    return main(__argc, __argv);
}
#endif
