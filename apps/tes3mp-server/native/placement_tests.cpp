#include <apps/openmw/mwworld/itemplacement.hpp>
#include <apps/openmw/mwrender/scenequery.hpp>
#include <apps/openmw/mwrender/vismask.hpp>
#include <components/sceneutil/positionattitudetransform.hpp>
#include <osg/Geometry>
#include <osg/ShapeDrawable>
#include <cmath>
#include <stdexcept>
#include "placement_tests.hpp"
#include "actor_scene.hpp"
#include "loadout.hpp"
#include "placement_scene.hpp"
#include <components/esm3/esmwriter.hpp>
#include <components/esm3/loadacti.hpp>
#include <components/esm3/loadcell.hpp>
#include <components/esm3/loadclas.hpp>
#include <components/esm3/loadcrea.hpp>
#include <components/esm3/loadrace.hpp>
#include <components/esm3/loadscpt.hpp>
#include <components/esm3/loadstat.hpp>
#include <components/files/collections.hpp>
#include <components/resource/bulletshapemanager.hpp>
#include <components/resource/bulletshape.hpp>
#include <components/resource/resourcesystem.hpp>
#include <components/vfs/manager.hpp>
#include <components/vfs/registerarchives.hpp>
#include <fstream>
#include <iostream>
#include <osgDB/WriteFile>

namespace TES3MP::Native::Testing
{
    void checkSceneAdmission(const std::filesystem::path& scratch, const std::filesystem::path& config)
    {
        const auto require = [](bool value, const char* message) {
            if (!value) throw std::runtime_error(message);
        };
        require(std::filesystem::create_directory(scratch), "Scene admission scratch already exists");
        writePlacementFixtureModels(scratch);
        const auto directory = config.string();
        const char* args[]{"scene-admission", "--config", directory.c_str()};
        Loadout base(readLoadoutOptions(3, args));
        VFS::Manager vfs;
        VFS::registerArchives(&vfs, Files::Collections(base.options().mDataPaths),
            base.options().mArchives, true, &base.encoder());
        Resource::ResourceSystem resources(&vfs, 0, &base.encoder());
        Resource::BulletShapeManager shapes(&vfs, resources.getSceneManager(), resources.getNifFileManager(), 0);
        std::string model;
        size_t examined = 0;
        for (const auto& record : base.store().get<ESM::Static>())
        {
            if (++examined > 256) break;
            const VFS::Path::Normalized path("meshes/" + record.mModel);
            if (!path.value().ends_with(".nif")) continue;
            const auto shape = shapes.getShape(path);
            if (!shape || !shape->mCollisionShape || shape->isAnimated()) continue;
            model = path.value();
            break;
        }
        require(!model.empty(), "No bounded stock collision mesh for admission fixture");
        // Identical NIF bytes; the stock xmodel naming convention marks the
        // second resource's collision children animated without changing geometry.
        for (const auto* name : {"collision.nif", "xcollision.nif"})
        {
            const auto input = vfs.get(VFS::Path::toNormalized(model));
            std::ofstream output(scratch / "meshes" / name, std::ios::binary);
            output << input->rdbuf();
            require(bool(output), "Scene admission mesh copy failed");
        }
        const auto id = [](const char* name) { return ESM::RefId::stringRefId(name); };
        {
            std::ofstream stream(scratch / "Admission.esm", std::ios::binary);
            ESM::ESMWriter out; out.setVersion(); out.setFormatVersion(ESM::DefaultFormatVersion); out.setType(1);
            out.save(stream);
            const auto write = [&](const auto& record) {
                const auto type = record.sRecordId;
                out.startRecord(type, 0); record.save(out); out.endRecord(type);
            };
            ESM::Class klass; klass.blank(); klass.mId = id("admission_class"); write(klass);
            ESM::Race race; race.blank(); race.mId = id("admission_race"); write(race);
            ESM::Static geometry; geometry.blank(); geometry.mId = id("fixed_geometry");
            geometry.mModel = "collision.nif"; write(geometry);
            geometry.mId = id("animated_geometry"); geometry.mModel = "xcollision.nif"; write(geometry);
            ESM::Creature actor; actor.blank(); actor.mId = id("fixed_actor");
            actor.mModel = "placement-obstruction.osgt"; actor.mData.mHealth = 100; write(actor);
            ESM::Script script; script.blank(); script.mId = id("gate_controller_m47");
            script.mScriptText = "begin gate_controller_m47\nDisable\nend"; write(script);
            ESM::Activator scripted; scripted.blank(); scripted.mId = id("scripted_geometry");
            scripted.mModel = "collision.nif"; scripted.mScript = script.mId; write(scripted);
            uint32_t reference = 0;
            for (const auto* name : {"Fixed scene", "Animated scene", "Scripted scene"})
            {
                ESM::Cell cell; cell.blank(); cell.mName = name; cell.mData.mFlags = ESM::Cell::Interior; cell.updateId();
                out.startRecord(ESM::Cell::sRecordId, 0); cell.save(out);
                const bool isScripted = cell.mName == "Scripted scene";
                if (!isScripted)
                {
                    ESM::CellRef ref; ref.blank(); ref.mRefNum = {++reference, 0};
                    ref.mRefID = id("fixed_actor");
                    ref.save(out);
                }
                ESM::CellRef ref; ref.blank(); ref.mRefNum = {++reference, 0};
                ref.mRefID = isScripted ? scripted.mId
                    : cell.mName == "Animated scene" ? id("animated_geometry") : id("fixed_geometry");
                ref.mPos.pos[0] = 512; ref.save(out);
                out.endRecord(ESM::Cell::sRecordId);
            }
            out.close();
        }
        LoadoutOptions options; options.mDataPaths = {scratch}; options.mContent = {"Admission.esm"};
        options.mEncoding = "win1252";
        Loadout loadout(std::move(options));
        PlacementScene placement(loadout, id("Fixed scene"), {});
        const auto fingerprint = placement.fingerprint();
        bool rejected = false;
        try { PlacementScene invalid(loadout, id("Scripted scene"), {}); }
        catch (const std::invalid_argument& error)
        { rejected = std::string_view(error.what()).find("unavailable script services") != std::string_view::npos; }
        require(rejected && placement.fingerprint() == fingerprint, "Arbitrary placement script bypassed scene admission");
        const auto collision = [&](const char* name) {
            return std::make_unique<InteriorActorScene>(loadout, name, loadout.placedActors(name).at(0).mIdentity,
                "meshes/collision.nif", "meshes/collision.nif");
        };
        auto fixed = collision("Fixed scene");
        const auto prior = fixed->fingerprint();
        rejected = false;
        try { (void)collision("Animated scene"); }
        catch (const std::invalid_argument& error)
        { rejected = std::string_view(error.what()).find("Animated collision requires CPU evaluation") != std::string_view::npos; }
        require(rejected && fixed->fingerprint() == prior,
            "Animated object collision bypassed admission or changed the existing scene");
        std::cout << "scene admission: arbitrary placement scripts and animated objects reject; fixed scenery and actor hulls remain admitted\n";
    }

    void writeDoorFixtureModel(const std::filesystem::path& scratch)
    {
        osg::ref_ptr<osg::ShapeDrawable> door = new osg::ShapeDrawable(new osg::Box({60, 0, 70}, 120, 4, 140));
        if (!osgDB::writeNodeFile(*door, (scratch / "meshes" / "npc-door.osgt").string()))
            throw std::runtime_error("Could not write synthetic door collision geometry");
    }
    void writePlacementFixtureModels(const std::filesystem::path& scratch, float floorHalfExtent)
    {
        std::filesystem::create_directories(scratch / "meshes");
        const auto write = [&](osg::Node* node, const char* name) {
            osg::ref_ptr<osg::Node> owned = node;
            if (!osgDB::writeNodeFile(*node, (scratch / "meshes" / name).string()))
                throw std::runtime_error("Could not write synthetic placement geometry");
        };
        write(new osg::ShapeDrawable(new osg::Box({3,4,5},2,4,6)), "placement-item.osgt");
        write(new osg::ShapeDrawable(new osg::Box({0,0,30},70,45,60)), "placement-container.osgt");
        write(new osg::ShapeDrawable(new osg::Box({0,0,70},160,100,140)), "placement-obstruction.osgt");
        write(new osg::ShapeDrawable(new osg::Box({8,10,5},8,12,6)), "placement-gold.osgt");
        const auto plane = [](float half) {
            const osg::Vec3f vertices[]{{-half,-half,0},{half,-half,0},{half,half,0},{-half,half,0}};
            auto* mesh = new osg::Geometry;
            mesh->setVertexArray(new osg::Vec3Array(std::begin(vertices),std::end(vertices)));
            mesh->addPrimitiveSet(new osg::DrawArrays(GL_QUADS,0,4));
            return mesh;
        };
        write(plane(floorHalfExtent), "placement-floor.osgt");
        write(plane(35), "placement-table.osgt");
    }
    DropPlacementView placementTestView(float x, float z, bool miss)
    {
        const auto view = osg::Matrixd::lookAt(osg::Vec3d(x,-120,100),osg::Vec3d(x,0,miss ? 200 : z),osg::Vec3d(0,0,1));
        const auto projection = osg::Matrixd::perspective(60,1,5,1000);
        DropPlacementView result;
        std::copy_n(view.ptr(),16,result.view.begin());
        std::copy_n(projection.ptr(),16,result.projection.begin());
        return result;
    }
    void checkItemPlacement()
    {
        const auto require = [](bool value, const char* message) {
            if (!value) throw std::runtime_error(message);
        };
        osg::ref_ptr<osg::Geometry> floor = new osg::Geometry;
        floor->setNodeMask(MWRender::Mask_Terrain);
        const osg::Vec3f vertices[]{{-500,-500,0},{500,-500,0},{500,500,0},{-500,500,0}};
        floor->setVertexArray(new osg::Vec3Array(std::begin(vertices), std::end(vertices)));
        floor->addPrimitiveSet(new osg::DrawArrays(GL_QUADS, 0, 4));
        osg::ref_ptr<osg::Group> scene = new osg::Group;
        scene->addChild(floor);
        const auto ray = [&](const osg::Vec3f& from, const osg::Vec3f& to) {
            const auto hit = MWRender::castSceneRay(*scene, from, to);
            return MWWorld::ItemPlacementHit{hit.mHit, hit.mHitPointWorld, hit.mHitNormalWorld};
        };
        ESM::Position actor{{0,0,60},{0.4f,0.2f,0.9f}};
        const auto ground = MWWorld::groundItemPlacement(actor, ray);
        require(ground.asVec3() == osg::Vec3f(0,0,0) && ground.rot[0] == 0
            && ground.rot[1] == 0 && ground.rot[2] == actor.rot[2], "Ground placement or upright yaw changed");
        const auto miss = MWWorld::groundItemPlacement(actor, [&](auto from, auto to) {
            require(from == osg::Vec3f(0,0,80) && to == osg::Vec3f(0,0,-999920), "Stock downward ray changed");
            return MWWorld::ItemPlacementHit{};
        });
        require(miss.asVec3() == actor.asVec3(), "Ground miss must keep actor position");
        osg::ref_ptr<osg::Camera> camera = new osg::Camera;
        camera->setViewMatrixAsLookAt({0,-100,100}, {0,0,0}, {0,0,1});
        camera->setProjectionMatrixAsPerspective(60, 1, 5, 1000);
        camera->addChild(scene);
        auto hit = MWRender::castSceneCameraRay(*camera, .5f, .5f, MWWorld::ItemPlacementDistance);
        require(hit.mHit && hit.mHitPointWorld.length() < .001f, "Stock camera floor ray missed");
        require(MWWorld::canPlaceItem({hit.mHit, hit.mHitPointWorld, hit.mHitNormalWorld}), "Floor rejected");
        camera->setViewMatrixAsLookAt({0,-300,300}, {0,0,0}, {0,0,1});
        require(!MWRender::castSceneCameraRay(*camera,.5f,.5f,MWWorld::ItemPlacementDistance).mHit,
            "Camera query exceeded stock distance");
        for (float degrees : {0.f, 29.f, 30.f, 31.f, 90.f})
        {
            const float angle = osg::DegreesToRadians(degrees);
            const bool allowed = MWWorld::canPlaceItem({true, {}, {std::sin(angle),0,std::cos(angle)}});
            require(allowed == (degrees < 30), "Stock slope boundary changed");
        }
        require(!MWWorld::canPlaceItem({}), "Cursor miss must select ground fallback");
        osg::ref_ptr<osg::Group> empty = new osg::Group;
        require(!MWWorld::adjustItemPlacement(actor,*empty), "Missing bounds must preserve the stock no-adjustment path");
        osg::ref_ptr<SceneUtil::PositionAttitudeTransform> item = new SceneUtil::PositionAttitudeTransform;
        item->setPosition({100,200,40});
        item->addChild(new osg::ShapeDrawable(new osg::Box({3,4,5},2,4,6)));
        ESM::Position position{{100,200,40},{0,0,0}};
        require(MWWorld::adjustItemPlacement(position,*item)->asVec3() == osg::Vec3f(97,196,38),
            "Item bounds must center XY and align the bottom to the surface");
        require(item->getPosition() == position.asVec3(), "Placement query mutated its scene");
        item->setScale({2,2,2});
        require(MWWorld::adjustItemPlacement(position,*item)->asVec3() == osg::Vec3f(94,192,36),
            "Scaled item bounds were ignored");
        osg::ref_ptr<osg::ShapeDrawable> particle = new osg::ShapeDrawable(new osg::Box({0,0,-1000},100));
        particle->setNodeMask(MWRender::Mask_ParticleSystem);
        item->addChild(particle);
        require(MWWorld::adjustItemPlacement(position,*item)->asVec3() == osg::Vec3f(94,192,36),
            "Particles altered placement bounds");
    }
}
