#ifndef TES3MP_NATIVE_INVENTORY_SERVICE_TESTS_HPP
#define TES3MP_NATIVE_INVENTORY_SERVICE_TESTS_HPP
#include <filesystem>
#include <string_view>

namespace TES3MP::Native::Testing
{
    void checkCustomBodyResources(const std::filesystem::path&, const std::filesystem::path&);
    void checkCanonicalRuntime(const std::filesystem::path&, const std::filesystem::path&,
        const std::filesystem::path&, std::string_view scenario);
    void checkExteriorReferences(const std::filesystem::path& scratch);
    void checkPlayerAreas(const std::filesystem::path& scratch);
    void checkPlacedContainers(const std::filesystem::path& scratch);
    void checkPlacedActors(const std::filesystem::path& scratch);
    void checkLeveledActors(const std::filesystem::path& scratch);
    void checkPlacedItems(const std::filesystem::path& scratch);
}
#endif
