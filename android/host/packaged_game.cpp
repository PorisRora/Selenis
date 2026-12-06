// SPDX-License-Identifier: GPL-3.0-or-later
#include "packaged_game.hpp"
#include "selenis/directory_resources.hpp"
#include "selenis/packs.hpp"
#include <algorithm>
#include <fstream>
#include <map>
#include <stdexcept>
#include <utility>

namespace selenis {

// A game directory supplies one PFS family. Numbered siblings override the
// base in descending order. An unrelated patch archive is a separate family.
PackagedGame open_packaged_game(const std::filesystem::path& selected,
                               std::string_view preferred_section,
                               std::vector<std::filesystem::path> extra_packs,
                               const std::map<std::string, int>& document_packs) {
    namespace fs = std::filesystem;
    const bool packs_only = selected.empty() && !document_packs.empty();
    if (!packs_only && (selected.empty() || !fs::is_directory(fs::symlink_status(selected))))
        throw std::invalid_argument("expected a regular game directory");
    const auto directory = packs_only ? fs::path{} : fs::canonical(selected);
    PackagedGame game;
    game.directory = directory;
    game.packs = std::move(extra_packs);

    std::map<std::string, fs::path> files;
    std::vector<std::string> families;
    auto add_name = [&](const fs::path& path) {
        const auto name = path.filename().u8string();
        auto key = name;
        for (auto& byte : key) if (byte >= 'A' && byte <= 'Z') byte += 'a' - 'A';
        const auto pfs = key.rfind(".pfs");
        if (pfs == key.npos || (pfs + 4 != key.size() && key[pfs + 4] != '.')) return;
        if (!files.emplace(key, path).second)
            throw std::invalid_argument("ambiguous PFS name in game directory");
        if (key.size() == pfs + 4) families.push_back(key);
    };
    if (!packs_only)
        for (const auto& file : fs::directory_iterator(directory)) add_name(file.path());
    for (const auto& doc : document_packs) add_name(directory / doc.first);
    std::string base;
    if (files.count("root.pfs")) base = "root.pfs";
    else if (families.size() == 1) base = families.front();
    else throw std::invalid_argument("game directory requires root.pfs or one unambiguous PFS family");

    const auto prefix = base + '.';
    std::map<unsigned, fs::path, std::greater<unsigned>> volumes;
    for (auto entry = files.lower_bound(prefix); entry != files.end() && entry->first.compare(0, prefix.size(), prefix) == 0; ++entry) {
        const auto number = std::string_view(entry->first).substr(prefix.size());
        if (number.empty() || number.size() > 3 || number.find_first_not_of("0123456789") != number.npos) continue;
        const auto ordinal = static_cast<unsigned>(std::stoi(std::string(number)));
        if (!volumes.emplace(ordinal, entry->second).second)
            throw std::invalid_argument("ambiguous PFS volume number in game directory");
    }
    if (volumes.size() >= 32) throw std::length_error("too many PFS volumes in game directory");
    for (const auto& volume : volumes) game.packs.push_back(volume.second);
    game.packs.push_back(files.at(base));

    std::map<std::string, std::string> loose_startup;
    if (!packs_only) for (const auto* name : {"system.ini", "tag.ini", "macro.iet", "debug/lua/index.lua"}) {
        const auto path = directory / name;
        const auto status = fs::symlink_status(path);
        if (!fs::exists(status)) continue;
        if (path.parent_path() != directory &&
            (!fs::is_directory(fs::symlink_status(directory / "debug")) ||
             !fs::is_directory(fs::symlink_status(directory / "debug" / "lua"))))
            throw std::invalid_argument("loose debug startup directory must be a regular directory");
        if (!fs::is_regular_file(status) || fs::file_size(path) > maximum_script_bytes)
            throw std::invalid_argument(std::string("loose startup resource must be a regular bounded file: ") + name);
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto size = input.tellg();
        if (size < 0 || static_cast<std::uint64_t>(size) > maximum_script_bytes)
            throw std::runtime_error(std::string("cannot size loose startup resource: ") + name);
        std::string data(static_cast<std::size_t>(size), '\0');
        input.seekg(0);
        if (!input.read(data.data(), static_cast<std::streamsize>(data.size())))
            throw std::runtime_error(std::string("cannot read loose startup resource: ") + name);
        loose_startup.emplace(name, std::move(data));
    }
    std::vector<std::shared_ptr<const Resources>> mounts;
    if (!loose_startup.empty()) mounts.push_back(std::make_shared<MemoryResources>(std::move(loose_startup)));
    DirectoryResourceLimits loose_limits;
    loose_limits.max_read_bytes = 64 * 1024 * 1024;
    if (!packs_only && fs::is_directory(directory / "system"))
        mounts.push_back(std::make_shared<ReadOnlyDirectoryResources>(directory / "system", "system", loose_limits));
    if (!packs_only && fs::is_directory(directory / "movie"))
        mounts.push_back(std::make_shared<ReadOnlyDirectoryResources>(directory / "movie", "movie", loose_limits));
    FilePackLimits pack_limits;
    pack_limits.max_read_bytes = 64 * 1024 * 1024;
    const auto models = directory / "image" / "fg";
    if (!packs_only && fs::is_directory(models)) {
        const bool has_models = std::any_of(fs::recursive_directory_iterator(models),
            fs::recursive_directory_iterator(), [](const fs::directory_entry& file) {
                auto suffix = file.path().extension().u8string();
                for (char& c : suffix) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
                return suffix == ".psb" && fs::is_regular_file(file.symlink_status());
            });
        if (has_models) {
            game.emote_directory = models;
            mounts.push_back(std::make_shared<ReadOnlyDirectoryResources>(models, "image/fg", loose_limits));
        }
    }
    for (const auto& pack : game.packs) {
#ifdef __ANDROID__
        const auto doc = document_packs.find(pack.filename().u8string());
        if (doc != document_packs.end()) {
            mounts.push_back(std::make_shared<FilePackResources>(doc->second, pack.filename().u8string(), pack_limits));
            continue;
        }
#endif
        mounts.push_back(open_pack(pack, pack_limits));
    }
    game.resources = std::make_shared<ResourceChain>(std::move(mounts));
    auto& startup = game.startup;
    startup.profile = SystemConfigurationProfile::embedding_section;
    startup.source_encoding = SystemIniSourceEncoding::utf8;
    if (preferred_section != "WINDOWS" && preferred_section != "ANDROID")
        throw std::invalid_argument("game host requires a WINDOWS or ANDROID section preference");
    startup.section = preferred_section;
    auto ini_result = read_system_configuration(*game.resources, startup);
    if (!ini_result.document.sections().count(startup.section)) {
        startup.section = preferred_section == "ANDROID" ? "WINDOWS" : "ANDROID";
        if (!ini_result.document.sections().count(startup.section))
            throw std::invalid_argument("game system.ini requires a WINDOWS or ANDROID section");
        ini_result.configuration = read_system_ini_section(ini_result.document, startup.section);
    }
    const auto& configuration = ini_result.configuration;
    if (configuration.width < 1 || configuration.height < 1
        || configuration.width > 1920 || configuration.height > 1080)
        throw std::invalid_argument("game system.ini dimensions are outside the host viewport");
    game.boot = resource_key(configuration.boot);
    game.display = std::move(ini_result.configuration);
    return game;
}

} // namespace selenis
