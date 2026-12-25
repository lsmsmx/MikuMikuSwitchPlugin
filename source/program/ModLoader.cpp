#include "ModLoader.hpp"
#include "DatabaseLoader.hpp"
#include "Config.hpp"
#include "toml.hpp"
#include "lib.hpp"
#include "fs.hpp"
#include "macros.hpp"
#include "Allocator.hpp"
#include <algorithm>
#include <vector>
#include <string>
#include <cstring>

#define ADDR_INIT_ROM_DIR    FIX(0x001F1940)
#define ADDR_ROM_DIR_PATHS   0x00CDF7C0

std::vector<std::string> ModLoader::modDirectoryPaths;
static std::vector<std::string> s_modRomPaths;

static bool DirectoryExists(const std::string& path) {
    nn::fs::DirectoryHandle dh;
    if (R_SUCCEEDED(nn::fs::OpenDirectory(&dh, path.c_str(), nn::fs::OpenDirectoryMode_Directory))) {
        nn::fs::CloseDirectory(dh);
        return true;
    }
    return false;
}

static std::string ToVirtualRomPath(const std::string& physicalPath) {
    std::string virtualPath = physicalPath;
    size_t romfsPos = virtualPath.find("/romfs/");
    if (romfsPos != std::string::npos) {
        virtualPath = "rom:/" + virtualPath.substr(romfsPos + 7);
    }
    return virtualPath;
}

void ModLoader::initMod(const std::string& path) {
    std::string configPath = path + "/config.toml";
    nn::fs::FileHandle h;

    // If no mod-specific config exists, treat the mod as enabled by default
    if (R_FAILED(nn::fs::OpenFile(&h, configPath.c_str(), nn::fs::OpenMode_Read))) {
        modDirectoryPaths.push_back(path);
        return;
    }

    int64_t size = 0;
    nn::fs::GetFileSize(&size, h);
    std::string content(size, '\0');
    nn::fs::ReadFile(h, 0, content.data(), size);
    nn::fs::CloseFile(h);

    toml::parse_result result = toml::parse(content);
    if (!result) return;

    toml::table config = std::move(result).table();
    if (!config["enabled"].value_or(true)) return;

    // Handle "include" array if present
    if (auto includeArr = config["include"].as_array()) {
        for (auto& elem : *includeArr) {
            std::string sub = elem.value_or("");
            if (!sub.empty()) {
                if (sub == ".") modDirectoryPaths.push_back(path);
                else modDirectoryPaths.push_back(path + "/" + sub);
            }
        }
    } else {
        modDirectoryPaths.push_back(path);
    }
}

/**
 * Hook to inject our mod paths into the game's internal RomFS search list.
 */
HOOK_DEFINE_TRAMPOLINE(InitRomDirectoryPathsHook) {
    static void Callback() {
        Orig();
        uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        auto romDirectoryPaths = *reinterpret_cast<libcxx_vector**>(base + ADDR_ROM_DIR_PATHS);

        // Inject mod paths at the beginning of the list for highest priority
        if (romDirectoryPaths && !s_modRomPaths.empty()) {
            romDirectoryPaths->insert_front(s_modRomPaths);
        }
    }
};

/** Push one mod's rom roots into @c s_modRomPaths, HIGHEST priority first.
 *
 * Every root is a directory that CONTAINS a "rom/" subdir -- the engine builds
 * "<root>/rom/<file>", so an earlier root shadows a later one. Layout supported
 * (PC-style: a shared base with a language overlay on top of it):
 *
 *   <mod>/rom                 shared base, ALL languages   (lowest priority)
 *   <mod>/rom_jp/rom          Japanese overlay (preferred for JP)
 *   <mod>/rom_steam/rom       Japanese overlay (PC fallback for JP)
 *   <mod>/rom_steam_en/rom    English overlay
 *
 * plus the plain Switch layout (<mod>/rom alone). The base + overlay are BOTH
 * mounted -- the overlay just wins -- instead of picking one of them, which is
 * what dropped the "for all languages" copy.
 */
static void AddModRomLayers(const std::string& modDir) {
    const bool jp = Config::forceJapanese;

    // 1) language overlay (overrides the shared base)
    if (jp) {
        if (DirectoryExists(modDir + "/rom_jp/rom"))
            s_modRomPaths.push_back(ToVirtualRomPath(modDir + "/rom_jp"));
        else if (DirectoryExists(modDir + "/rom_steam/rom"))
            s_modRomPaths.push_back(ToVirtualRomPath(modDir + "/rom_steam"));
    } else {
        if (DirectoryExists(modDir + "/rom_steam_en/rom"))
            s_modRomPaths.push_back(ToVirtualRomPath(modDir + "/rom_steam_en"));
        else if (DirectoryExists(modDir + "/rom_steam/rom"))
            s_modRomPaths.push_back(ToVirtualRomPath(modDir + "/rom_steam"));
    }

    // 2) shared base for all languages (under the overlay)
    if (DirectoryExists(modDir + "/rom"))
        s_modRomPaths.push_back(ToVirtualRomPath(modDir));
}

void ModLoader::init() {
    if (!Config::enableMods || Config::modsDirectoryPath.empty()) return;

    // 1. Process mods based on the synchronized priority list
    for (const auto& modName : Config::priorityPaths) {
        std::string modDirectory = Config::modsDirectoryPath + "/" + modName;
        if (DirectoryExists(modDirectory)) {
            initMod(modDirectory);
        }
    }

    // 2. Mount each mod's rom roots as a LAYER STACK (overlay over base). Mods
    //    are pushed in priority order, so s_modRomPaths stays sorted
    //    highest-first: mod[0] overlay, mod[0] base, mod[1] overlay, ...
    for (auto& modDir : modDirectoryPaths) {
        AddModRomLayers(modDir);
    }

    // Initialize mod prefixes for the Database (MdataMgr)
    if (!s_modRomPaths.empty()) {
        DatabaseLoader::initMdataMgr(s_modRomPaths);
        InitRomDirectoryPathsHook::InstallAtOffset(ADDR_INIT_ROM_DIR);
    }
}
