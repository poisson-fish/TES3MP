"""Temporary guards for OpenMW seams outside the standalone C++ test targets.

Object authority, replication, and adapter behavior have executable tests. These
source guards cover the remaining player/desktop/CLI glue, not gameplay proof;
retire them when that glue has executable integration coverage.
"""

import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class InteractiveObjectContractTests(unittest.TestCase):
    def test_activation_intercepts_before_local_script_execution(self):
        source = (ROOT / "apps/openmw/mwworld/player.cpp").read_text(encoding="utf-8")
        start = source.index("void Player::activate()")
        self.assertLess(source.index("mActivationInterceptor(toActivate, player)", start),
                        source.index("objectActivated(toActivate, player)", start))

    def test_desktop_door_presentation_retains_validation_guards(self):
        source = (ROOT / "apps/openmw/tes3mp/desktop_providers.cpp").read_text(encoding="utf-8")
        start = source.index("ProviderResult applyNativeDoors(")
        end = source.index("nativeDoors.swap(installedDoors);", start)
        body = source[start:end]
        for guard in (
            "MWWorld::localPlacedRef(next.placement",
            "if (ptr.isEmpty()) return ProviderResult::ContentMappingFailed;",
            "if (next.angle < closed || next.angle > opened) return ProviderResult::ContentMappingFailed;",
            "if (!world->applyDoorAngle(ptr, next.angle)) return ProviderResult::PresentationFailed;",
            "world->clearDoorAuthority();",
        ):
            self.assertTrue(guard in body, f"applyNativeDoors: missing guard {guard}")


if __name__ == "__main__":
    unittest.main()
