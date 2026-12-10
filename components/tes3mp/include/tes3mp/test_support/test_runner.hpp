#ifndef TES3MP_TEST_SUPPORT_TEST_RUNNER_HPP
#define TES3MP_TEST_SUPPORT_TEST_RUNNER_HPP

#include <exception>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace TES3MP::TestSupport
{
    struct TestFailure : std::runtime_error
    {
        using std::runtime_error::runtime_error;
    };

    struct TestCaseEntry
    {
        std::string_view name;
        void (*fn)();
    };

    struct CorpusHandlerEntry
    {
        std::string_view name;
        int (*writeFn)(const std::filesystem::path&);
        int (*verifyFn)(const std::filesystem::path&);
    };

    inline std::vector<TestCaseEntry>& testRegistry()
    {
        static std::vector<TestCaseEntry> registry;
        return registry;
    }

    inline std::vector<CorpusHandlerEntry>& corpusRegistry()
    {
        static std::vector<CorpusHandlerEntry> registry;
        return registry;
    }

    struct TestCaseRegistrar
    {
        TestCaseRegistrar(std::string_view name, void (*fn)())
        {
            testRegistry().push_back(TestCaseEntry{ name, fn });
        }
    };

    struct CorpusHandlerRegistrar
    {
        CorpusHandlerRegistrar(std::string_view name, int (*writeFn)(const std::filesystem::path&),
            int (*verifyFn)(const std::filesystem::path&))
        {
            corpusRegistry().push_back(CorpusHandlerEntry{ name, writeFn, verifyFn });
        }
    };

    inline void check(bool condition, std::string_view expr, const char* file, int line, std::string_view message = {})
    {
        if (condition)
            return;
        std::string text = std::string(file) + ":" + std::to_string(line) + ": check failed: " + std::string(expr);
        if (!message.empty())
            text += " (" + std::string(message) + ")";
        throw TestFailure(text);
    }

    inline int runRegisteredTests(int argc, char** argv)
    {
        if (argc == 4
            && (std::string_view(argv[1]) == "--write-corpus" || std::string_view(argv[1]) == "--verify-corpus"))
        {
            const bool write = std::string_view(argv[1]) == "--write-corpus";
            const std::string_view corpusName(argv[2]);
            const std::filesystem::path directory(argv[3]);
            for (const auto& handler : corpusRegistry())
            {
                if (handler.name == corpusName)
                    return write ? handler.writeFn(directory) : handler.verifyFn(directory);
            }
            std::cerr << "Unknown corpus handler: " << corpusName << '\n';
            return 1;
        }

        bool listOnly = false;
        std::vector<std::string_view> filters;
        for (int i = 1; i < argc; ++i)
        {
            const std::string_view arg(argv[i]);
            if (arg == "--list")
                listOnly = true;
            else if (arg == "--filter" && i + 1 < argc)
                filters.emplace_back(argv[++i]);
            else if (arg.starts_with("--filter="))
                filters.emplace_back(arg.substr(9));
            else if (!arg.starts_with("--"))
                filters.emplace_back(arg);
        }

        const auto& cases = testRegistry();
        if (listOnly)
        {
            for (const auto& entry : cases)
                std::cout << entry.name << '\n';
            return 0;
        }

        auto matches = [&](std::string_view name) {
            if (filters.empty())
                return true;
            for (const auto filter : filters)
            {
                if (name == filter || name.find(filter) != std::string_view::npos)
                    return true;
            }
            return false;
        };

        std::size_t matched = 0;
        std::size_t failed = 0;
        for (const auto& entry : cases)
        {
            if (!matches(entry.name))
                continue;
            ++matched;
            try
            {
                entry.fn();
                std::cout << "[PASS] " << entry.name << '\n';
            }
            catch (const std::exception& error)
            {
                ++failed;
                std::cerr << "[FAIL] " << entry.name << ": " << error.what() << '\n';
            }
            catch (...)
            {
                ++failed;
                std::cerr << "[FAIL] " << entry.name << ": unknown exception\n";
            }
        }

        if (matched == 0)
        {
            std::cerr << "No test cases matched filter.\n";
            return 1;
        }
        std::cout << (matched - failed) << "/" << matched << " test cases passed.\n";
        return failed == 0 ? 0 : 1;
    }
}

#define TES3MP_TEST_CONCAT_IMPL(a, b) a##b
#define TES3MP_TEST_CONCAT(a, b) TES3MP_TEST_CONCAT_IMPL(a, b)

#define TES3MP_TEST_CASE(test_name)                                                                                    \
    static void TES3MP_TEST_CONCAT(tes3mp_test_fn_, __LINE__)();                                                       \
    static const ::TES3MP::TestSupport::TestCaseRegistrar TES3MP_TEST_CONCAT(tes3mp_test_reg_, __LINE__)(              \
        test_name, &TES3MP_TEST_CONCAT(tes3mp_test_fn_, __LINE__));                                                    \
    static void TES3MP_TEST_CONCAT(tes3mp_test_fn_, __LINE__)()

#define TES3MP_REGISTER_CORPUS(corpus_name, write_fn, verify_fn)                                                       \
    static const ::TES3MP::TestSupport::CorpusHandlerRegistrar TES3MP_TEST_CONCAT(tes3mp_corpus_reg_, __LINE__)(       \
        corpus_name, &(write_fn), &(verify_fn))

#define TES3MP_REQUIRE(...) ::TES3MP::TestSupport::check(static_cast<bool>(__VA_ARGS__), #__VA_ARGS__, __FILE__, __LINE__)
#define TES3MP_REQUIRE_MSG(cond, msg)                                                                                  \
    ::TES3MP::TestSupport::check(static_cast<bool>(cond), #cond, __FILE__, __LINE__, (msg))

#endif
