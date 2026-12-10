import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


class ReplicatedActorContractTests(unittest.TestCase):
    def test_character_bodies_are_owned_and_survive_equipment_replacement(self):
        renderer = (ROOT / "apps/openmw/mwrender/replicatedactor.cpp").read_text(encoding="utf-8")
        provider = (ROOT / "apps/openmw/tes3mp/desktop_providers.cpp").read_text(encoding="utf-8")
        adapter = (ROOT / "apps/openmw/tes3mp/adapter.cpp").read_text(encoding="utf-8")
        constructor = renderer.index("Impl(RenderingManager& rendering")
        override = renderer.index("mPtr.get<ESM::NPC>()->mBase = &*mBody", constructor)
        insert = renderer.index("insertReplicatedActor(mPtr, store, equipment)", constructor)
        self.assertLess(override, insert, "owned body must precede resource construction")
        self.assertTrue("std::optional<ESM::NPC> mBody;" in renderer, "replica must own its immutable base")
        self.assertTrue("characterBodies ? &playerBodies.at(remote.lastObserved->playerId()) : nullptr" in provider,
                        "equipment replacement must retain the selected body")
        self.assertTrue("if (characterBodies && body == playerBodies.end()) continue;" in provider,
                        "fresh players must not render template bodies")
        self.assertTrue("playerAppearances.clear();" in provider and "playerBodies.clear();" in provider,
                        "disconnect must clear selected bodies")
        self.assertLess(adapter.index("mPresentation.setPlayerAppearances("), adapter.index("mPresentation.applyAuthoritative("),
                        "body membership must precede movement setup")
        self.assertFalse("insertStatic(" in provider, "remote bodies must not edit winning records")

    def test_old_transient_npc_initializer_is_removed(self):
        self.assertFalse((ROOT / "apps/openmw/mwrender/transientactorpresentation.cpp").exists())
        self.assertFalse((ROOT / "apps/openmw/mwrender/transientactorpresentation.hpp").exists())
        npc = (ROOT / "apps/openmw/mwclass/npc.cpp").read_text(encoding="utf-8")
        header = (ROOT / "apps/openmw/mwclass/npc.hpp").read_text(encoding="utf-8")
        self.assertNotIn("ensureTransientPresentationData", npc + header)
        self.assertNotIn("initializeCustomData", npc + header)

    def test_replica_build_has_no_gameplay_registration_or_state_access(self):
        source = (ROOT / "apps/openmw/mwrender/replicatedactor.cpp").read_text(encoding="utf-8")
        for forbidden in (
                "registerPtr", "getInventoryStore", "getContainerStore", "getCreatureStats",
                "getNpcStats", "getMechanicsManager", "getPhysics", "getNavigator", "getLuaManager",
                "getPrng", "PtrHolder"):
            self.assertFalse(forbidden in source, f"replicatedactor.cpp must not reference {forbidden}")
        self.assertTrue("setNodeMask(Mask_ReplicatedActor)" in source, "replica must use Mask_ReplicatedActor")
        self.assertTrue("Context::ReplicatedActor" in source, "replica must use Context::ReplicatedActor")

    def test_canonical_root_motion_is_not_reapplied_by_animation(self):
        source = (ROOT / "apps/openmw/mwrender/replicatedactor.cpp").read_text(encoding="utf-8")
        self.assertTrue("setAccumulation(osg::Vec3f(1.f, 1.f, 0.f))" in source, "missing root motion mask")
        self.assertFalse("setAccumulation(osg::Vec3f(0.f, 0.f, 0.f))" in source, "unexpected zero accumulation")

    def test_visibility_role_is_rendered_but_not_intersected(self):
        vismask = (ROOT / "apps/openmw/mwrender/vismask.hpp").read_text(encoding="utf-8")
        rendering = (ROOT / "apps/openmw/mwrender/renderingmanager.cpp").read_text(encoding="utf-8")
        water = (ROOT / "apps/openmw/mwrender/water.cpp").read_text(encoding="utf-8")
        scenequery = (ROOT / "apps/openmw/mwrender/scenequery.cpp").read_text(encoding="utf-8")
        self.assertTrue("Mask_ReplicatedActor" in vismask, "missing Mask_ReplicatedActor in vismask.hpp")
        self.assertTrue("Mask_Actor | Mask_ReplicatedActor" in rendering, "missing shadow mask in renderingmanager.cpp")
        self.assertTrue("Mask_Player | Mask_Actor | Mask_ReplicatedActor" in water, "missing water mask")
        self.assertTrue("mask &= ~Mask_ReplicatedActor" in scenequery, "scenequery must exclude Mask_ReplicatedActor")

    def test_adapter_owns_opaque_handles_and_maps_typed_results(self):
        source = (ROOT / "apps/openmw/tes3mp/desktop_providers.cpp").read_text(encoding="utf-8")
        self.assertIn("std::unique_ptr<MWRender::ReplicatedActor>", source)
        self.assertIn("mapReplicatedActorResult", source)
        for result in (
                "InvalidAppearanceRecord", "MissingAppearanceDependency", "ResourceLoadFailed",
                "CapacityExceeded", "InvalidPose", "LifecycleViolation", "AnimationFallback"):
            self.assertIn(result, source)
        content_mapping = source.index("case Result::MissingAppearanceDependency:")
        resource_failure = source.index("case Result::ResourceLoadFailed:")
        presentation_mapping = source.index("case Result::CapacityExceeded:")
        self.assertLess(content_mapping, resource_failure)
        self.assertLess(resource_failure, presentation_mapping)

    def test_provider_reconciles_retimestamped_unchanged_revisions_idempotently(self):
        source = (ROOT / "apps/openmw/tes3mp/desktop_providers.cpp").read_text(encoding="utf-8")
        self.assertIn("sameReplicatedState", source)
        self.assertIn("entry->entityRevision() == found->second.lastObserved->entityRevision()", source)
        self.assertIn("contradictory same-revision observation", source)

    def test_provider_reconcile_scratch_space_is_capacity_bounded_without_heap_churn(self):
        source = (ROOT / "apps/openmw/tes3mp/desktop_providers.cpp").read_text(encoding="utf-8")
        self.assertIn("std::array<std::optional<EntityId>, MWRender::MaximumReplicatedActors> desired", source)
        self.assertNotIn("std::vector<EntityId> desired", source)


if __name__ == "__main__":
    unittest.main()
