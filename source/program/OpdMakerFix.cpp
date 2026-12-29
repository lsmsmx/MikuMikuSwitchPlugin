#include "OpdMakerFix.hpp"
#include "ModLoader.hpp"
#include "toml.hpp"
#include "lib.hpp"
#include "fs.hpp"
#include <lib/reloc/reloc.hpp>

#include <stdint.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace FsHooks {
    bool RedirectDebugPath(const char* origPath, char* outPath, size_t outSize,
                           bool isWriteMode);
}

namespace OpdMakerFix {
namespace {

constexpr uintptr_t ADDR_OPD_BAKE_THREAD      = 0x0046E990; // FUN_0046e990 (opd1.cpp)
constexpr uintptr_t ADDR_OPD_HARVEST          = 0x00480040; // FUN_00480040(charaId, motionId)
constexpr uintptr_t ADDR_OPD_CLOSE            = 0x004800C0; // FUN_004800C0(charaId)
constexpr uintptr_t ADDR_OPD_FINALIZE         = 0x00480080; // FUN_00480080(charaId) -> FUN_0047f6a0
constexpr uintptr_t ADDR_OPD_ENCODE           = 0x0047F6A0; // FUN_0047f6a0(opd_chara_data*) (opd2.cpp)
constexpr uintptr_t ADDR_FARC_WRITE_ADD_FILE  = 0x001F0A90; // func_0x001f0a90(farc_write*, buf, size, &name)
constexpr uintptr_t ADDR_OPD_ADD_FRAME        = 0x00480060; // FUN_00480060(charaId)
constexpr uintptr_t ADDR_PLAYER_CTRL          = 0x00524BF0; // FUN_00524BF0(player)
constexpr uintptr_t ADDR_SET_FRAME            = 0x00524C50; // FUN_00524C50(float frame, player)

// Bone motion step (native no_loop clamp)
constexpr uintptr_t ADDR_MOT_FRAME_STEP       = 0x004242F0; // FUN_004242f0(mot + 0x4a0)

// Delta-frame getters & PVGameData overrides (forced to 1.0f only on OPD bake threads)
constexpr uintptr_t ADDR_GET_DELTA_FRAME      = 0x002019A0;
constexpr uintptr_t ADDR_GET_FRAME_SCALE      = 0x00201BA0;
constexpr uintptr_t ADDR_OSAGE_MAIN_SKIP_PV   = 0x005EF8E0; // cbz x0, LAB_005ef928 (opd2.cpp)
constexpr uintptr_t ADDR_OSAGE_STEP_SKIP_PV   = 0x005EFAF0; // cbz x0, LAB_005efb34 (opd2.cpp)
constexpr uintptr_t ADDR_CLOTH_MAIN_SKIP_PV   = 0x005F158C; // cbz x0, LAB_005f15d0 (opd2.cpp)
constexpr uintptr_t ADDR_EXPR_CALC_SKIP_PV    = 0x005F1250; // cbz x0, LAB_005f128c (opd2.cpp)

// Mothead lookup (FUN_0051f9f0)
constexpr uintptr_t ADDR_MOTHEAD_GET          = 0x0051F9F0;
constexpr int32_t   MOTHEAD_OSAGE_RESET       = 0x40;

// Verified Switch ports of koren's PC OPDPlayGen helpers (opd2.cpp):
constexpr uintptr_t ADDR_SET_STEP_MOTION_STEP = 0x00501370; // FUN_00501370(float step, robSub)
constexpr uintptr_t ADDR_ADD_MOTION_RESET     = 0x00537580; // FUN_00537580(rob_chr, &mot_id, &frame, iter)
constexpr uintptr_t ADDR_SET_MOTION_RESET     = 0x005011C0; // FUN_005011c0(*(rob_chr+0x30), &mot_id, &frame)
constexpr uintptr_t ADDR_SET_MOTION_SKIN      = 0x005014B0; // FUN_005014b0(*(rob_chr+0x30), chara_id, mot_id, (int)frame)
constexpr uintptr_t ROB_CHARA_SUB             = 0x30;

// Verified Switch ports of koren's PC OPDPlus:
constexpr uintptr_t ADDR_GET_OPD_MOT_IDS      = 0x00471F00; // returns 0x00CB9400
constexpr uintptr_t ADDR_GET_OPD_MOT_SET_IDS  = 0x00471D40; // returns 0x00CB9408
constexpr uintptr_t ADDR_OPD_MOT_IDS_ARRAY    = 0x00CB9400; // terminated by 0xFFFFFFFF
constexpr uintptr_t ADDR_OPD_MOT_SET_IDS_ARR  = 0x00CB9408; // terminated by 0xFFFFFFFF
constexpr uintptr_t ADDR_ADD_OPD_SET_LIST     = 0x00471B50; // inlines read of 0x00CB9408
constexpr uintptr_t ADDR_SET_MOT_COUNT        = 0x00430C40; // uint32(set_id)
constexpr uintptr_t ADDR_SET_MOT_ID           = 0x00431000; // uint32(set_id, index)
constexpr uintptr_t ADDR_VEC_U32_PUSH         = 0x0002F6E0; // void(vec*, const uint32_t*)

// Verified Switch ports of koren's PC no_loop pipeline (common.asm.txt + opd2.cpp + wtv.cpp):
constexpr uintptr_t ADDR_OPD_RESET            = 0x0047C400; // FUN_0047c400() (OsagePlayDataManager__Reset)
constexpr uintptr_t ADDR_OPD_DECODE           = 0x0047E450; // FUN_0047e450(raw, outBuf, outHead)
constexpr uintptr_t ADDR_GET_OPD_DATA         = 0x0047C2B0; // FUN_0047c2b0(obj, mot, &data, &count)
constexpr uintptr_t ADDR_LOAD_OPD_DATA        = 0x005EB100; // rob_chara_item_equip_object__load_opd_data
constexpr uintptr_t ADDR_OSAGE_LOAD_OPD       = 0x004771D0; // ExOsageBlock__LoadOpdData
constexpr uintptr_t ADDR_CLOTH_LOAD_OPD       = 0x0027E570; // ExClothBlock__LoadOpdData
constexpr uintptr_t ADDR_SET_OPD_BLEND_MID    = 0x005018A4; // inside FUN_00501680
constexpr uintptr_t ADDR_OSAGE_CTRL_MID1      = 0x00477550; // ldp s0, s1, [x25, #-0x14] (x25 = entryEnd)
constexpr uintptr_t ADDR_OSAGE_CTRL_MID2      = 0x00477580; // cmp x19, x24 (x25 = entryEnd, wtv.cpp)
constexpr uintptr_t ADDR_CLOTH_CTRL_MID1      = 0x0027E73C; // ldp s0, s1, [x23, #-0x14] (x23 = entryEnd)
constexpr uintptr_t ADDR_CLOTH_CTRL_MID2      = 0x0027E764; // str x11, [sp, #local_150] (x23 = entry, opd2.cpp)

constexpr uintptr_t RECORDER_SLOT_PTR         = 0x00CE1A78;
constexpr uintptr_t RECORDER_STRIDE           = 0x2A0;
constexpr uintptr_t SLOT_MOTION_ID            = 0x00;

constexpr uintptr_t ADDR_MOTION_GET           = 0x00519EF0;
constexpr uintptr_t MOTION_FLAGS_PTR          = 0x00CE1D58;
constexpr uintptr_t MOTION_FLAGS_STRIDE       = 0xCC;
constexpr int32_t   MOTION_NONE               = -1;

constexpr uintptr_t MOTION_FRAMES_F32         = 0x1A00;

constexpr uintptr_t ADDR_PART_GET             = 0x00500AE0;
constexpr uintptr_t MOTION_OSAGE              = 0x30;
constexpr uintptr_t PART_HAS_DATA             = 0x1C0;
constexpr uintptr_t CLOSE_PARTS               = 0x1A0;
constexpr int32_t   kFirstPart                = 0xF;
constexpr int32_t   kPartCount                = 0x10;

constexpr uintptr_t ADDR_PART_DESTROY         = 0x001EEF50;
constexpr uintptr_t PART_ELEMS                = 0x40;
constexpr uintptr_t PART_ELEMS_END            = 0x48;

constexpr uintptr_t PLAYER_CHARA              = 0x00;
constexpr uintptr_t PLAYER_FRAME              = 0x0C;
constexpr uintptr_t PLAYER_MAXFRAME           = 0x10;

constexpr int32_t  kMaxChara                  = 6;
constexpr int32_t  kSettleSteps               = 600;
constexpr size_t   kMaxBakeThreads            = 8;

struct EncodeThreadState {
    std::atomic<uintptr_t> tp{ 0 };
    std::atomic<bool>      noLoop{ false };
};

std::atomic<uintptr_t> s_bakingThreads[kMaxBakeThreads]   = {};
EncodeThreadState      s_encodingThreads[kMaxBakeThreads] = {};

volatile bool          s_pending[kMaxChara] = {};
volatile uint32_t      s_pendingMotionId[kMaxChara] = {
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu
};
volatile uintptr_t     s_lastPlayer[kMaxChara] = {};

struct ScopedSpinLock {
    std::atomic<uint32_t>& m;
    explicit ScopedSpinLock(std::atomic<uint32_t>& lock) : m(lock) {
        while (m.exchange(1, std::memory_order_acquire)) {}
    }
    ~ScopedSpinLock() {
        m.store(0, std::memory_order_release);
    }
};

inline uintptr_t CurrentThreadTag() {
    uintptr_t tp = 0;
    asm volatile("mrs %0, tpidrro_el0" : "=r"(tp));
    return tp;
}

inline bool IsCurrentThreadBaking() {
    const uintptr_t self = CurrentThreadTag();
    if (self == 0)
        return false;
    for (size_t i = 0; i < kMaxBakeThreads; i++) {
        if (s_bakingThreads[i].load(std::memory_order_relaxed) == self)
            return true;
    }
    return false;
}

struct ScopedBakeThread {
    size_t slot = kMaxBakeThreads;
    ScopedBakeThread() {
        const uintptr_t self = CurrentThreadTag();
        for (size_t i = 0; i < kMaxBakeThreads; i++) {
            uintptr_t expected = 0;
            if (s_bakingThreads[i].compare_exchange_strong(
                    expected, self, std::memory_order_acq_rel)) {
                slot = i;
                break;
            }
        }
    }
    ~ScopedBakeThread() {
        if (slot < kMaxBakeThreads)
            s_bakingThreads[slot].store(0, std::memory_order_release);
    }
};

inline bool GetCurrentThreadEncodeNoLoop(bool& outNoLoop) {
    const uintptr_t self = CurrentThreadTag();
    if (self == 0)
        return false;
    for (size_t i = 0; i < kMaxBakeThreads; i++) {
        if (s_encodingThreads[i].tp.load(std::memory_order_acquire) == self) {
            outNoLoop = s_encodingThreads[i].noLoop.load(std::memory_order_relaxed);
            return true;
        }
    }
    return false;
}

struct ScopedEncodeThread {
    size_t slot = kMaxBakeThreads;
    explicit ScopedEncodeThread(bool noLoop) {
        const uintptr_t self = CurrentThreadTag();
        for (size_t i = 0; i < kMaxBakeThreads; i++) {
            uintptr_t expected = 0;
            if (s_encodingThreads[i].tp.compare_exchange_strong(
                    expected, self, std::memory_order_acq_rel)) {
                s_encodingThreads[i].noLoop.store(noLoop, std::memory_order_relaxed);
                slot = i;
                break;
            }
        }
    }
    ~ScopedEncodeThread() {
        if (slot < kMaxBakeThreads) {
            s_encodingThreads[slot].noLoop.store(false, std::memory_order_relaxed);
            s_encodingThreads[slot].tp.store(0, std::memory_order_release);
        }
    }
};

// ---------------------------------------------------------------------------
// Per-thread delta_frame = 1.0f + step_motion_step = 1.0f for FUN_0046e990
// ---------------------------------------------------------------------------
HOOK_DEFINE_TRAMPOLINE(OpdBakeThreadHook) {
    static void Callback(long* param1, uint64_t p2, uint64_t p3, uint64_t p4,
                         uint64_t p5, uint64_t p6, uint64_t p7, uint64_t p8) {
        ScopedBakeThread guard;
        if (param1 != nullptr && *param1 != 0) {
            uint8_t* const base =
                reinterpret_cast<uint8_t*>(exl::util::GetMainModuleInfo().m_Total.m_Start);
            const uint8_t* const robChr = reinterpret_cast<const uint8_t*>(*param1);
            void* const robSub = *reinterpret_cast<void* const*>(robChr + ROB_CHARA_SUB);
            if (robSub != nullptr) {
                using SetStepFn = void (*)(float, void*);
                reinterpret_cast<SetStepFn>(base + ADDR_SET_STEP_MOTION_STEP)(1.0f, robSub);
            }
        }
        Orig(param1, p2, p3, p4, p5, p6, p7, p8);
    }
};

HOOK_DEFINE_TRAMPOLINE(GetDeltaFrameHook) {
    static float Callback() {
        if (IsCurrentThreadBaking())
            return 1.0f;
        return Orig();
    }
};

HOOK_DEFINE_TRAMPOLINE(GetFrameScaleHook) {
    static float Callback() {
        if (IsCurrentThreadBaking())
            return 1.0f;
        return Orig();
    }
};

HOOK_DEFINE_INLINE(SkipPvDeltaHook) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        if (IsCurrentThreadBaking())
            ctx->X[0] = 0;
    }
};

// ---------------------------------------------------------------------------
// MOTHEAD_DATA_OSAGE_RESET (0x40) check + decoded no_loop flag table
// ---------------------------------------------------------------------------
std::atomic<uint32_t> s_noLoopLock{ 0 };
std::vector<std::pair<uint32_t, uint32_t>> s_noLoopEntries;

bool MotionHasOsageReset(uint32_t motionId) {
    if (motionId == 0xFFFFFFFFu)
        return false;
    const uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    using GetMotFn = const uint8_t* (*)(uint32_t);
    const uint8_t* const mot = reinterpret_cast<GetMotFn>(base + ADDR_MOTHEAD_GET)(motionId);
    if (mot == nullptr)
        return false;
    const int32_t* rec = *reinterpret_cast<const int32_t* const*>(mot + 0x20);
    if (rec == nullptr)
        return false;
    for (int i = 0; i < 4096; i++) {
        const int32_t type = rec[0];
        if (type < 0)
            return false;
        if (type == MOTHEAD_OSAGE_RESET && rec[1] == 0)
            return true;
        rec += 4;
    }
    return false;
}

void RecordNoLoop(uint32_t objInfo, uint32_t motionId, bool noLoop) {
    ScopedSpinLock guard(s_noLoopLock);
    const auto key = std::make_pair(objInfo, motionId);
    auto it = std::find(s_noLoopEntries.begin(), s_noLoopEntries.end(), key);
    if (noLoop) {
        if (it == s_noLoopEntries.end())
            s_noLoopEntries.push_back(key);
    } else if (it != s_noLoopEntries.end()) {
        s_noLoopEntries.erase(it);
    }
}

bool HasRecordedNoLoop(uint32_t objInfo, uint32_t motionId) {
    ScopedSpinLock guard(s_noLoopLock);
    const auto key = std::make_pair(objInfo, motionId);
    return std::find(s_noLoopEntries.begin(), s_noLoopEntries.end(), key) !=
           s_noLoopEntries.end();
}

void ClearNoLoopEntries() {
    ScopedSpinLock guard(s_noLoopLock);
    s_noLoopEntries.clear();
}

HOOK_DEFINE_TRAMPOLINE(OpdResetHook) {
    static void Callback() {
        ClearNoLoopEntries();
        Orig();
    }
};

// ---------------------------------------------------------------------------
// Write no_loop bit (0x01) directly into opd_head + 0x12 when saving .opd
// ---------------------------------------------------------------------------
HOOK_DEFINE_TRAMPOLINE(OpdEncodeHook) {
    static void Callback(int32_t* param1) {
        const bool noLoop = (param1 != nullptr) &&
                            (static_cast<uint32_t>(param1[4]) != 0xFFFFFFFFu) &&
                            MotionHasOsageReset(static_cast<uint32_t>(param1[4]));
        ScopedEncodeThread guard(noLoop);
        Orig(param1);
    }
};

HOOK_DEFINE_TRAMPOLINE(FarcWriteAddFileHook) {
    static uint64_t Callback(void* farcWrite, uint8_t* data, uint64_t size,
                             uint64_t p4, uint64_t p5, uint64_t p6,
                             uint64_t p7, uint64_t p8) {
        bool noLoop = false;
        if (GetCurrentThreadEncodeNoLoop(noLoop) && data != nullptr && size >= 0x14) {
            *reinterpret_cast<uint16_t*>(data + 0x12) = noLoop ? 0x01u : 0x00u;
        }
        return Orig(farcWrite, data, size, p4, p5, p6, p7, p8);
    }
};

// ---------------------------------------------------------------------------
// Native no_loop stop inside FUN_004242f0(mot + 0x4a0)
// ---------------------------------------------------------------------------
HOOK_DEFINE_TRAMPOLINE(MotFrameStepHook) {
    static void Callback(float* anim) {
        if (anim == nullptr || IsCurrentThreadBaking()) {
            Orig(anim);
            return;
        }

        uint8_t* const p        = reinterpret_cast<uint8_t*>(anim);
        const uint32_t motId    = *reinterpret_cast<const uint32_t*>(p - 0x10); // mot + 0x490
        int32_t* const pLoop    = reinterpret_cast<int32_t*>(p + 0x1C);         // mot + 0x4BC
        const int32_t  loopMode = *pLoop;

        if (loopMode >= 1 && loopMode <= 3 && MotionHasOsageReset(motId)) {
            const float   endFrame  = *reinterpret_cast<const float*>(p + 0x10);
            const float   loopStart = *reinterpret_cast<const float*>(p + 0x20);
            const float   loopEnd   = *reinterpret_cast<const float*>(p + 0x24);
            const int32_t loopMax   = *reinterpret_cast<const int32_t*>(p + 0x2C);

            const bool isFullInfiniteLoop =
                (loopMax < 1) &&
                (loopStart <= 0.0f) &&
                (endFrame > 0.0f) &&
                (loopEnd < 0.0f || loopEnd >= endFrame);

            if (isFullInfiniteLoop) {
                *pLoop = 0;
                Orig(anim);
                *pLoop = loopMode;
                return;
            }
        }

        Orig(anim);
    }
};

// ---------------------------------------------------------------------------
// OPDPlus (Switch port of koren's dllmain.cpp)
// ---------------------------------------------------------------------------
std::atomic<uint32_t> s_opdPlusLock{ 0 };
bool s_opdPlusLoaded = false;
std::vector<uint32_t> s_opdMotionIds;
std::vector<uint32_t> s_opdMotionSetIds;
std::vector<uint32_t> s_extraMotionSetIds;

bool EndsWithInsensitive(const std::string& str, const char* suffix) {
    const size_t slen = std::strlen(suffix);
    if (str.size() < slen) return false;
    const size_t off = str.size() - slen;
    for (size_t i = 0; i < slen; i++) {
        char a = str[off + i];
        char b = suffix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a + 32);
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b + 32);
        if (a != b) return false;
    }
    return true;
}

void ParseOpdPlusFile(const std::string& path,
                      std::vector<uint32_t>& motIds,
                      std::vector<uint32_t>& motSetIds) {
    nn::fs::FileHandle h{};
    const Result openRc = nn::fs::OpenFile(&h, path.c_str(), nn::fs::OpenMode_Read);
    if (R_FAILED(openRc)) return;

    int64_t size = 0;
    if (R_FAILED(nn::fs::GetFileSize(&size, h)) || size <= 0 || size > (16LL * 1024 * 1024)) {
        nn::fs::CloseFile(h);
        return;
    }

    std::string content(static_cast<size_t>(size), '\0');
    const Result rr = nn::fs::ReadFile(h, 0, content.data(), static_cast<size_t>(size));
    nn::fs::CloseFile(h);
    if (R_FAILED(rr)) return;

    if (content.size() >= 3 &&
        static_cast<unsigned char>(content[0]) == 0xEF &&
        static_cast<unsigned char>(content[1]) == 0xBB &&
        static_cast<unsigned char>(content[2]) == 0xBF) {
        content.erase(0, 3);
    }

    toml::parse_result result = toml::parse(content);
    if (!result) return;

    toml::table cfg = std::move(result).table();
    if (auto arr = cfg["mot_ids"].as_array()) {
        for (auto& el : *arr) {
            if (auto v = el.value<int64_t>()) {
                if (*v >= 0) motIds.push_back(static_cast<uint32_t>(*v));
            }
        }
    }
    if (auto arr = cfg["mot_set_ids"].as_array()) {
        for (auto& el : *arr) {
            if (auto v = el.value<int64_t>()) {
                if (*v >= 0) motSetIds.push_back(static_cast<uint32_t>(*v));
            }
        }
    }
}

void MergeVanillaAndSort(std::vector<uint32_t>& ids, const uint32_t* vanilla) {
    if (vanilla != nullptr) {
        for (size_t i = 0; vanilla[i] != 0xFFFFFFFFu; i++) {
            ids.push_back(vanilla[i]);
        }
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    ids.push_back(0xFFFFFFFFu);
}

void EnsureOpdPlusLoaded() {
    ScopedSpinLock guard(s_opdPlusLock);
    if (s_opdPlusLoaded)
        return;

    const uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
    const uint32_t* const vanillaMotIds =
        reinterpret_cast<const uint32_t*>(base + ADDR_OPD_MOT_IDS_ARRAY);
    const uint32_t* const vanillaSetIds =
        reinterpret_cast<const uint32_t*>(base + ADDR_OPD_MOT_SET_IDS_ARR);

    if (ModLoader::modDirectoryPaths.empty()) {
        s_opdMotionIds.clear();
        MergeVanillaAndSort(s_opdMotionIds, vanillaMotIds);
        s_opdMotionSetIds.clear();
        MergeVanillaAndSort(s_opdMotionSetIds, vanillaSetIds);
        return;
    }

    std::vector<uint32_t> extraMotIds;
    std::vector<uint32_t> extraSetIds;

    const char* const robSubdirs[] = {
        "/rom/rob",
        "/rom_switch/rom/rob",
        "/rom_steam_en/rom/rob",
        "/rom_steam/rom/rob",
        "/rom_jp/rom/rob"
    };

    for (std::string modDir : ModLoader::modDirectoryPaths) {
        while (!modDir.empty() && modDir.back() == '/')
            modDir.pop_back();

        for (const char* sub : robSubdirs) {
            const std::string robDir = modDir + sub;
            nn::fs::DirectoryHandle dh{};
            if (R_FAILED(nn::fs::OpenDirectory(&dh, robDir.c_str(), nn::fs::OpenDirectoryMode_All)))
                continue;

            int64_t count = 0;
            nn::fs::DirectoryEntry entry{};
            while (R_SUCCEEDED(nn::fs::ReadDirectory(&count, &entry, dh, 1)) && count > 0) {
                std::string name = entry.m_Name;
                if (EndsWithInsensitive(name, "OPDPlus.toml")) {
                    const std::string full = robDir + "/" + name;
                    ParseOpdPlusFile(full, extraMotIds, extraSetIds);
                }
                entry = {};
            }
            nn::fs::CloseDirectory(dh);
        }
    }

    s_opdMotionIds = extraMotIds;
    MergeVanillaAndSort(s_opdMotionIds, vanillaMotIds);

    s_opdMotionSetIds = extraSetIds;
    MergeVanillaAndSort(s_opdMotionSetIds, vanillaSetIds);

    s_extraMotionSetIds.clear();
    if (!extraSetIds.empty()) {
        std::sort(extraSetIds.begin(), extraSetIds.end());
        extraSetIds.erase(std::unique(extraSetIds.begin(), extraSetIds.end()), extraSetIds.end());
        for (uint32_t id : extraSetIds) {
            bool inVanilla = false;
            for (size_t i = 0; vanillaSetIds[i] != 0xFFFFFFFFu; i++) {
                if (vanillaSetIds[i] == id) {
                    inVanilla = true;
                    break;
                }
            }
            if (!inVanilla)
                s_extraMotionSetIds.push_back(id);
        }
    }

    s_opdPlusLoaded = true;
}

HOOK_DEFINE_TRAMPOLINE(GetOpdMotionIdsHook) {
    static const uint32_t* Callback() {
        EnsureOpdPlusLoaded();
        if (!s_opdMotionIds.empty())
            return s_opdMotionIds.data();
        return Orig();
    }
};

HOOK_DEFINE_TRAMPOLINE(GetOpdMotionSetIdsHook) {
    static const uint32_t* Callback() {
        EnsureOpdPlusLoaded();
        if (!s_opdMotionSetIds.empty())
            return s_opdMotionSetIds.data();
        return Orig();
    }
};

HOOK_DEFINE_TRAMPOLINE(AddOpdSetListHook) {
    static void Callback(uint64_t* vec) {
        EnsureOpdPlusLoaded();
        Orig(vec);
        if (vec == nullptr || s_extraMotionSetIds.empty())
            return;

        const uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        using GetCountFn = uint32_t (*)(uint32_t);
        using GetMotIdFn = uint32_t (*)(uint32_t, uint32_t);
        using PushBackFn = void (*)(void*, const uint32_t*);

        const auto getCount = reinterpret_cast<GetCountFn>(base + ADDR_SET_MOT_COUNT);
        const auto getMotId = reinterpret_cast<GetMotIdFn>(base + ADDR_SET_MOT_ID);
        const auto pushBack = reinterpret_cast<PushBackFn>(base + ADDR_VEC_U32_PUSH);

        for (uint32_t setId : s_extraMotionSetIds) {
            const uint32_t n = getCount(setId);
            for (uint32_t i = 0; i < n; i++) {
                uint32_t motId = getMotId(setId, i);
                uint32_t* const end = reinterpret_cast<uint32_t*>(vec[1]);
                uint32_t* const cap = reinterpret_cast<uint32_t*>(vec[2]);
                if (end < cap) {
                    *end = motId;
                    vec[1] += sizeof(uint32_t);
                } else {
                    pushBack(vec, &motId);
                }
            }
        }

        uint32_t* const begin = reinterpret_cast<uint32_t*>(vec[0]);
        uint32_t* const end   = reinterpret_cast<uint32_t*>(vec[1]);
        if (begin != nullptr && end > begin) {
            std::sort(begin, end);
            uint32_t* const newEnd = std::unique(begin, end);
            vec[1] = reinterpret_cast<uint64_t>(newEnd);
        }
    }
};

// ---------------------------------------------------------------------------
// no_loop playback pipeline
// ---------------------------------------------------------------------------
HOOK_DEFINE_TRAMPOLINE(OpdDecodeHook) {
    static uint64_t Callback(const uint8_t* raw, void* outBuf, uint8_t* outHead) {
        const uint64_t ret = Orig(raw, outBuf, outHead);
        if ((ret & 1) && raw != nullptr && outHead != nullptr) {
            const uint32_t objInfo  = *reinterpret_cast<const uint32_t*>(outHead + 0x04);
            const uint32_t motionId = *reinterpret_cast<const uint32_t*>(outHead + 0x08);
            const uint16_t flags    = *reinterpret_cast<const uint16_t*>(raw + 0x12);
            const bool noLoop       = (flags & 1u) != 0;
            *reinterpret_cast<uint16_t*>(outHead + 0x12) = flags;
            RecordNoLoop(objInfo, motionId, noLoop);
        }
        return ret;
    }
};

HOOK_DEFINE_TRAMPOLINE(GetOpdFileDataHook) {
    static void Callback(uint32_t objInfo, uint32_t motionId,
                         uint64_t* outData, uint32_t* outCount) {
        Orig(objInfo, motionId, outData, outCount);
        if (outData != nullptr && outCount != nullptr && *outData != 0) {
            if (HasRecordedNoLoop(objInfo, motionId)) {
                *outCount |= 0x80000000u;
            }
        }
    }
};

HOOK_DEFINE_INLINE(SetOpdBlendDataMidHook) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uint8_t* const itemEquip = reinterpret_cast<const uint8_t*>(ctx->X[20]);
        if (itemEquip == nullptr)
            return;

        uint8_t* ptr       = *reinterpret_cast<uint8_t* const*>(itemEquip + 0x940);
        uint8_t* const end = *reinterpret_cast<uint8_t* const*>(itemEquip + 0x948);
        while (ptr != end) {
            *(ptr + 0x0D) = 0u;
            ptr += 0x18;
        }
    }
};

HOOK_DEFINE_TRAMPOLINE(LoadOpdDataHook) {
    static void Callback(uint8_t* equipObj) {
        if (equipObj == nullptr)
            return;

        const uint64_t osageBegin = *reinterpret_cast<const uint64_t*>(equipObj + 0x158);
        const uint64_t osageEnd   = *reinterpret_cast<const uint64_t*>(equipObj + 0x160);
        const uint64_t clothBegin = *reinterpret_cast<const uint64_t*>(equipObj + 0x1A0);
        const uint64_t clothEnd   = *reinterpret_cast<const uint64_t*>(equipObj + 0x1A8);
        if (osageBegin == osageEnd && clothBegin == clothEnd)
            return;

        const uint8_t* const itemEquip =
            *reinterpret_cast<const uint8_t* const*>(equipObj + 0x1F8);
        if (itemEquip == nullptr)
            return;

        uint8_t* blendPtr = *reinterpret_cast<uint8_t* const*>(itemEquip + 0x940);
        uint8_t* blendEnd = *reinterpret_cast<uint8_t* const*>(itemEquip + 0x948);
        if (blendPtr == blendEnd)
            return;

        const uintptr_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        const uint32_t objInfo = *reinterpret_cast<const uint32_t*>(equipObj + 0x10);

        using GetOpdFn    = void (*)(uint32_t, uint32_t, uint64_t*, uint32_t*);
        using LoadOsageFn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t);
        using LoadClothFn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t);

        const auto getOpd    = reinterpret_cast<GetOpdFn>(base + ADDR_GET_OPD_DATA);
        const auto loadOsage = reinterpret_cast<LoadOsageFn>(base + ADDR_OSAGE_LOAD_OPD);
        const auto loadCloth = reinterpret_cast<LoadClothFn>(base + ADDR_CLOTH_LOAD_OPD);

        uint64_t index = 0;
        while (blendPtr != blendEnd) {
            uint64_t opdData  = 0;
            uint32_t opdCount = 0;
            const uint32_t motionId = *reinterpret_cast<const uint32_t*>(blendPtr);

            getOpd(objInfo, motionId, &opdData, &opdCount);
            if (opdData == 0)
                return;

            const bool noLoop = (opdCount & 0x80000000u) != 0;
            const uint32_t rawCount = opdCount & ~0x80000000u;

            *(blendPtr + 0x0D) = noLoop ? 1u : 0u;

            for (const uint64_t* p = reinterpret_cast<const uint64_t*>(osageBegin);
                 p != reinterpret_cast<const uint64_t*>(osageEnd); ++p) {
                opdData = loadOsage(*p + 0x60, index, opdData, static_cast<uint64_t>(rawCount));
            }
            for (const uint64_t* p = reinterpret_cast<const uint64_t*>(clothBegin);
                 p != reinterpret_cast<const uint64_t*>(clothEnd); ++p) {
                opdData = loadCloth(*p + 0x58, index, opdData, static_cast<uint64_t>(rawCount));
            }

            blendPtr += 0x18;
            index++;
        }
    }
};

inline void ClampBlendFrameIfNoLoop(uint8_t* entryEnd, const char* /*tag*/) {
    if (entryEnd == nullptr || *(entryEnd - 0x0B) == 0)
        return;
    float* const pFrame = reinterpret_cast<float*>(entryEnd - 0x14);
    const float maxFrame = *reinterpret_cast<const float*>(entryEnd - 0x10);
    if (*pFrame >= maxFrame && maxFrame >= 1.0f) {
        *pFrame = maxFrame - 1.0f;
    }
}

inline uint64_t ClampedLastIndex(const uint8_t* entryEnd) {
    const float maxFrame = *reinterpret_cast<const float*>(entryEnd - 0x10);
    const int64_t last = static_cast<int64_t>(maxFrame) - 1;
    return last > 0 ? static_cast<uint64_t>(last) : 0ull;
}

// Verified in wtv.cpp: x25 = entryEnd at BOTH 0x00477550 and 0x00477580
HOOK_DEFINE_INLINE(OsageMid1Hook) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        ClampBlendFrameIfNoLoop(reinterpret_cast<uint8_t*>(ctx->X[25]), "OSG");
    }
};

HOOK_DEFINE_INLINE(OsageMid2Hook) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uint8_t* const entryEnd = reinterpret_cast<const uint8_t*>(ctx->X[25]);
        if (entryEnd != nullptr && *(entryEnd - 0x0B) != 0 && ctx->X[20] == 0) {
            ctx->X[20] = ClampedLastIndex(entryEnd);
        }
    }
};

// Verified in opd2.cpp: 0027e740 sub x23, x23, #0x18 executes between MID1 and MID2
HOOK_DEFINE_INLINE(ClothMid1Hook) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        ClampBlendFrameIfNoLoop(reinterpret_cast<uint8_t*>(ctx->X[23]), "CLT");
    }
};

HOOK_DEFINE_INLINE(ClothMid2Hook) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        const uint8_t* const entry = reinterpret_cast<const uint8_t*>(ctx->X[23]);
        if (entry != nullptr && *(entry + 0x0D) != 0 && ctx->X[11] == 0) {
            ctx->X[11] = ClampedLastIndex(entry + 0x18);
        }
    }
};

// ---------------------------------------------------------------------------
// Recorder helpers
// ---------------------------------------------------------------------------
struct RecorderMotion {
    int32_t* slot;
    int32_t  motionId;
    uint8_t* mot;
};

RecorderMotion ResolveRecorderMotion(uint32_t charaId) {
    RecorderMotion out{nullptr, -1, nullptr};
    if (charaId >= static_cast<uint32_t>(kMaxChara))
        return out;

    uint8_t* const base =
        reinterpret_cast<uint8_t*>(exl::util::GetMainModuleInfo().m_Total.m_Start);

    int32_t* const* slotPtr =
        reinterpret_cast<int32_t* const*>(base + RECORDER_SLOT_PTR);
    if (*slotPtr == nullptr)
        return out;

    out.slot = reinterpret_cast<int32_t*>(
        reinterpret_cast<uint8_t*>(*slotPtr) + charaId * RECORDER_STRIDE);
    out.motionId = *reinterpret_cast<int32_t*>(
        reinterpret_cast<uint8_t*>(out.slot) + SLOT_MOTION_ID);

    int32_t* const* flagsPtr =
        reinterpret_cast<int32_t* const*>(base + MOTION_FLAGS_PTR);
    if (*flagsPtr == nullptr)
        return out;
    if (*reinterpret_cast<int32_t*>(reinterpret_cast<uint8_t*>(*flagsPtr) +
                                    static_cast<int64_t>(out.motionId) * MOTION_FLAGS_STRIDE)
        == MOTION_NONE)
        return out;

    using MotionGet = void* (*)(uint64_t, int32_t);
    out.mot = static_cast<uint8_t*>(
        reinterpret_cast<MotionGet>(base + ADDR_MOTION_GET)(0, out.motionId));
    return out;
}

std::atomic<uint32_t> s_maxFramesLock{ 0 };
float s_maxFrames = 0.0f;

void SanitizeRecorderFrames(uint32_t charaId) {
    const RecorderMotion rm = ResolveRecorderMotion(charaId);
    if (rm.mot == nullptr)
        return;

    constexpr float kPlausibleMax = 20000.0f;

    float* const frames = reinterpret_cast<float*>(rm.mot + MOTION_FRAMES_F32);
    const float count = *frames;

    ScopedSpinLock guard(s_maxFramesLock);
    if (count >= 1.0f && count <= kPlausibleMax) {
        if (count > s_maxFrames)
            s_maxFrames = count;
        return;
    }

    *frames = s_maxFrames >= 1.0f ? s_maxFrames : 600.0f;
}

constexpr uintptr_t PART_OSAGE_BLOCKS = 0x158;
constexpr uintptr_t PART_CLOTH_BLOCKS = 0x1A0;
constexpr uintptr_t OSAGE_NODE_BEGIN  = 0x98;
constexpr uintptr_t OSAGE_NODE_END    = 0xA0;
constexpr uintptr_t CLOTH_NODE_BEGIN  = 0x78;
constexpr uintptr_t CLOTH_NODE_END    = 0x80;
constexpr uint64_t  OSAGE_NODE_STRIDE = 0x1D0;
constexpr uint64_t  CLOTH_NODE_STRIDE = 0xF0;
constexpr uint64_t  kMaxBlocks        = 256;

void FixNodeRange(uint8_t* block, uintptr_t beginOff, uintptr_t endOff, uint64_t stride) {
    uint64_t* const begin = reinterpret_cast<uint64_t*>(block + beginOff);
    uint64_t* const end   = reinterpret_cast<uint64_t*>(block + endOff);
    if (*begin != 0 && *end >= *begin && (*end - *begin) % stride == 0)
        return;
    *end = *begin;
}

void FixBlockList(uint8_t* part, uintptr_t listBeginOff, uintptr_t listEndOff,
                  uintptr_t nodeBeginOff, uintptr_t nodeEndOff, uint64_t stride) {
    uint64_t* const listBeginPtr = reinterpret_cast<uint64_t*>(part + listBeginOff);
    uint64_t* const listEndPtr   = reinterpret_cast<uint64_t*>(part + listEndOff);
    const uint64_t beginAddr = *listBeginPtr;
    const uint64_t endAddr   = *listEndPtr;

    if (beginAddr == 0 || endAddr < beginAddr || (endAddr - beginAddr) % 8u != 0) {
        *listEndPtr = beginAddr;
        return;
    }
    const uint64_t count = (endAddr - beginAddr) / 8u;
    if (count == 0 || count > kMaxBlocks)
        return;

    uint64_t* const blocks = reinterpret_cast<uint64_t*>(beginAddr);
    for (uint64_t i = 0; i < count; i++) {
        uint8_t* const block = reinterpret_cast<uint8_t*>(blocks[i]);
        if (block != nullptr)
            FixNodeRange(block, nodeBeginOff, nodeEndOff, stride);
    }
}

void GuardRecorderSizing(uint32_t charaId) {
    const RecorderMotion rm = ResolveRecorderMotion(charaId);
    if (rm.mot == nullptr)
        return;
    void* const osage = *reinterpret_cast<void**>(rm.mot + MOTION_OSAGE);
    if (osage == nullptr)
        return;

    uint8_t* const base =
        reinterpret_cast<uint8_t*>(exl::util::GetMainModuleInfo().m_Total.m_Start);
    using PartGet = void* (*)(void*, int32_t);
    for (int32_t i = 0; i < kPartCount; i++) {
        uint8_t* const part = static_cast<uint8_t*>(
            reinterpret_cast<PartGet>(base + ADDR_PART_GET)(osage, kFirstPart + i));
        if (part == nullptr)
            continue;
        if (*reinterpret_cast<const uint64_t*>(part + PART_HAS_DATA) == 0)
            continue;
        FixBlockList(part, PART_OSAGE_BLOCKS, PART_OSAGE_BLOCKS + 8,
                     OSAGE_NODE_BEGIN, OSAGE_NODE_END, OSAGE_NODE_STRIDE);
        FixBlockList(part, PART_CLOTH_BLOCKS, PART_CLOTH_BLOCKS + 8,
                     CLOTH_NODE_BEGIN, CLOTH_NODE_END, CLOTH_NODE_STRIDE);
    }
}

std::atomic<uint32_t> s_watchLock{ 0 };
uintptr_t s_watch[kMaxChara][kPartCount] = {};
bool s_watchingChara[kMaxChara] = {};

bool IsWatched(const void* p) {
    if (p == nullptr)
        return false;
    const uintptr_t v = reinterpret_cast<uintptr_t>(p);
    ScopedSpinLock guard(s_watchLock);
    for (int32_t c = 0; c < kMaxChara; c++) {
        if (!s_watchingChara[c]) continue;
        for (int32_t i = 0; i < kPartCount; i++) {
            if (s_watch[c][i] == v)
                return true;
        }
    }
    return false;
}

void ArmCloseGuards(uint32_t charaId) {
    if (charaId >= static_cast<uint32_t>(kMaxChara))
        return;
    const RecorderMotion rm = ResolveRecorderMotion(charaId);
    if (rm.slot == nullptr || rm.mot == nullptr)
        return;

    void* const osage = *reinterpret_cast<void**>(rm.mot + MOTION_OSAGE);
    if (osage == nullptr)
        return;

    uint8_t* const base =
        reinterpret_cast<uint8_t*>(exl::util::GetMainModuleInfo().m_Total.m_Start);
    using PartGet = void* (*)(void*, int32_t);

    const uintptr_t* const ptrs = reinterpret_cast<const uintptr_t*>(
        reinterpret_cast<uint8_t*>(rm.slot) + CLOSE_PARTS);
    uintptr_t localWatch[kPartCount] = {};
    for (int32_t i = 0; i < kPartCount; i++) {
        void* const part =
            reinterpret_cast<PartGet>(base + ADDR_PART_GET)(osage, kFirstPart + i);
        const bool has = part != nullptr &&
                         *reinterpret_cast<const uint64_t*>(
                             static_cast<uint8_t*>(part) + PART_HAS_DATA) != 0;
        localWatch[i] = has ? ptrs[i] : 0;
    }

    ScopedSpinLock guard(s_watchLock);
    for (int32_t i = 0; i < kPartCount; i++)
        s_watch[charaId][i] = localWatch[i];
    s_watchingChara[charaId] = true;
}

void ClearCloseGuards(uint32_t charaId) {
    if (charaId >= static_cast<uint32_t>(kMaxChara))
        return;
    ScopedSpinLock guard(s_watchLock);
    s_watchingChara[charaId] = false;
    for (int32_t i = 0; i < kPartCount; i++)
        s_watch[charaId][i] = 0;
}

HOOK_DEFINE_TRAMPOLINE(HarvestHook) {
    static void Callback(uint64_t charaId, uint64_t motionId) {
        const uint32_t c = static_cast<uint32_t>(charaId);
        GuardRecorderSizing(c);
        SanitizeRecorderFrames(c);

        Orig(charaId, motionId);

        if (c < static_cast<uint32_t>(kMaxChara)) {
            s_pendingMotionId[c] = static_cast<uint32_t>(motionId);
            s_pending[c] = true;
        }
    }
};

HOOK_DEFINE_TRAMPOLINE(CloseHook) {
    static void Callback(uint64_t charaId) {
        const uint32_t id = static_cast<uint32_t>(charaId);
        ArmCloseGuards(id);
        if (id < static_cast<uint32_t>(kMaxChara)) {
            s_pending[id] = false;
            s_pendingMotionId[id] = 0xFFFFFFFFu;
        }
        Orig(charaId);
        ClearCloseGuards(id);
    }
};

void GuardElements(uint8_t* q) {
    uint64_t* const begin = reinterpret_cast<uint64_t*>(q + PART_ELEMS);
    uint64_t* const end   = reinterpret_cast<uint64_t*>(q + PART_ELEMS_END);
    const bool bad = *end < *begin || (*end - *begin) % 0x28 != 0;
    if (!bad)
        return;
    *end = *begin;
}

HOOK_DEFINE_TRAMPOLINE(PartDestroyHook) {
    static void Callback(void* p) {
        if (IsWatched(p))
            GuardElements(static_cast<uint8_t*>(p));
        Orig(p);
    }
};

// ---------------------------------------------------------------------------
// Directory handling
// ---------------------------------------------------------------------------
constexpr uintptr_t ADDR_FS_LIST_ITER = 0x00037480;
constexpr uint32_t kDirEntryBytes = 0x310;
std::atomic<uint32_t> s_cursorLock{ 0 };

HOOK_DEFINE_TRAMPOLINE(ListIterHook) {
    static void Callback(uint8_t* dir, uint64_t* slot) {
        if (dir == nullptr || slot == nullptr ||
            *slot != reinterpret_cast<uint64_t>(dir)) {
            Orig(dir, slot);
            return;
        }

        struct Cursor {
            uintptr_t dir;
            uint32_t index;
            bool done;
        };
        static Cursor s_cursor[4] = {};

        uint32_t emitIndex = 0;
        {
            ScopedSpinLock guard(s_cursorLock);
            Cursor* cursor = nullptr;
            for (Cursor& c : s_cursor) {
                if (c.dir == reinterpret_cast<uintptr_t>(dir)) {
                    cursor = &c;
                    break;
                }
            }
            if (cursor == nullptr) {
                for (Cursor& c : s_cursor) {
                    if (c.dir == 0) {
                        cursor = &c;
                        break;
                    }
                }
                if (cursor == nullptr)
                    cursor = &s_cursor[0];
                cursor->dir = reinterpret_cast<uintptr_t>(dir);
                cursor->index = 0;
                cursor->done = false;
            } else if (cursor->done) {
                cursor->index = 0;
                cursor->done = false;
            }

            const uint8_t* const entries = *reinterpret_cast<const uint8_t* const*>(dir + 0x18);
            const int64_t count = *reinterpret_cast<const int64_t*>(dir + 0x30);
            if (entries == nullptr || count <= 0 ||
                static_cast<int64_t>(cursor->index) >= count) {
                *slot = 0;
                cursor->done = true;
                return;
            }

            emitIndex = cursor->index;
            cursor->index++;
        }

        const uint8_t* const entries = *reinterpret_cast<const uint8_t* const*>(dir + 0x18);
        uint8_t* const emit = reinterpret_cast<uint8_t*>(slot) + 8;
        memcpy(emit, entries + static_cast<size_t>(emitIndex) * kDirEntryBytes,
               kDirEntryBytes);
    }
};

// ---------------------------------------------------------------------------
// Settle + OsageReset (matches PC opd2.cpp: reset -> 600 settle -> reset at frame 0)
// ---------------------------------------------------------------------------
HOOK_DEFINE_TRAMPOLINE(CtrlHook) {
    static void Callback(void* player) {
        if (player != nullptr) {
            uint8_t* p = static_cast<uint8_t*>(player);
            void* chara = *reinterpret_cast<void**>(p + PLAYER_CHARA);
            const int32_t id = chara != nullptr
                ? static_cast<int32_t>(*reinterpret_cast<const int8_t*>(chara))
                : -1;

            if (static_cast<uint32_t>(id) < static_cast<uint32_t>(kMaxChara))
                s_lastPlayer[id] = reinterpret_cast<uintptr_t>(player);

            if (static_cast<uint32_t>(id) < static_cast<uint32_t>(kMaxChara) &&
                s_pending[id]) {
                s_pending[id] = false;
                const uint32_t motId = s_pendingMotionId[id];
                s_pendingMotionId[id] = 0xFFFFFFFFu;

                uint8_t* const base =
                    reinterpret_cast<uint8_t*>(exl::util::GetMainModuleInfo().m_Total.m_Start);
                void* const robSub = chara != nullptr
                    ? *reinterpret_cast<void* const*>(
                        static_cast<const uint8_t*>(chara) + ROB_CHARA_SUB)
                    : nullptr;

                if (robSub != nullptr) {
                    using SetStepFn = void (*)(float, void*);
                    reinterpret_cast<SetStepFn>(base + ADDR_SET_STEP_MOTION_STEP)(1.0f, robSub);
                }

                const bool rst = (motId != 0xFFFFFFFFu) && MotionHasOsageReset(motId);

                if (rst) {
                    float* frame    = reinterpret_cast<float*>(p + PLAYER_FRAME);
                    const float max = *reinterpret_cast<float*>(p + PLAYER_MAXFRAME);
                    if (0.0f < max) {
                        const float saved = *frame;
                        *frame = 0.0f;

                        const float zeroFrame = 0.0f;
                        using AddResetFn = void (*)(void*, const uint32_t*, const float*, int32_t);
                        using SetResetFn = void (*)(void*, const uint32_t*, const float*);
                        using SetSkinFn  = void (*)(void*, int32_t, uint32_t, int32_t);

                        if (robSub != nullptr) {
                            reinterpret_cast<SetResetFn>(base + ADDR_SET_MOTION_RESET)(
                                robSub, &motId, &zeroFrame);
                        }

                        for (int32_t i = 0; i < kSettleSteps; i++)
                            Orig(player);

                        reinterpret_cast<AddResetFn>(base + ADDR_ADD_MOTION_RESET)(
                            chara, &motId, &zeroFrame, 0);
                        if (robSub != nullptr) {
                            reinterpret_cast<SetSkinFn>(base + ADDR_SET_MOTION_SKIN)(
                                robSub, id, motId, 0);
                            reinterpret_cast<SetResetFn>(base + ADDR_SET_MOTION_RESET)(
                                robSub, &motId, &zeroFrame);
                        }

                        *frame = saved;
                    }
                }
            }
        }
        Orig(player);
    }
};

constexpr int32_t kMaxFillFrames = 600;

void FillRecordedTail(uint32_t charaId) {
    if (charaId >= static_cast<uint32_t>(kMaxChara))
        return;

    const uintptr_t player = s_lastPlayer[charaId];
    if (player == 0)
        return;
    void* const chara = *reinterpret_cast<void* const*>(player + PLAYER_CHARA);
    if (chara == nullptr ||
        *reinterpret_cast<const int8_t*>(chara) != static_cast<int8_t>(charaId))
        return;

    uint8_t* const base =
        reinterpret_cast<uint8_t*>(exl::util::GetMainModuleInfo().m_Total.m_Start);
    int32_t* const* const slotsPtr =
        reinterpret_cast<int32_t* const*>(base + RECORDER_SLOT_PTR);
    if (*slotsPtr == nullptr)
        return;

    uint8_t* const slot =
        reinterpret_cast<uint8_t*>(*slotsPtr) + static_cast<size_t>(charaId) * RECORDER_STRIDE;
    const bool armed = (*reinterpret_cast<const uint8_t*>(slot + 0x04) & 1u) != 0;
    const uint32_t index = *reinterpret_cast<const uint32_t*>(slot + 0x08);
    const uint32_t capacity = *reinterpret_cast<const uint32_t*>(slot + 0x0C);
    if (!armed || index >= capacity)
        return;
    if (capacity > 20000u || capacity - index > static_cast<uint32_t>(kMaxFillFrames))
        return;

    using SetFrameFn = void (*)(float, void*);
    using CtrlFn     = void (*)(void*);
    using AddFrameFn = void (*)(uint32_t);

    float* const frame = reinterpret_cast<float*>(player + PLAYER_FRAME);
    const float maxFrame = *reinterpret_cast<const float*>(player + PLAYER_MAXFRAME);
    const float saved = *frame;

    const auto setFrame = reinterpret_cast<SetFrameFn>(base + ADDR_SET_FRAME);
    const auto ctrl     = reinterpret_cast<CtrlFn>(base + ADDR_PLAYER_CTRL);
    const auto addFrame = reinterpret_cast<AddFrameFn>(base + ADDR_OPD_ADD_FRAME);
    void* const p = reinterpret_cast<void*>(player);

    for (uint32_t f = index; f < capacity; f++) {
        const float target = static_cast<float>(f);
        if (maxFrame > 0.0f && target >= maxFrame) {
            *frame = maxFrame - 1.0f;
        } else {
            setFrame(target, p);
        }
        ctrl(p);
        addFrame(charaId);
        if (*reinterpret_cast<const uint32_t*>(slot + 0x08) >= capacity)
            break;
    }

    *frame = saved;
}

HOOK_DEFINE_TRAMPOLINE(FinalizeHook) {
    static void Callback(uint32_t charaId) {
        FillRecordedTail(charaId);
        Orig(charaId);
    }
};

} // namespace

void init() {
    // OPDPlus
    GetOpdMotionIdsHook::InstallAtOffset(ADDR_GET_OPD_MOT_IDS);
    GetOpdMotionSetIdsHook::InstallAtOffset(ADDR_GET_OPD_MOT_SET_IDS);
    AddOpdSetListHook::InstallAtOffset(ADDR_ADD_OPD_SET_LIST);

    // Per-thread delta_frame = 1.0f + step_motion_step = 1.0f during the entire FUN_0046e990 bake
    OpdBakeThreadHook::InstallAtOffset(ADDR_OPD_BAKE_THREAD);
    GetDeltaFrameHook::InstallAtOffset(ADDR_GET_DELTA_FRAME);
    GetFrameScaleHook::InstallAtOffset(ADDR_GET_FRAME_SCALE);
    SkipPvDeltaHook::InstallAtOffset(ADDR_OSAGE_MAIN_SKIP_PV);
    SkipPvDeltaHook::InstallAtOffset(ADDR_OSAGE_STEP_SKIP_PV);
    SkipPvDeltaHook::InstallAtOffset(ADDR_CLOTH_MAIN_SKIP_PV);
    SkipPvDeltaHook::InstallAtOffset(ADDR_EXPR_CALC_SKIP_PV);

    // Native no_loop stop inside FUN_004242f0
    MotFrameStepHook::InstallAtOffset(ADDR_MOT_FRAME_STEP);

    // Write no_loop (0x01) directly into opd_head + 0x12 when saving .opd
    OpdEncodeHook::InstallAtOffset(ADDR_OPD_ENCODE);
    FarcWriteAddFileHook::InstallAtOffset(ADDR_FARC_WRITE_ADD_FILE);

    // no_loop playback + cache reset
    OpdResetHook::InstallAtOffset(ADDR_OPD_RESET);
    OpdDecodeHook::InstallAtOffset(ADDR_OPD_DECODE);
    GetOpdFileDataHook::InstallAtOffset(ADDR_GET_OPD_DATA);
    SetOpdBlendDataMidHook::InstallAtOffset(ADDR_SET_OPD_BLEND_MID);
    LoadOpdDataHook::InstallAtOffset(ADDR_LOAD_OPD_DATA);
    OsageMid1Hook::InstallAtOffset(ADDR_OSAGE_CTRL_MID1);
    OsageMid2Hook::InstallAtOffset(ADDR_OSAGE_CTRL_MID2);
    ClothMid1Hook::InstallAtOffset(ADDR_CLOTH_CTRL_MID1);
    ClothMid2Hook::InstallAtOffset(ADDR_CLOTH_CTRL_MID2);

    // OPD maker fixes + OsageReset
    HarvestHook::InstallAtOffset(ADDR_OPD_HARVEST);
    CloseHook::InstallAtOffset(ADDR_OPD_CLOSE);
    FinalizeHook::InstallAtOffset(ADDR_OPD_FINALIZE);
    CtrlHook::InstallAtOffset(ADDR_PLAYER_CTRL);
    PartDestroyHook::InstallAtOffset(ADDR_PART_DESTROY);
    ListIterHook::InstallAtOffset(ADDR_FS_LIST_ITER);

    exl::patch::CodePatcher(0x0047BE20).Write<uint32_t>(0xB9003BFF);
}

} // namespace OpdMakerFix
