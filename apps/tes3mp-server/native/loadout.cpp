#include "loadout.hpp"
#include <components/fallback/validate.hpp>

#include <fstream>
#include <sstream>
#include <stdexcept>

#include <boost/program_options/options_description.hpp>
#include <boost/program_options/variables_map.hpp>

#include <apps/openmw/mwworld/esmloader.hpp>
#include <components/esm/format.hpp>
#include <components/files/configurationmanager.hpp>
#include <components/files/conversion.hpp>
#include <components/files/hash.hpp>
#include <components/files/openfile.hpp>
#include <components/misc/strings/lower.hpp>

namespace TES3MP::Native
{
    LoadoutOptions readLoadoutOptions(int argc, const char* const argv[])
    {
        namespace bpo = boost::program_options;
        bpo::options_description description("Native TES3 content loader");
        Files::ConfigurationManager::addCommonOptions(description);
        description.add_options()(
            "data", bpo::value<Files::MaybeQuotedPathContainer>()->default_value({}, "")->multitoken()->composing())(
            "data-local", bpo::value<Files::MaybeQuotedPath>()->default_value({}, ""))(
            "content", bpo::value<std::vector<std::string>>()->default_value({}, "")->multitoken()->composing())(
            "fallback-archive", bpo::value<std::vector<std::string>>()->default_value({}, "")->multitoken()->composing())(
            "fallback", bpo::value<Fallback::FallbackMap>()->default_value(Fallback::FallbackMap(), "")->multitoken()->composing())(
            "encoding", bpo::value<std::string>()->default_value("win1252"));
        bpo::variables_map variables;
        Files::parseArgs(argc, argv, variables, description);
        Files::ConfigurationManager config(true);
        config.processPaths(variables, std::filesystem::current_path());
        config.readConfiguration(variables, description, true);
        bpo::notify(variables);

        LoadoutOptions result;
        result.mConfigPaths = config.getActiveConfigPaths();
        result.mDataPaths = Files::asPathContainer(variables["data"].as<Files::MaybeQuotedPathContainer>());
        const auto& local = variables["data-local"].as<Files::MaybeQuotedPath>();
        if (!local.empty())
            result.mDataPaths.push_back(local);
        config.filterOutNonExistingPaths(result.mDataPaths);
        result.mContent = variables["content"].as<std::vector<std::string>>();
        result.mEncoding = variables["encoding"].as<std::string>();
        result.mArchives = variables["fallback-archive"].as<std::vector<std::string>>();
        result.mFallbacks = variables["fallback"].as<Fallback::FallbackMap>().mMap;
        return result;
    }

    Loadout::Loadout(LoadoutOptions options)
        : mOptions(std::move(options))
        , mEncoder(ToUTF8::calculateEncoding(mOptions.mEncoding))
    {
        if (mOptions.mContent.empty() || mOptions.mContent.size() > 1024)
            throw std::runtime_error("Expected 1..1024 configured content files");
        mVersions.resize(mOptions.mContent.size(), -1);
        Files::Collections collections(mOptions.mDataPaths);
        MWWorld::EsmLoader loader(mStore, mReaders, &mEncoder, mVersions);
        for (std::size_t i = 0; i < mOptions.mContent.size(); ++i)
        {
            const auto& name = mOptions.mContent[i];
            const auto path = collections.getPath(name);
            const auto extension = Misc::StringUtils::lowerCase(Files::pathToUnicodeString(path.extension()));
            if (extension == ".omwscripts")
            {
                mStore.addOMWScripts(path);
            }
            else
            {
                if (extension != ".esm" && extension != ".esp" && extension != ".omwgame" && extension != ".omwaddon"
                    && extension != ".project")
                    throw std::runtime_error("Unsupported content extension: " + extension);
                auto stream = Files::openBinaryInputFileStream(path);
                if (ESM::readFormat(*stream) != ESM::Format::Tes3)
                    throw std::runtime_error("Native loadout supports TES3 only: " + name);
                int index = static_cast<int>(i);
                loader.load(path, index, nullptr);
            }
            mFiles.push_back(path);
        }
        mStore.setUp();
        mStore.validateRecords(mReaders);
    }

    std::string Loadout::contentFingerprint() const
    {
        if (!mContentFingerprint.empty())
            return mContentFingerprint;
        std::ostringstream result;
        result << mOptions.mEncoding << '\n';
        for (size_t i = 0; i < mFiles.size(); ++i)
        {
            auto stream = Files::openBinaryInputFileStream(mFiles[i]);
            const auto hash = Files::getHash(mOptions.mContent[i], *stream);
            result << mOptions.mContent[i].size() << ':' << mOptions.mContent[i] << '\n'
                << hash[0] << ':' << hash[1] << '\n';
        }
        mContentFingerprint = result.str();
        return mContentFingerprint;
    }
}
