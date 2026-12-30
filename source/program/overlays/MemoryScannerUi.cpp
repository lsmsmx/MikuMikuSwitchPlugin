#include "MemoryScannerUi.hpp"
#include "imgui/imgui_nvn.h"
#include <lib.hpp>
#include <hid.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cstddef>

namespace MemoryScannerUi {

    bool g_showWindow = false;

    using GetFreeSizeFn = size_t (*)(const void* allocator);
    using NlaGetIntFn   = int    (*)(const void* allocator);

    static GetFreeSizeFn s_GetTotalFreeSizeFn   = nullptr;
    static GetFreeSizeFn s_GetAllocatableSizeFn = nullptr;
    static NlaGetIntFn   s_NlaGetTotalFreeFn    = nullptr;
    static NlaGetIntFn   s_NlaGetAllocatableFn  = nullptr;

    static constexpr uintptr_t OFF_POOL_LARGE = 0x4d0eb000; // 900 MB
    static constexpr uintptr_t OFF_POOL_SMALL = 0x4d0eb048; // 320 MB

    struct GpuPoolDesc {
        uintptr_t   offset;
        int         totalUnits;
        const char* label;
    };

    static constexpr GpuPoolDesc kGpuPools[] = {
        { 0xb2b8ce48, 0x3c000,  "[G0] 60MB GPU"   },
        { 0xb2b8ceb0, 0x4c8000, "[G1] 1224MB GPU" },
        { 0xb2b8cf18, 0xe0000,  "[G2] 224MB GPU"  },
        { 0xb2b8cfe8, 0x6000,   "[G3] 6MB SHDR"   },
    };
    static constexpr size_t NUM_GPU_POOLS = sizeof(kGpuPools) / sizeof(kGpuPools[0]);

    struct GpuPoolStat {
        float freeMB;
        float maxMB;
        bool  valid;
    };

    static GpuPoolStat s_gpuStats[NUM_GPU_POOLS]{};
    static float s_smallFreeMB = 0.0f;
    static float s_smallMaxMB  = 0.0f;
    static float s_largeFreeMB = 0.0f;
    static float s_largeMaxMB  = 0.0f;
    static float s_totalFreeMB = 0.0f;
    static float s_totalCapMB  = 2734.0f;
    static bool  s_heapValid   = false;
    static bool  s_gpuAnyValid = false;

    static uint32_t s_totalBlocks  = 0;
    static uint32_t s_mappedBlocks = 0;

    static float s_clickFlashTimer = 0.0f;
    static bool  s_lastL3State     = false;

    static inline uintptr_t GetMainBase() {
        return exl::util::GetMainModuleInfo().m_Total.m_Start;
    }

    static uintptr_t ResolveSymbol(const char* sym) {
        for (int i = static_cast<int>(exl::util::ModuleIndex::Start);
             i < static_cast<int>(exl::util::ModuleIndex::End); i++) {
            auto index = static_cast<exl::util::ModuleIndex>(i);
            if (exl::util::HasModule(index)) {
                Elf_Sym* symbol = exl::reloc::GetSymbol(index, sym);
                if (symbol != nullptr) {
                    return exl::util::GetModuleInfo(index).m_Total.m_Start + symbol->st_value;
                }
            }
        }
        return 0;
    }

    struct SvcMemoryInfo {
        uint64_t addr;
        uint64_t size;
        uint32_t type;
        uint32_t attr;
        uint32_t perm;
        uint32_t ipc_ref;
        uint32_t device_ref;
        uint32_t pad;
    };

    __attribute__((noinline))
    static bool QueryMemorySafe(uintptr_t addr, SvcMemoryInfo* outInfo) {
        uint32_t pageInfo = 0;
        register uintptr_t x0 asm("x0") = reinterpret_cast<uintptr_t>(outInfo);
        register uintptr_t x1 asm("x1") = reinterpret_cast<uintptr_t>(&pageInfo);
        register uintptr_t x2 asm("x2") = addr;

        asm volatile(
            "svc 0x06"
            : "+r"(x0), "+r"(x1), "+r"(x2)
            :
            : "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
        );
        return (uint32_t)x0 == 0;
    }

    static void ScanKernelBlocks() {
        s_totalBlocks  = 0;
        s_mappedBlocks = 0;

        uint64_t addr = 0;
        for (uint32_t iter = 0; iter < 200000 && addr < 0x8000000000ULL; iter++) {
            SvcMemoryInfo mem = {};
            if (!QueryMemorySafe(static_cast<uintptr_t>(addr), &mem) || mem.size == 0) {
                break;
            }

            s_totalBlocks++;
            if ((mem.type & 0xFFu) != 0) {
                s_mappedBlocks++;
            }

            uint64_t end = mem.addr + mem.size;
            if (end <= addr) break;
            addr = end;
        }
    }

    void ScanGaps() {
        for (size_t i = 0; i < NUM_GPU_POOLS; i++) s_gpuStats[i] = {};
        s_smallFreeMB = 0.0f;
        s_smallMaxMB  = 0.0f;
        s_largeFreeMB = 0.0f;
        s_largeMaxMB  = 0.0f;
        s_totalFreeMB = 0.0f;
        s_totalCapMB  = 0.0f;
        s_heapValid   = false;
        s_gpuAnyValid = false;

        uintptr_t base = GetMainBase();

        if (!s_GetTotalFreeSizeFn) {
            uintptr_t sym = ResolveSymbol("_ZNK2nn3mem17StandardAllocator16GetTotalFreeSizeEv");
            if (sym) s_GetTotalFreeSizeFn = reinterpret_cast<GetFreeSizeFn>(sym);
        }
        if (!s_GetAllocatableSizeFn) {
            uintptr_t sym = ResolveSymbol("_ZNK2nn3mem17StandardAllocator18GetAllocatableSizeEv");
            if (sym) s_GetAllocatableSizeFn = reinterpret_cast<GetFreeSizeFn>(sym);
        }

        if (s_GetTotalFreeSizeFn) {
            const void* poolSmall = reinterpret_cast<const void*>(base + OFF_POOL_SMALL);
            const void* poolLarge = reinterpret_cast<const void*>(base + OFF_POOL_LARGE);

            size_t freeSmall = s_GetTotalFreeSizeFn(poolSmall);
            size_t freeLarge = s_GetTotalFreeSizeFn(poolLarge);
            size_t maxSmall  = s_GetAllocatableSizeFn ? s_GetAllocatableSizeFn(poolSmall) : 0;
            size_t maxLarge  = s_GetAllocatableSizeFn ? s_GetAllocatableSizeFn(poolLarge) : 0;

            constexpr size_t MAX_SANE = 2048ull * 1024 * 1024;
            if (freeSmall <= MAX_SANE && freeLarge <= MAX_SANE) {
                s_smallFreeMB = static_cast<float>(freeSmall) / (1024.0f * 1024.0f);
                s_largeFreeMB = static_cast<float>(freeLarge) / (1024.0f * 1024.0f);
                s_smallMaxMB  = (maxSmall <= MAX_SANE) ? (static_cast<float>(maxSmall) / (1024.0f * 1024.0f)) : 0.0f;
                s_largeMaxMB  = (maxLarge <= MAX_SANE) ? (static_cast<float>(maxLarge) / (1024.0f * 1024.0f)) : 0.0f;
                s_totalFreeMB += s_smallFreeMB + s_largeFreeMB;
                s_totalCapMB  += 320.0f + 900.0f;
                s_heapValid = true;
            }
        }

        if (!s_NlaGetTotalFreeFn) {
            uintptr_t sym = ResolveSymbol("_ZNK2nn3mem19NumberLineAllocator16GetTotalFreeSizeEv");
            if (sym) s_NlaGetTotalFreeFn = reinterpret_cast<NlaGetIntFn>(sym);
        }
        if (!s_NlaGetAllocatableFn) {
            uintptr_t sym = ResolveSymbol("_ZNK2nn3mem19NumberLineAllocator18GetAllocatableSizeEv");
            if (sym) s_NlaGetAllocatableFn = reinterpret_cast<NlaGetIntFn>(sym);
        }

        if (s_NlaGetTotalFreeFn) {
            for (size_t i = 0; i < NUM_GPU_POOLS; i++) {
                const void* nla = reinterpret_cast<const void*>(base + kGpuPools[i].offset);
                int f = s_NlaGetTotalFreeFn(nla);
                int m = s_NlaGetAllocatableFn ? s_NlaGetAllocatableFn(nla) : 0;
                if (f >= 0 && f <= kGpuPools[i].totalUnits && m >= 0 && m <= f) {
                    s_gpuStats[i].freeMB = static_cast<float>(f) / 4096.0f;
                    s_gpuStats[i].maxMB  = static_cast<float>(m) / 4096.0f;
                    s_gpuStats[i].valid  = true;
                    s_totalFreeMB += s_gpuStats[i].freeMB;
                    s_totalCapMB  += static_cast<float>(kGpuPools[i].totalUnits) / 4096.0f;
                    s_gpuAnyValid = true;
                }
            }
        }

        if (s_totalCapMB == 0.0f) {
            s_totalCapMB = 2734.0f;
        }

        ScanKernelBlocks();
    }

    void Init() {
        for (size_t i = 0; i < NUM_GPU_POOLS; i++) s_gpuStats[i] = {};
        s_smallFreeMB = 0.0f;
        s_smallMaxMB  = 0.0f;
        s_largeFreeMB = 0.0f;
        s_largeMaxMB  = 0.0f;
        s_totalFreeMB = 0.0f;
        s_totalCapMB  = 2734.0f;
        s_heapValid   = false;
        s_gpuAnyValid = false;
        s_totalBlocks = 0;
        s_mappedBlocks = 0;
        s_clickFlashTimer = 0.0f;
    }

    void DrawWindow() {
        if (!g_showWindow) return;

        nn::hid::NpadHandheldState npad = nn::hid::GetMergedNpadState();
        bool l3Down = (npad.buttons & nn::hid::Button::LStick) != 0;
        bool r3Down = (npad.buttons & nn::hid::Button::RStick) != 0;

        if (l3Down && !s_lastL3State && !r3Down) {
            ScanGaps();
            s_clickFlashTimer = 0.20f;
        }
        s_lastL3State = l3Down;

        ImVec2 screenSize = ImGui::GetIO().DisplaySize;
        float s = screenSize.y / 720.0f;

        ImGui::SetNextWindowPos(ImVec2(screenSize.x - (12.0f * s), 12.0f * s), ImGuiCond_Always, ImVec2(1.0f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.85f);

        ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar |
                                 ImGuiWindowFlags_AlwaysAutoResize |
                                 ImGuiWindowFlags_NoResize |
                                 ImGuiWindowFlags_NoMove |
                                 ImGuiWindowFlags_NoSavedSettings;

        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f * s, 8.0f * s));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(5.0f * s, 4.0f * s));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f * s);

        if (ImGui::Begin("###BSSGapsHUDOverlay", nullptr, flags)) {
            ImGui::GetWindowDrawList()->PushClipRectFullScreen();

            const float padX      = 8.0f * s;
            const float btnW      = 72.0f * s;
            const float colGap    = 8.0f * s;
            const float headerW   = ImGui::CalcTextSize("RAM (CPU & GPU Heaps)").x;
            const float maxLabelW = ImGui::CalcTextSize("[G1] 1224MB GPU").x;
            const float colX      = padX + maxLabelW + colGap;

            float maxValW = 0.0f;
            if (!s_heapValid && !s_gpuAnyValid) {
                maxValW = ImGui::CalcTextSize("Press L3 or click to scan.").x;
            } else {
                auto MeasureVal = [&](float f, float m) {
                    char tmp[32];
                    std::snprintf(tmp, sizeof(tmp), "%.1f (max %.1f)", f, m);
                    float w = ImGui::CalcTextSize(tmp).x;
                    if (w > maxValW) maxValW = w;
                };
                if (s_heapValid) {
                    MeasureVal(s_smallFreeMB, s_smallMaxMB);
                    MeasureVal(s_largeFreeMB, s_largeMaxMB);
                }
                for (size_t i = 0; i < NUM_GPU_POOLS; i++) {
                    if (s_gpuStats[i].valid) {
                        MeasureVal(s_gpuStats[i].freeMB, s_gpuStats[i].maxMB);
                    }
                }
            }

            char blocksText[48];
            std::snprintf(blocksText, sizeof(blocksText), "Blocks: %u (Map: %u)", s_totalBlocks, s_mappedBlocks);
            float blocksW = ImGui::CalcTextSize(blocksText).x;

            float rightEdge = std::max({
                (!s_heapValid && !s_gpuAnyValid) ? (padX + maxValW) : (colX + maxValW),
                padX + headerW + colGap + btnW,
                padX + blocksW
            });

            ImGui::AlignTextToFramePadding();
            ImGui::TextColored(ImVec4(0.28f, 0.88f, 0.83f, 1.0f), "RAM (CPU & GPU Heaps)");
            ImGui::SameLine(rightEdge - btnW);

            bool isFlashing = (s_clickFlashTimer > 0.0f);
            if (isFlashing) {
                s_clickFlashTimer -= ImGui::GetIO().DeltaTime;
                ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.12f, 0.45f, 0.43f, 0.95f));
            }

            if (ImGui::Button("Update L3", ImVec2(btnW, 0.0f))) {
                ScanGaps();
                s_clickFlashTimer = 0.20f;
            }

            if (isFlashing) {
                ImGui::PopStyleColor(1);
            }

            ImGui::Text("Free: %.2f MB | Total: %.0f MB", s_totalFreeMB, s_totalCapMB);
            ImGui::Separator();
            ImGui::Spacing();

            if (!s_heapValid && !s_gpuAnyValid) {
                ImGui::TextColored(ImVec4(0.7f, 0.7f, 0.7f, 1.0f), "Press L3 or click to scan.");
            } else {
                if (s_heapValid) {
                    ImGui::Text("[SM] 320MB Heap");
                    ImGui::SameLine(colX);
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%.1f (max %.1f)", s_smallFreeMB, s_smallMaxMB);

                    ImGui::Text("[LG] 900MB Heap");
                    ImGui::SameLine(colX);
                    ImGui::TextColored(ImVec4(0.45f, 0.95f, 0.55f, 1.0f), "%.1f (max %.1f)", s_largeFreeMB, s_largeMaxMB);
                }

                for (size_t i = 0; i < NUM_GPU_POOLS; i++) {
                    if (!s_gpuStats[i].valid) continue;
                    ImGui::Text("%s", kGpuPools[i].label);
                    ImGui::SameLine(colX);
                    ImGui::TextColored(ImVec4(0.98f, 0.78f, 0.35f, 1.0f), "%.1f (max %.1f)",
                                       s_gpuStats[i].freeMB, s_gpuStats[i].maxMB);
                }
            }

            ImGui::Separator();
            ImGui::TextUnformatted(blocksText);

            ImGui::GetWindowDrawList()->PopClipRect();
        }
        ImGui::End();

        ImGui::PopStyleVar(3);
    }

} // namespace MemoryScannerUi
