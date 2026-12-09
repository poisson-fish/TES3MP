#include "actor_scene.hpp"
#include "actor_processing_regions.hpp"
#include "loadout.hpp"
#include <apps/openmw/mwmechanics/obstacle.hpp>
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/loadcell.hpp>
#include <components/esm3/loadland.hpp>
#include <components/esm3/loadpgrd.hpp>
#include <components/esm3/loadnpc.hpp>
#include <components/esm3/loadregn.hpp>
#include <algorithm>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>

namespace
{
    void require(bool value, const char* message)
    { if (!value) throw std::runtime_error(message); }

    template <class F> void rejects(F&& operation)
    {
        bool rejected = false;
        try { operation(); } catch (const std::invalid_argument&) { rejected = true; }
        require(rejected, "Invalid processing domain was accepted");
    }

    void check(const std::filesystem::path& scratch, const std::filesystem::path& config,
        const std::filesystem::path& settings, bool playersOnly = false, bool routines = false, bool scripted = false)
    {
        using namespace TES3MP::Native;
        const auto cell = [](int x) { return ESM::RefId::esm3ExteriorCell(x, 100); };
        const auto interior = ESM::RefId::stringRefId("Region Interior");
        std::vector<ESM::RefId> cells;
        for (int x = -2; x <= 9; ++x) cells.push_back(cell(x));
        cells.push_back(cell(20)); cells.push_back(interior);
        const auto regions = actorProcessingRegions(cells);
        require(regions.size() == 3 && regions[0].size() == 12 && regions[1] == std::vector{cell(20)}
            && regions[2] == std::vector{interior}, "Connected cells or separate spaces were partitioned incorrectly");
        rejects([&] { actorProcessingRegions(std::vector{cell(0), cell(0)}); });
        rejects([&] { actorProcessingRegions(std::vector{cell(32768)}); });
        std::vector<ESM::RefId> tooMany;
        tooMany.reserve(MaxBoundWorldCells + 1);
        for (size_t i = 0; i <= MaxBoundWorldCells; ++i)
            tooMany.push_back(ESM::RefId::esm3ExteriorCell(int(i % 256), 100 + int(i / 256)));
        rejects([&] { actorProcessingRegions(tooMany); });
        require(actorProcessingRegions(std::span<const ESM::RefId>(tooMany).first(512))[0].size() == 512,
            "Scaled >256-cell region was rejected");
        const auto legacy = actorProcessingRegions(std::vector{cell(-1), cell(0), cell(1)});
        require(legacy[0] == std::vector{cell(0), cell(-1), cell(1)}, "Legacy neighborhood anchor changed");

        require(std::filesystem::create_directory(scratch), "Region scratch already exists");
        std::filesystem::create_directory(scratch / "openmw");
        std::filesystem::copy_file(config / "openmw.cfg", scratch / "openmw/openmw.cfg");
        constexpr float y = 100 * 8192.f + 1000, boundary = 3 * 8192.f;
        const auto record = ESM::RefId::stringRefId("region_actor");
        const auto travelRecord = ESM::RefId::stringRefId("region_traveler");
        {
            const auto directory = config.string();
            const char* args[]{"actor-regions", "--config", directory.c_str()};
            Loadout base(readLoadoutOptions(3, args));
            auto npc = *base.store().get<ESM::NPC>().find(ESM::RefId::stringRefId("player"));
            npc.mId = record; npc.mScript = {}; npc.mInventory.mList.clear();
            npc.mNpdtType = ESM::NPC::NPC_DEFAULT;
            npc.mNpdt.mHealth = npc.mNpdt.mMana = npc.mNpdt.mFatigue = 1000;
            npc.mNpdt.mAttributes.fill(100); npc.mNpdt.mSkills.fill(100);
            if (routines)
            {
                npc.mAiPackage.mList.clear();
                ESM::AIPackage package{}; package.mType = ESM::AI_Wander;
                package.mWander.mDistance = 1200; package.mWander.mDuration = 1;
                package.mWander.mShouldRepeat = 1;
                npc.mAiPackage.mList.push_back(package);
            }
            npc.mAiData.mFight = 0; npc.mSpells.mList.clear();
            npc.mInventory.mList = {{1, ESM::RefId::stringRefId("iron shortsword")}};
            std::ofstream stream(scratch / "Regions.esp", std::ios::binary);
            ESM::ESMWriter out; out.setVersion(); out.setFormatVersion(ESM::DefaultFormatVersion); out.setType(0);
            out.addMaster("Morrowind.esm", 0); out.save(stream);
            out.startRecord(ESM::NPC::sRecordId, 0); npc.save(out); out.endRecord(ESM::NPC::sRecordId);
            if (routines)
            {
                npc.mId = travelRecord;
                ESM::AIPackage travel{}; travel.mType = ESM::AI_Travel;
                travel.mTravel.mX = boundary + 700; travel.mTravel.mY = y + 500; travel.mTravel.mZ = 257;
                npc.mAiPackage.mList.insert(npc.mAiPackage.mList.begin(), travel);
                out.startRecord(ESM::NPC::sRecordId, 0); npc.save(out); out.endRecord(ESM::NPC::sRecordId);
            }
            for (auto id : cells)
            {
                ESM::Cell value; value.blank();
                value.mRegion = base.store().get<ESM::Region>().begin()->mId;
                const auto* exterior = id.getIf<ESM::ESM3ExteriorCellRefId>();
                if (exterior) { value.mData.mX = exterior->getX(); value.mData.mY = exterior->getY(); }
                else { value.mName = "Region Interior"; value.mData.mFlags = ESM::Cell::Interior; }
                value.updateId();
                out.startRecord(ESM::Cell::sRecordId, 0); value.save(out);
                const int x = exterior ? exterior->getX() : -999;
                if (x == 2 || x == 3 || x == 20)
                {
                    ESM::CellRef ref; ref.blank(); ref.mRefNum = {unsigned(x), 0}; ref.mRefID = routines && x == 3 ? travelRecord : record;
                    ref.mPos = {{x == 2 ? boundary - 100 : x == 3 ? boundary + 100 : 20 * 8192.f + 100,
                        y, 257}, {0, 0, 0}};
                    ref.save(out);
                }
                out.endRecord(ESM::Cell::sRecordId);
                if (routines && (x == 2 || x == 3 || x == 20))
                {
                    ESM::Pathgrid grid; grid.blank(); grid.mData.mX = x; grid.mData.mY = 100;
                    const int start = x == 2 ? 8092 : 100;
                    const int end = x == 2 ? 7492 : 700;
                    grid.mPoints = {{start, 1000, 322}, {end, 1500, 322}, {end, 500, 322}};
                    grid.mEdges = {{0, 1}, {1, 0}, {1, 2}, {2, 1}, {2, 0}, {0, 2}};
                    grid.mData.mPoints = 3;
                    out.startRecord(ESM::Pathgrid::sRecordId, 0); grid.save(out); out.endRecord(ESM::Pathgrid::sRecordId);
                }
                if (!exterior) continue;
                ESM::Land land; land.blank(); land.mX = x; land.mY = 100;
                land.mFlags = ESM::Land::Flag_HeightsNormals; land.add(ESM::Land::DATA_VHGT);
                land.mLandData->mHeights.fill(256);
                land.mLandData->mMinHeight = land.mLandData->mMaxHeight = 256;
                out.startRecord(ESM::Land::sRecordId, 0); land.save(out); out.endRecord(ESM::Land::sRecordId);
            }
            out.close();
            std::ofstream cfg(scratch / "openmw/openmw.cfg", std::ios::app);
            cfg << "\ndata=" << std::quoted(scratch.generic_string()) << "\ncontent=Regions.esp\n";
        }
        const auto directory = (scratch / "openmw").string();
        const char* args[]{"actor-regions", "--config", directory.c_str()};
        Loadout loadout(readLoadoutOptions(3, args));
        const auto a = loadout.placedActors(cell(2)).at(0).mIdentity;
        const auto b = loadout.placedActors(cell(3)).at(0).mIdentity;
        const auto c = loadout.placedActors(cell(20)).at(0).mIdentity;
        using Domains = std::vector<std::pair<uint64_t, std::vector<ESM::RefId>>>;
        const Domains domains{{a, {cell(1), cell(2), cell(3)}}, {b, {cell(3), cell(4), cell(5)}}, {c, {cell(20)}}};
        const auto create = [&] { return std::make_unique<InteriorActorScene>(loadout, domains,
            "meshes/base_anim.nif", "meshes/base_animkna.nif", std::span<const DynamicActorBody>{}, cells); };
        auto scene = create();
        if (scripted)
        {
            scene->bindDoors({}, true); scene->enableMovementEffects(); scene->enableNavigation(settings.string());
            const auto publicImage = scene->image();
            auto privateImage = scene->selectedImage();
            const auto origin = scene->snapshot().mPosition;
            ActorMovement control{.enabled = true, .timeScale = 1000,
                .wander = ESM::AIWander{600, 1, 0, {}, 1}, .resetRoutine = true, .walkSpeed = 120};
            float excursion = 0;
            for (int tick = 0; tick < 300; ++tick)
            {
                auto aStep = scene->prepareScopedNavigation(privateImage, control, origin);
                auto retry = scene->prepareScopedNavigation(privateImage, control, origin);
                require(std::ranges::equal(aStep->image(), retry->image()), "Private wander retry changed RNG/path");
                require(!aStep->routineCompleted(), "Repeating private wander completed");
                require(!scene->canInstall(*aStep) && scene->image() == publicImage, "Private wander entered shared authority");
                const auto point = aStep->snapshot().mPosition;
                excursion = std::max(excursion, std::hypot(point[0] - origin[0], point[1] - origin[1]));
                privateImage.assign(aStep->image().begin(), aStep->image().end()); control.resetRoutine = false;
            }
            require(excursion > 64, "Scoped AiWander remained stationary");
            rejects([&] { scene->prepareSelectedRestore(privateImage); });
            auto fresh = create(); fresh->bindDoors({}, true); fresh->enableMovementEffects(); fresh->enableNavigation(settings.string());
            for (int tick = 0; tick < 60; ++tick)
            {
                auto aStep = scene->prepareScopedNavigation(privateImage, control, origin);
                auto restored = fresh->prepareScopedNavigation(privateImage, control, origin);
                require(std::ranges::equal(aStep->image(), restored->image()), "Private wander restart lost exact RNG/path");
                privateImage.assign(aStep->image().begin(), aStep->image().end());
            }
            control.wander->mShouldRepeat = 0; control.resetRoutine = true;
            bool complete = false;
            for (int tick = 0; tick < 120; ++tick)
            {
                auto step = scene->prepareScopedNavigation(privateImage, control, origin);
                complete = step->routineCompleted();
                privateImage.assign(step->image().begin(), step->image().end()); control.resetRoutine = false;
                if (complete) break;
            }
            require(complete, "Finite scripted wander ignored its game-time duration");
            control.wander = ESM::AIWander{0, 0, 0, {255}, 0}; control.resetRoutine = true;
            for (int tick = 0; tick < 30; ++tick)
            {
                auto step = scene->prepareScopedNavigation(privateImage, control, origin);
                require(!step->routineCompleted(), "Zero-duration idle wander completed after one step");
                privateImage.assign(step->image().begin(), step->image().end()); control.resetRoutine = false;
            }
            control.wander.reset(); control.resetRoutine = true;
            auto travel = scene->prepareScopedNavigation(privateImage, control, {origin[0] - 200, origin[1], origin[2]});
            require(!travel->scriptedWander() && scene->image() == publicImage, "Package replacement retained private wander or changed public state");
            auto bad = control; bad.wander = ESM::AIWander{-1, 0, 0, {}, 0};
            rejects([&] { scene->prepareScopedNavigation(privateImage, bad, origin); });
            std::cout << "scripted AiWander excursion=" << excursion << " repeat/finite/zero-duration, private RNG/path restart, atomic retry, package replacement\n";
            return;
        }
        if (routines)
        {
            MWMechanics::ObstacleCheck obstacle;
            bool evaded = false;
            for (int tick = 0; tick < 60; ++tick)
            {
                obstacle.update({0, 0, 0}, {1000, 0, 0}, 120, 1.f / 30, MWWorld::MovementDirectionFlag_Right);
                if (obstacle.isEvading())
                {
                    MWMechanics::Movement move; obstacle.takeEvasiveAction(move);
                    require(move.mPosition[0] == 1 && move.mPosition[1] == 0,
                        "Stock obstacle evasion ignored supported movement directions");
                    MWMechanics::ObstacleCheck recovered; recovered.restore(obstacle.state());
                    MWMechanics::Movement again; recovered.takeEvasiveAction(again);
                    require(again.mPosition[0] == move.mPosition[0] && again.mPosition[1] == move.mPosition[1],
                        "Recovered stock obstacle state changed evasion");
                    evaded = true; break;
                }
            }
            require(evaded, "Stock obstacle checker did not detect an actor blocked at contact");
            const auto setup = [&](InteriorActorScene& owner) {
                owner.bindDoors({}, true); owner.enableMovementEffects();
                owner.enableNavigation(settings.string()); owner.enableAuthoredAi();
            };
            setup(*scene);
            const auto initial = scene->image();
            const auto remote = std::vector<char>(scene->forActor(c).selectedImage());
            const ActorMovement moving{.enabled = true, .authoredAi = true, .timeScale = 1000,
                .walkSpeed = 120, .swimSpeed = 120, .flySpeed = 120};
            const std::array movements{moving, moving};
            const std::array<std::optional<std::array<float, 3>>, 2> destinations{};
            const std::array<uint8_t, 2> active{1, 0};
            const auto advance = [&](InteriorActorScene& owner) {
                auto next = owner.prepareNavigation(moving);
                owner.prepareNeighborNavigation(*next, movements, {}, destinations, {}, active);
                owner.prepareSceneryDoors(*next, {});
                return next;
            };
            float excursionA = 0, excursionB = 0;
            const auto originA = scene->snapshot().mPosition;
            const auto originB = scene->forActor(b).snapshot().mPosition;
            for (int tick = 0; tick < 600; ++tick)
            {
                const auto before = scene->image();
                auto discarded = advance(*scene);
                const auto proposed = std::vector<char>(discarded->image().begin(), discarded->image().end());
                require(scene->image() == before, "Rejected actor routine leaked position/clock/RNG");
                discarded.reset();
                auto retry = advance(*scene);
                require(std::ranges::equal(retry->image(), proposed), "Actor routine retry changed RNG/destination");
                scene->install(*retry);
                const auto pa = scene->snapshot().mPosition, pb = scene->forActor(b).snapshot().mPosition;
                excursionA = std::max(excursionA, std::hypot(pa[0] - originA[0], pa[1] - originA[1]));
                excursionB = std::max(excursionB, std::hypot(pb[0] - originB[0], pb[1] - originB[1]));
            }
            require(excursionA > 64 && excursionB > 64, "Authored AI left town NPCs stationary");
            require(scene->forActor(c).selectedImage() == remote, "Inactive region advanced actor routine");
            const auto travelImage = scene->forActor(b).selectedImage();
            size_t travelOffset = travelImage.size() - (208 + 2 * 24);
            require(getAreaWord(travelImage, travelOffset) == 1 && getAreaWord(travelImage, travelOffset) == 1,
                "Authored travel did not complete once and advance to wandering");
            const auto anchor = [](std::vector<char> image, size_t packages) {
                size_t offset = image.size() - (208 + packages * 24) + 32;
                std::array<float, 3> value;
                for (auto& v : value) v = std::bit_cast<float>(uint32_t(getAreaWord(image, offset)));
                return value;
            };
            require(anchor(scene->selectedImage(), 1) == originA, "Repeated wander reset its authored origin");
            const auto travelAnchor = anchor(scene->forActor(b).selectedImage(), 2);
            const auto beforeInterrupt = scene->selectedImage();
            const std::vector<char> routineBefore(beforeInterrupt.end() - 232, beforeInterrupt.end());
            auto commanded = moving; commanded.authoredAi = false;
            const auto here = scene->snapshot().mPosition;
            const std::array commandTarget{here[0] + 200, here[1] + 100, here[2]};
            for (int tick = 0; tick < 30; ++tick)
            {
                auto step = scene->prepareNavigation(commanded, {}, commandTarget);
                scene->prepareNeighborNavigation(*step, movements, {}, destinations, {}, active);
                scene->prepareSceneryDoors(*step, {});
                scene->install(*step);
            }
            const auto interrupted = scene->selectedImage();
            require(std::equal(routineBefore.begin(), routineBefore.end(), interrupted.end() - 232),
                "Higher-priority movement advanced/reset the interrupted routine");
            // Dialogue faceYaw: pauses authored route without touching routine bytes, stays stationary,
            // turns smoothly to face the target yaw, rejects out-of-bounds angles, and resumes route on release.
            const auto beforeDialogue = scene->selectedImage();
            const std::vector<char> routineBeforeDialogue(beforeDialogue.end() - 232, beforeDialogue.end());
            const auto pausedPos = scene->snapshot().mPosition;
            const float startYaw = scene->snapshot().mYaw;
            const float targetYaw = static_cast<float>(std::remainder(double(startYaw) + 2.4, 2.0 * 3.141592653589793));
            auto invalidYaw = moving; invalidYaw.authoredAi = false; invalidYaw.faceYaw = 10.f;
            rejects([&] { (void)scene->prepareNavigation(invalidYaw); });
            invalidYaw.faceYaw = std::numeric_limits<float>::quiet_NaN();
            rejects([&] { (void)scene->prepareNavigation(invalidYaw); });
            require(scene->selectedImage() == beforeDialogue, "Rejected faceYaw mutated actor scene");
            auto dialogueFacing = moving; dialogueFacing.authoredAi = false; dialogueFacing.faceYaw = targetYaw;
            for (int tick = 0; tick < 20; ++tick)
            {
                auto step = scene->prepareNavigation(dialogueFacing);
                scene->prepareNeighborNavigation(*step, movements, {}, destinations, {}, active);
                scene->prepareSceneryDoors(*step, {});
                scene->install(*step);
            }
            const auto afterDialogue = scene->selectedImage();
            const auto faced = scene->snapshot();
            const float yawDelta = std::abs(static_cast<float>(
                std::remainder(double(faced.mYaw) - double(targetYaw), 2.0 * 3.141592653589793)));
            require(std::hypot(faced.mPosition[0] - pausedPos[0], faced.mPosition[1] - pausedPos[1]) < 1.f
                && yawDelta < 0.08f
                && std::equal(routineBeforeDialogue.begin(), routineBeforeDialogue.end(), afterDialogue.end() - 232),
                "Dialogue faceYaw moved actor, missed target yaw, or mutated frozen routine");
            const auto checkpoint = scene->image();
            auto fresh = create(); setup(*fresh);
            auto restore = fresh->prepareRestore(checkpoint); fresh->install(*restore);
            for (int tick = 0; tick < 180; ++tick)
            {
                auto aStep = advance(*scene), bStep = advance(*fresh);
                require(std::ranges::equal(aStep->image(), bStep->image()), "Restart changed actor routines/RNG");
                scene->install(*aStep); fresh->install(*bStep);
            }
            require(anchor(scene->forActor(b).selectedImage(), 2) == travelAnchor, "Repeating queued wander drifted after restart");
            auto bad = scene->selectedImage();
            require(bad.size() >= 232, "Actor routine image missing");
            std::fill_n(bad.end() - 232, 8, char(0xff));
            rejects([&] { scene->prepareSelectedRestore(bad); });
            const auto committed = scene->image();
            scene->unload();
            auto reentry = create(); setup(*reentry); scene->reload(*reentry);
            require(scene->image() == committed, "Actor routine reentry lost clocks/path/RNG");
            auto reset = scene->prepareRestore(initial); scene->install(*reset);
            require(scene->image() == initial, "Actor routine rollback failed");
            std::cout << "town AI actors=3 active=2 independent-wander=" << excursionA << ',' << excursionB
                << " travel=completed-once interruption=frozen rejected=atomic retry=exact inactive=paused restart=180-identical-ticks reentry=exact\n";
            return;
        }
        require(scene->neighborSnapshots().size() == 2 && scene->forCell(cell(9)).actorId() == a
            && scene->forCell(cell(20)).actorId() == c && scene->forCell(interior).actorId() == 0,
            "Region ownership lost, duplicated or mixed actors/scenery");
        require(scene->sharesCollisionWorld(scene->forActor(b)) && !scene->sharesCollisionWorld(scene->forActor(c))
            && scene->bodyCount() == 2 && scene->forActor(b).bodyCount() == 2 && scene->forActor(c).bodyCount() == 1,
            "Overlapping regions duplicated collision bodies");
        const auto hit = scene->projectileContact({boundary - 80, y, 300}, {boundary + 150, y, 300}, a);
        require(hit && hit->actor == b && scene->forActor(c).lineOfSight(
            {boundary - 80, y, 300}, {boundary + 150, y, 300}), "Cross-boundary actor collision or separate-region isolation failed");
        rejects([&] { InteriorActorScene invalid(loadout, Domains{{a, {cell(0)}}, {a, {cell(1)}}},
            "meshes/base_anim.nif", "meshes/base_animkna.nif"); });
        rejects([&] { InteriorActorScene invalid(loadout, Domains{{a, {cell(2), interior}}},
            "meshes/base_anim.nif", "meshes/base_animkna.nif"); });
        rejects([&] { InteriorActorScene invalid(loadout, Domains{{a, {cell(2)}}},
            "meshes/base_anim.nif", "meshes/base_animkna.nif", {}, tooMany); });

        scene->enableNavigation(settings.string());
        const auto initial = scene->image();
        const auto isolated = scene->neighborImage(1);
        const std::array movements{ActorMovement{.walkSpeed = 0}, ActorMovement{.walkSpeed = 0}};
        if (playersOnly)
        {
            auto body = std::make_shared<ESM::NPC>(*loadout.store().get<ESM::NPC>().find(record));
            constexpr uint64_t player = 0x4000000000000001ull, peer = player + 1;
            const std::array bodies{
                DynamicActorBody{player, record, {boundary - 200, y + 200, 257}, 0, cell(2), body},
                DynamicActorBody{peer, record, {boundary - 200, y + 300, 257}, 0, cell(2), body}};
            scene->bindPlayers(loadout, bodies);
            auto& local = scene->forPlayer(player);
            require(local.sharesCollisionWorld(scene->forPlayer(peer)) && local.sharesCollisionWorld(*scene),
                "Player hulls do not share regional collision");
            auto movement = ActorMovement{.enabled = true, .walkSpeed = 120, .swimSpeed = 120,
                .flySpeed = 120, .jumpSpeed = 200};
            const auto initialPlayer = local.image();
            for (int tick = 0; tick < 40; ++tick)
            {
                auto approach = local.prepareControlled(movement, {0, 1, 0}, 0, 0);
                local.install(*approach);
            }
            require(local.snapshot().mPosition[1] > bodies[0].position[1]
                && local.snapshot().mPosition[1] < bodies[1].position[1] - 40,
                "Controlled player passed through peer hull");
            auto reset = local.prepareRestore(initialPlayer); local.install(*reset);
            auto step = local.prepareControlled(movement, {1, 0, 0}, 0, 0);
            auto retry = local.prepareControlled(movement, {1, 0, 0}, 0, 0);
            require(local.image() == initialPlayer && std::ranges::equal(step->image(), retry->image()),
                "Player physics preparation mutated state or changed retry");
            require(local.canInstall(*step), "Player candidate cannot install");
            local.install(*step);
            require(local.snapshot().mPosition[0] > bodies[0].position[0], "Player controls did not move hull");
            const auto walking = local.image();
            for (int tick = 0; tick < 70; ++tick)
            {
                auto next = local.prepareControlled(movement, {1, 0, 0}, 0, 0);
                local.install(*next);
            }
            require(local.snapshot().mPosition[0] >= boundary, "Controlled player did not cross exterior boundary");
            auto restored = local.prepareRestore(walking); local.install(*restored);
            require(local.image() == walking, "Player physics recovery changed frame");
            auto stop = local.prepareControlled(movement, {0, 0, 0}, 0, 0); local.install(*stop);
            const auto stopped = local.snapshot().mPosition;
            auto stoppedAgain = local.prepareControlled(movement, {0, 0, 0}, 0, 0);
            require(stoppedAgain->snapshot().mPosition == stopped, "Stopped player drifted");
            rejects([&] { local.prepareControlled(movement, {1.01f, 0, 0}, 0, 0); });
            require(local.snapshot().mPosition == stopped, "Rejected controls changed player");
            movement.jumpRequested = true;
            auto jump = local.prepareControlled(movement, {0, 0, 0}, 0, 0);
            require(jump->snapshot().mPosition[2] > stopped[2], "Stock player jump did not launch");
            return;
        }
        const std::array<std::optional<std::array<float, 3>>, 2> destinations{};
        const std::array<uint8_t, 2> active{1, 0};
        bool crossed = false, blocked = false;
        for (int tick = 0; tick < 100; ++tick)
        {
            const auto before = scene->image();
            const auto previousPosition = scene->snapshot().mPosition;
            auto step = scene->prepareNavigation(ActorMovement{.walkSpeed = 120}, {},
                std::array{boundary + 200, y, 257.f});
            scene->prepareNeighborNavigation(*step, movements, {}, destinations, {}, active);
            scene->prepareSceneryDoors(*step, {});
            require(scene->canInstall(*step), "Region candidate is incomplete");
            require(scene->image() == before, "Rejected region preparation mutated committed frames");
            if (tick == 25)
            {
                auto retry = scene->prepareNavigation(ActorMovement{.walkSpeed = 120}, {},
                    std::array{boundary + 200, y, 257.f});
                scene->prepareNeighborNavigation(*retry, movements, {}, destinations, {}, active);
                scene->prepareSceneryDoors(*retry, {});
                require(std::ranges::equal(step->image(), retry->image()), "Retry changed region simulation");
            }
            scene->install(*step);
            const auto frame = scene->snapshot();
            crossed |= frame.mPosition[0] >= boundary;
            blocked |= crossed && std::abs(frame.mPosition[0] - previousPosition[0]) < .1f;
            require(frame.mPosition[2] > 255 && frame.mPosition[2] < 260
                && scene->neighborImage(1) == isolated, "Crossing lost terrain or stepped the inactive region");
        }
        if (!crossed || !blocked || scene->snapshot().mPosition[0] >= boundary + 100)
            throw std::runtime_error("Crossing/contact failed: x=" + std::to_string(scene->snapshot().mPosition[0])
                + " crossed=" + std::to_string(crossed) + " blocked=" + std::to_string(blocked)
                + " pathUnavailable=" + std::to_string(scene->pathUnavailable()));
        const float destination = 6 * 8192.f + 200;
        bool traversed = false;
        for (int tick = 0; tick < 240; ++tick)
        {
            const auto position = scene->forActor(b).snapshot().mPosition;
            const float speed = std::min(4096.f, std::max(60.f, std::abs(destination - position[0]) * 15.f));
            const std::array traveling{ActorMovement{.walkSpeed = speed}, ActorMovement{.walkSpeed = 0}};
            const std::array<std::optional<std::array<float, 3>>, 2> targets{
                std::array{std::min(destination, position[0] + 512), y, 257.f}, std::nullopt};
            auto step = scene->prepareNavigation(ActorMovement{.walkSpeed = 0});
            scene->prepareNeighborNavigation(*step, traveling, {}, targets, {}, active);
            scene->prepareSceneryDoors(*step, {});
            require(scene->canInstall(*step), "Traveling region candidate is incomplete");
            scene->install(*step);
            require(scene->neighborImage(1) == isolated, "Travel demand stepped a disconnected region");
            if (std::abs(scene->forActor(b).snapshot().mPosition[0] - destination) < 16)
            { traversed = true; break; }
        }
        if (!traversed || scene->forActor(b).snapshot().mPosition[2] <= 255)
            throw std::runtime_error("Region traversal failed: x="
                + std::to_string(scene->forActor(b).snapshot().mPosition[0])
                + " y=" + std::to_string(scene->forActor(b).snapshot().mPosition[1])
                + " z=" + std::to_string(scene->forActor(b).snapshot().mPosition[2])
                + " noPath=" + std::to_string(scene->forActor(b).pathUnavailable()));
        const auto committed = scene->image();
        auto fresh = create(); fresh->enableNavigation(settings.string());
        require(fresh->fingerprint() == scene->fingerprint(), "Region reconstruction changed binding");
        auto restored = fresh->prepareRestore(committed); fresh->install(*restored);
        require(fresh->image() == committed, "Region restart changed frames");
        const auto fullTerrain = fresh->terrainCount();
        rejects([&] { fresh->retainGeometry(std::vector{cell(200)}); });
        rejects([&] { fresh->retainGeometry(std::vector{cell(6), cell(6)}); });
        require(fresh->image() == committed && fresh->terrainCount() == fullTerrain,
            "Invalid demand released resources or changed canonical actors");
        fresh->retainGeometry(std::vector{cell(2), cell(3), cell(5), cell(6), cell(7)});
        require(fresh->image() == committed && fresh->terrainCount() < fullTerrain
            && fresh->forActor(b).bodyCount() == 2 && fresh->sharesCollisionWorld(fresh->forActor(b)),
            "Streaming failed to release terrain or changed actor identity/ownership");
        const std::array<std::optional<std::array<float, 3>>, 2> resumedTargets{
            std::array{destination + 200, y, 257.f}, std::nullopt};
        const std::array resumedMovements{ActorMovement{.walkSpeed = 120}, ActorMovement{.walkSpeed = 0}};
        const auto continuation = [&](InteriorActorScene& owner) {
            auto next = owner.prepareNavigation(ActorMovement{.walkSpeed = 0});
            owner.prepareNeighborNavigation(*next, resumedMovements, {}, resumedTargets, {}, active);
            owner.prepareSceneryDoors(*next, {});
            return next;
        };
        auto uninterrupted = continuation(*scene), recovered = continuation(*fresh);
        require(std::ranges::equal(uninterrupted->image(), recovered->image()) && scene->image() == committed,
            "Recovered region navigation diverged or leaked a candidate");
        scene->unload();
        require(!scene->loaded(), "Region collision resources did not unload");
        auto complete = create(); complete->enableNavigation(settings.string());
        scene->reload(*complete);
        require(scene->image() == committed && scene->bodyCount() == 2
            && scene->sharesCollisionWorld(scene->forActor(b)), "Region reentry changed frames or duplicated bodies");
        auto reset = scene->prepareRestore(initial); scene->install(*reset);
        require(scene->image() == initial, "Region rollback failed to restore all actors");
    }
}

int main(int argc, char** argv)
{
    try
    {
        if ((argc != 4 && argc != 5) || (argc == 5 && std::string_view(argv[4]) != "players"
                && std::string_view(argv[4]) != "routines" && std::string_view(argv[4]) != "scripted-routines"))
            throw std::invalid_argument("Usage: actor_region_tests NEW_SCRATCH CONFIG SETTINGS [players|routines|scripted-routines]");
        check(std::filesystem::absolute(argv[1]), std::filesystem::absolute(argv[2]), std::filesystem::absolute(argv[3]),
            argc == 5 && std::string_view(argv[4]) == "players",
            argc == 5 && (std::string_view(argv[4]) == "routines" || std::string_view(argv[4]) == "scripted-routines"),
            argc == 5 && std::string_view(argv[4]) == "scripted-routines");
        if (argc == 5 && std::string_view(argv[4]) == "scripted-routines") std::cout << "PASS scripted-routines\n";
        else if (argc == 5 && std::string_view(argv[4]) == "routines") std::cout << "PASS authored-ai (wander/travel, queues, frozen origins, atomic retry/restart/reentry)\n";
        else std::cout << (argc == 5 ? "PASS player-physics-scene (shared stock hulls, crossing, jump, stop, rollback/restart)\n" : "PASS actor-regions (synthetic terrain, shared stock physics/navigation, crossing/rollback/restart/reentry)\n");
        return 0;
    }
    catch (const std::exception& error) { std::cerr << "FAIL actor-regions: " << error.what() << '\n'; return 1; }
}
