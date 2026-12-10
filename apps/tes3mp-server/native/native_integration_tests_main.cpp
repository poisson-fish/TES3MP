#include <apps/openmw/mwclass/classes.hpp>
#include <tes3mp/test_support/test_runner.hpp>

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

namespace TES3MP::Native::Testing
{
    std::filesystem::path& integrationConfigDirStorage()
    {
        static std::filesystem::path path;
        return path;
    }

    const std::filesystem::path& integrationConfigDir()
    {
        return integrationConfigDirStorage();
    }

    std::filesystem::path integrationSettingsFile()
    {
        return std::filesystem::path(TES3MP_SETTINGS_DEFAULT_CFG);
    }

    std::filesystem::path freshIntegrationScratch(std::string_view tag)
    {
        static std::atomic<std::uint64_t> counter{ 0 };
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        auto path = std::filesystem::temp_directory_path()
            / ("tes3mp-native-int-" + std::string(tag) + "-" + std::to_string(tick) + "-"
                + std::to_string(++counter));
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
        return path;
    }
}

int main(int argc, char** argv)
{
    MWClass::registerClasses();
    std::vector<char*> forwarded;
    forwarded.push_back(argv[0]);
    for (int i = 1; i < argc; ++i)
    {
        const std::string_view arg(argv[i]);
        if (arg == "--config" && i + 1 < argc)
            TES3MP::Native::Testing::integrationConfigDirStorage() = std::filesystem::absolute(argv[++i]);
        else if (arg.starts_with("--config="))
            TES3MP::Native::Testing::integrationConfigDirStorage() = std::filesystem::absolute(arg.substr(9));
        else
            forwarded.push_back(argv[i]);
    }
    if (TES3MP::Native::Testing::integrationConfigDir().empty())
    {
        if (const char* env = std::getenv("TES3MP_OPENMW_CFG_DIR"); env && *env)
            TES3MP::Native::Testing::integrationConfigDirStorage() = std::filesystem::absolute(env);
    }
    bool listOnly = false;
    for (std::size_t i = 1; i < forwarded.size(); ++i)
        if (std::string_view(forwarded[i]) == "--list")
            listOnly = true;
    if (!listOnly && TES3MP::Native::Testing::integrationConfigDir().empty())
    {
        std::cerr << "Usage: " << argv[0] << " --config <openmw-cfg-dir> [--list] [--filter <name>]\n";
        return 2;
    }
    return TES3MP::TestSupport::runRegisteredTests(static_cast<int>(forwarded.size()), forwarded.data());
}
