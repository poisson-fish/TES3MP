"""Temporary UI-hook guards; inventory behavior belongs to the C++ tests.

Dependency guards live in test_tes3mp_target_boundaries.py. Retire the source
ordering check when the OpenMW UI hooks have executable integration coverage.
"""

import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


class InventoryContractTests(unittest.TestCase):
    def test_desktop_inventory_rebuild_cancels_borrowed_drag(self):
        source = (ROOT / "apps/openmw/tes3mp/desktop_providers.cpp").read_text(encoding="utf-8")
        start = source.index("ProviderResult applyInventory(")
        self.assertLess(source.index("cancelDrag()", start), source.index("inventory.clearAuthoritative", start),
                        "Cancel a borrowed drag before presentation nodes can change identity")

    def test_cpp_test_runner_assertions_remain_active_in_release_builds(self):
        runner = (ROOT / "components/tes3mp/include/tes3mp/test_support/test_runner.hpp").read_text(encoding="utf-8")
        self.assertIn("#define TES3MP_REQUIRE(", runner)
        self.assertNotIn("assert(", runner)
        source = (ROOT / "components/tes3mp/tests/inventory_replication_tests.cpp").read_text(encoding="utf-8")
        self.assertIn("TES3MP_TEST_CASE(", source)

    def test_openmw_inventory_ui_intercepts_before_local_mutation(self):
        cases = (
            ("itemmodel.cpp", "MWWorld::Ptr ItemModel::moveItem",
             "interceptTransfer(item, count", "removeItem(item, count);"),
            ("inventorywindow.cpp", "void InventoryWindow::pickUpObject",
             "sPickupItemInterceptor(object)", "breakInvisibility(player)"),
            ("inventorywindow.cpp", "void InventoryWindow::useItem",
             "sUseItemInterceptor", "ptr.getClass().use"),
            ("inventorywindow.cpp", "bool InventoryWindow::ensureSelectedItemUnequipped",
             "sUseItemInterceptor(item.mBase)", "invStore.unequipItemQuantity"),
            ("containeritemmodel.cpp", "bool ContainerItemModel::onTakeItem",
             "interceptTransfer", "itemTaken"),
            ("container.cpp", "void ContainerWindow::onTakeAllButtonClicked",
             "mModel->interceptTakeAll(*playerModel)", "invStore.unequipItem"),
            ("container.cpp", "void ContainerWindow::onDisposeCorpseButtonClicked",
             "if (ItemModel::hasTransferInterceptor())", "onTakeAllButtonClicked(mTakeButton)"),
        )
        for name, function, interceptor, mutation in cases:
            with self.subTest(source=name):
                source = (ROOT / "apps/openmw/mwgui" / name).read_text(encoding="utf-8")
                start = source.index(function)
                self.assertLess(source.index(interceptor, start), source.index(mutation, start),
                                f"{name}: multiplayer interception must precede local mutation")


if __name__ == "__main__":
    unittest.main()
