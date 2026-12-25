#pragma once
#include <string>
#include <vector>
#include <stdint.h>

struct Config {
    static bool enableMods;
    static bool enableDebug;
    static bool enableImGUI;
    // Screenshot file format: "bmp", "png" or "jpg" (top-level key).
    static std::string screenshotFormat;
    // JPEG quality (1..100).  100 = JPEG's maximum (4:4:4, near-lossless).
    // PNG is always zlib-compressed -- lossless either way, so no flag for it.
    static int screenshotJpegQuality;
    static std::string modsDirectoryPath;
    static std::vector<std::string> priorityPaths;

    // Feature Master Toggles
    static bool enableFtUi;
    static bool enableNewClassics;

    // Display style for the parts that are built before the game loads its own
    // setting (the boot/title screen). -1 = follow the game's own value.
    // 0 = FT, 1 = F, 2 = T (the same numbering the theme tables use).
    static int ftTheme;

    // Gameplay
    static std::string challengeTimeMode;
    static bool removeWatermarks;
    static bool disableHandScaling;
    static bool disableLyrics;
    static bool forceJapanese;
    static bool ExPatch;
    static bool restoreCutSongs;
    static bool skipAdv;
    static bool enableTouch;
    static bool enableMotion;
    static int skinId;               // AFT skin id to force (0 = off)
    static bool randomSkin;          // config skin_id == "?" -> pick a random AFT skin on boot
    static bool aftPvGameUi;         // force FT theme for the in-song HUD layers (AFT UI)
    static bool enableKeyboard;
    static int bgmBoost;
    static int btnBoost;
    static int seBoost;
    static bool acapellaMode;

    // Graphics
    static bool disableAdp;
    static bool enableSss;
    static bool cstmMenuFtStyle;
    static bool extraFtGraphics;
    static bool no3D;
    static bool noMV;
    static bool backMV;
    static bool enableTaa;
    static std::string antiAliasing;
    static std::string magFilterMode;
    static std::string ssaaMode;
    static std::string gameRes;

    // Core Graphics Values
    static float exposure;
    static float gamma;
    static int toneMapMethod;
    static float saturateCoef;
    static float exposurePse;
    static int dim;

    // FXAA Settings
    static float fxaaQualitySubpix;
    static float fxaaQualityEdgeThreshold;
    static float fxaaQualityEdgeThresholdMin;

    // Force Disables
    static bool disableReflections;
    static bool disableShadows;
    static bool disableSelfShadow;
    static bool disableDOF;

    // Preset Toggles
    static bool ftShadows;
    static bool ftReflect;
    static bool ftRefract;
    static bool advancedGraphics;

    // Optimisations
    static bool force30fps;
    static float resScaler;
    static float shadowIntensity;
    static float reflectionQuality;

    // Advanced Custom Resolutions
    static uint32_t shadowMap1W;
    static uint32_t shadowMap1H;
    static uint32_t shadowViewportW;
    static uint32_t shadowViewportH;
    static uint32_t shadowTex1W;
    static uint32_t shadowTex1H;
    static uint32_t shadowTex2W;
    static uint32_t shadowTex2H;
    static uint32_t shadowMap3W;
    static uint32_t shadowMap3H;
    static uint32_t shadowMap4W;
    static uint32_t shadowMap4H;
    static uint32_t shadowMap5W;
    static uint32_t shadowMap5H;
    static uint32_t shadowMap6W;
    static uint32_t shadowMap6H;
    static uint32_t reflectW;
    static uint32_t reflectH;
    static uint32_t refractW;
    static uint32_t refractH;

    static bool init();
    static void save();
};
