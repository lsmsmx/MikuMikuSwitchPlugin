#include "OpdHelperUi.hpp"
#include "../ImGui.hpp"
#include "imgui/imgui.h"
#include "lib.hpp"

#include <nn/fs.hpp>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifndef R_SUCCEEDED
#define R_SUCCEEDED(res) ((res) == 0)
#endif
#ifndef R_FAILED
#define R_FAILED(res) ((res) != 0)
#endif

namespace OpdHelperUi {

bool g_showWindow = false;

static const char* kTitleIds[] = {
    "01001CC00FA1A000", // US / EU (Mega Mix)
    "0100F3100DA46000", // JP (MEGA39's)
    "0100BE300FF62000", // KR (MEGA39's)
};

static std::string s_statusMessage = "";
static bool s_statusIsError = false;
static bool s_restartHintHighlight = false;

static bool DirectoryExists(const char* path) {
    nn::fs::DirectoryHandle dir;
    if (R_SUCCEEDED(nn::fs::OpenDirectory(&dir, path, 1))) {
        nn::fs::CloseDirectory(dir);
        return true;
    }
    return false;
}

static void EnsureDirectory(const char* path) {
    if (!DirectoryExists(path)) {
        nn::fs::CreateDirectory(path);
    }
}

static bool FileExistsAndNonEmpty(const char* path) {
    nn::fs::FileHandle file;
    if (R_FAILED(nn::fs::OpenFile(&file, path, nn::fs::OpenMode_Read))) {
        return false;
    }
    int64_t size = 0;
    bool ok = R_SUCCEEDED(nn::fs::GetFileSize(&size, file)) && size > 0;
    nn::fs::CloseFile(file);
    return ok;
}

static bool HasAnyFilesRecursive(const std::string& dirPath) {
    {
        nn::fs::DirectoryHandle dir;
        int64_t readCount = 0;
        nn::fs::DirectoryEntry entry;
        if (R_SUCCEEDED(nn::fs::OpenDirectory(&dir, dirPath.c_str(), 2))) {
            bool hasFile = R_SUCCEEDED(nn::fs::ReadDirectory(&readCount, &entry, dir, 1)) && readCount > 0;
            nn::fs::CloseDirectory(dir);
            if (hasFile) return true;
        }
    }

    std::vector<std::string> subDirs;
    {
        nn::fs::DirectoryHandle dir;
        int64_t readCount = 0;
        nn::fs::DirectoryEntry entry;
        if (R_SUCCEEDED(nn::fs::OpenDirectory(&dir, dirPath.c_str(), 1))) {
            while (R_SUCCEEDED(nn::fs::ReadDirectory(&readCount, &entry, dir, 1)) && readCount > 0) {
                std::string dname = entry.m_Name;
                if (dname != "." && dname != "..") {
                    subDirs.push_back(dname);
                }
            }
            nn::fs::CloseDirectory(dir);
        }
    }

    for (const auto& dname : subDirs) {
        if (HasAnyFilesRecursive(dirPath + "/" + dname)) {
            return true;
        }
    }
    return false;
}

static std::string ResolveTitleId() {
    // 1. Prefer TID that currently has generated files in ram/osage_play_data
    for (const char* tid : kTitleIds) {
        std::string ramPath = std::string("ExlSD:/atmosphere/contents/") + tid + "/romfs/ram/osage_play_data";
        if (DirectoryExists(ramPath.c_str()) && HasAnyFilesRecursive(ramPath)) {
            return tid;
        }
    }

    // 2. Fallback: TID with ram/osage_play_data folder
    for (const char* tid : kTitleIds) {
        std::string ramPath = std::string("ExlSD:/atmosphere/contents/") + tid + "/romfs/ram/osage_play_data";
        if (DirectoryExists(ramPath.c_str())) {
            return tid;
        }
    }

    // 3. Fallback: TID with mods folder
    for (const char* tid : kTitleIds) {
        std::string modsPath = std::string("ExlSD:/atmosphere/contents/") + tid + "/romfs/mods";
        if (DirectoryExists(modsPath.c_str())) {
            return tid;
        }
    }

    return "";
}

static bool CopySingleFile(const std::string& srcPath, const std::string& dstPath) {
    nn::fs::FileHandle hSrc;
    if (R_FAILED(nn::fs::OpenFile(&hSrc, srcPath.c_str(), nn::fs::OpenMode_Read))) {
        return false;
    }

    int64_t fileSize = 0;
    if (R_FAILED(nn::fs::GetFileSize(&fileSize, hSrc))) {
        nn::fs::CloseFile(hSrc);
        return false;
    }

    nn::fs::DeleteFile(dstPath.c_str());
    if (R_FAILED(nn::fs::CreateFile(dstPath.c_str(), fileSize))) {
        nn::fs::CloseFile(hSrc);
        return false;
    }

    nn::fs::FileHandle hDst;
    if (R_FAILED(nn::fs::OpenFile(&hDst, dstPath.c_str(), nn::fs::OpenMode_Write))) {
        nn::fs::CloseFile(hSrc);
        return false;
    }

    constexpr int64_t kChunkSize = 64 * 1024;
    std::vector<char> chunk(kChunkSize);
    int64_t offset = 0;
    bool ok = true;

    while (offset < fileSize) {
        int64_t toRead = std::min<int64_t>(kChunkSize, fileSize - offset);
        if (R_FAILED(nn::fs::ReadFile(hSrc, offset, chunk.data(), toRead))) {
            ok = false;
            break;
        }
        if (R_FAILED(nn::fs::WriteFile(hDst, offset, chunk.data(), toRead,
                          nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush)))) {
            ok = false;
            break;
        }
        offset += toRead;
    }

    nn::fs::CloseFile(hDst);
    nn::fs::CloseFile(hSrc);

    if (!ok) {
        nn::fs::DeleteFile(dstPath.c_str());
    }
    return ok;
}

static bool WriteConfigToml(const std::string& configPath) {
    static const char kConfigText[] = "enabled = true\ninclude = [\".\"]\n";
    const int64_t len = static_cast<int64_t>(sizeof(kConfigText) - 1);

    nn::fs::DeleteFile(configPath.c_str());
    if (R_FAILED(nn::fs::CreateFile(configPath.c_str(), len))) {
        return false;
    }

    nn::fs::FileHandle hFile;
    if (R_FAILED(nn::fs::OpenFile(&hFile, configPath.c_str(), nn::fs::OpenMode_Write))) {
        return false;
    }

    bool ok = R_SUCCEEDED(nn::fs::WriteFile(
        hFile, 0, kConfigText, len,
        nn::fs::WriteOption::CreateOption(nn::fs::WriteOptionFlag_Flush)));

    nn::fs::CloseFile(hFile);
    return ok;
}

static void MoveDirectoryTree(const std::string& srcDir, const std::string& dstDir,
                              int& movedFiles, int& failedFiles) {
    EnsureDirectory(dstDir.c_str());

    std::vector<std::string> files;
    {
        nn::fs::DirectoryHandle dir;
        int64_t readCount = 0;
        nn::fs::DirectoryEntry entry;
        if (R_SUCCEEDED(nn::fs::OpenDirectory(&dir, srcDir.c_str(), 2))) {
            while (R_SUCCEEDED(nn::fs::ReadDirectory(&readCount, &entry, dir, 1)) && readCount > 0) {
                files.push_back(entry.m_Name);
            }
            nn::fs::CloseDirectory(dir);
        }
    }

    for (const auto& fname : files) {
        std::string srcFile = srcDir + "/" + fname;
        std::string dstFile = dstDir + "/" + fname;
        if (CopySingleFile(srcFile, dstFile)) {
            nn::fs::DeleteFile(srcFile.c_str());
            movedFiles++;
        } else {
            failedFiles++;
        }
    }

    std::vector<std::string> subDirs;
    {
        nn::fs::DirectoryHandle dir;
        int64_t readCount = 0;
        nn::fs::DirectoryEntry entry;
        if (R_SUCCEEDED(nn::fs::OpenDirectory(&dir, srcDir.c_str(), 1))) {
            while (R_SUCCEEDED(nn::fs::ReadDirectory(&readCount, &entry, dir, 1)) && readCount > 0) {
                std::string dname = entry.m_Name;
                if (dname != "." && dname != "..") {
                    subDirs.push_back(dname);
                }
            }
            nn::fs::CloseDirectory(dir);
        }
    }

    for (const auto& dname : subDirs) {
        std::string srcSub = srcDir + "/" + dname;
        std::string dstSub = dstDir + "/" + dname;
        MoveDirectoryTree(srcSub, dstSub, movedFiles, failedFiles);
        if (!HasAnyFilesRecursive(srcSub)) {
            nn::fs::DeleteDirectoryRecursively(srcSub.c_str());
        }
    }
}

static void DoMoveOpdToMod() {
    std::string tid = ResolveTitleId();
    if (tid.empty()) {
        s_statusMessage = "No matching TID folder found on ExlSD.";
        s_statusIsError = true;
        return;
    }

    std::string romfsDir   = "ExlSD:/atmosphere/contents/" + tid + "/romfs";
    std::string srcOpdDir  = romfsDir + "/ram/osage_play_data";
    std::string modsDir    = romfsDir + "/mods";
    std::string modRootDir = modsDir + "/osage_play_data";
    std::string modRomDir  = modRootDir + "/rom";
    std::string dstOpdDir  = modRomDir + "/osage_play_data";
    std::string configPath = modRootDir + "/config.toml";

    if (!DirectoryExists(srcOpdDir.c_str()) || !HasAnyFilesRecursive(srcOpdDir)) {
        s_statusMessage = "ram/osage_play_data is empty or missing!";
        s_statusIsError = true;
        return;
    }

    if (!DirectoryExists(modsDir.c_str())) {
        s_statusMessage = "mods folder not found in romfs!";
        s_statusIsError = true;
        return;
    }

    bool firstTimeMod = !FileExistsAndNonEmpty(configPath.c_str());

    EnsureDirectory(modRootDir.c_str());
    EnsureDirectory(modRomDir.c_str());
    EnsureDirectory(dstOpdDir.c_str());

    if (firstTimeMod) {
        if (!WriteConfigToml(configPath)) {
            s_statusMessage = "Failed to create config.toml!";
            s_statusIsError = true;
            return;
        }
    }

    int movedFiles = 0;
    int failedFiles = 0;
    MoveDirectoryTree(srcOpdDir, dstOpdDir, movedFiles, failedFiles);

    if (failedFiles == 0 && movedFiles > 0) {
        char buf[128];
        if (firstTimeMod) {
            std::snprintf(buf, sizeof(buf), "Moved %d files! First setup: restart game.", movedFiles);
            s_restartHintHighlight = true;
        } else {
            std::snprintf(buf, sizeof(buf), "Moved %d files to mods/osage_play_data.", movedFiles);
        }
        s_statusMessage = buf;
        s_statusIsError = false;
    } else if (failedFiles > 0) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "Moved %d files, %d failed!", movedFiles, failedFiles);
        s_statusMessage = buf;
        s_statusIsError = true;
    } else {
        s_statusMessage = "Nothing was moved.";
        s_statusIsError = true;
    }
}

void Open() {
    g_showWindow = true;
    s_statusMessage.clear();
    s_statusIsError = false;
    s_restartHintHighlight = false;
}

void DrawWindow() {
    if (!g_showWindow) {
        return;
    }

    float s = ImGui::GetIO().DisplaySize.y / 720.0f;

    ImGui::SetNextWindowBgAlpha(0.85f);
    ImGui::SetNextWindowPos(ImVec2(460.0f * s, 300.0f * s), ImGuiCond_Appearing);

    std::string title = "OPD Helper" + std::string(ImGui::g_imguiHasFocus ? "" : " [GAME HAS FOCUS]") + "###OpdHelperWindow";

    if (ImGui::Begin(title.c_str(), &g_showWindow, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImDrawList* drawList = ImGui::GetWindowDrawList();
        drawList->PushClipRectFullScreen();

        const float contentW = 290.0f * s;
        const float wrapX    = ImGui::GetCursorPosX() + contentW;
        const float subIndent = ImGui::CalcTextSize("1. ").x;

        auto DrawStep = [&](const char* num, const char* text) {
            ImGui::TextUnformatted(num);
            ImGui::SameLine(0.0f, 0.0f);
            ImGui::BeginGroup();
            ImGui::PushTextWrapPos(wrapX);
            ImGui::TextWrapped("%s", text);
            ImGui::PopTextWrapPos();
            ImGui::EndGroup();
        };

        ImGui::TextColored(ImVec4(0.45f, 0.85f, 1.00f, 1.0f), "How to use DATA MAKE MODE (OPD):");
        ImGui::Separator();

        DrawStep("1. ", "Top 'Mode:' dropdown (3 options):");
        ImGui::Indent(subIndent);
        ImGui::PushTextWrapPos(wrapX);
        ImGui::TextWrapped("1st = All modules/items");
        ImGui::TextWrapped("2nd = Specify Module");
        ImGui::TextWrapped("3rd = Specify Customize Item");
        ImGui::PopTextWrapPos();
        ImGui::Unindent(subIndent);

        DrawStep("2. ", "Pick a module/item, press the small button on its right (Add). Wide button above = Add All.");

        DrawStep("3. ", "Optional 3 checkboxes:");
        ImGui::Indent(subIndent);
        ImGui::PushTextWrapPos(wrapX);
        ImGui::TextWrapped("[1] Specified motion only");
        ImGui::TextWrapped("[2] Copy to _LOCAL after work");
        ImGui::TextWrapped("[3] Use opdi");
        ImGui::PopTextWrapPos();
        ImGui::Unindent(subIndent);

        DrawStep("4. ", "Press the bottom button (Start) and wait until STATUS: FINISHED");
        DrawStep("5. ", "Press 'Move OPD to Mod' below.");

        ImGui::Spacing();
        ImGui::PushTextWrapPos(wrapX);
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.75f, 0.90f, 1.00f, 1.0f));
        ImGui::TextWrapped("Tip: Hold ZL+ZR to switch focus (game / UI).");
        ImGui::TextWrapped("Tip: L3 Activates Debug cursor.");
        ImGui::TextWrapped("To create another OPD, simply reopen DT_OPD.");
        ImGui::PopStyleColor();

        ImGui::Spacing();
        ImGui::PushStyleColor(
            ImGuiCol_Text,
            s_restartHintHighlight ? ImVec4(1.00f, 0.45f, 0.25f, 1.0f) : ImVec4(1.00f, 0.82f, 0.30f, 1.0f)
        );
        ImGui::TextWrapped("First time creating this mod? Restart the game so the mod loader detects and enables it.");
        ImGui::PopStyleColor();
        ImGui::PopTextWrapPos();

        ImGui::Separator();

        std::string activeTid = ResolveTitleId();
        if (!activeTid.empty()) {
            ImGui::Text("Detected TID: %s", activeTid.c_str());
        } else {
            ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Detected TID: None");
        }

        if (ImGui::Button("Move OPD to Mod", ImVec2(contentW, 28.0f * s))) {
            DoMoveOpdToMod();
        }

        if (!s_statusMessage.empty()) {
            ImVec4 col = s_statusIsError
                ? ImVec4(1.00f, 0.35f, 0.35f, 1.0f)
                : ImVec4(0.25f, 0.95f, 0.60f, 1.0f);
            ImGui::PushTextWrapPos(wrapX);
            ImGui::PushStyleColor(ImGuiCol_Text, col);
            ImGui::TextWrapped("%s", s_statusMessage.c_str());
            ImGui::PopStyleColor();
            ImGui::PopTextWrapPos();
        }

        drawList->PopClipRect();
    }
    ImGui::End();
}

} // namespace OpdHelperUi
