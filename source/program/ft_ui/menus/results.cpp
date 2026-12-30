#include "../diva_ftui.hpp"
#include "logger.hpp"
#include "menus.hpp"
#include <string>
#include <algorithm>

extern void result_stop_layers();

namespace result {
using namespace diva_ftui;

i32 fsRank;
i32 ctRank;
i32 fsPoints;
i32 ctPoints;
i32 fsPointsAtStart;   // pack totals captured at song start (PVGAME init)
i32 ctPointsAtStart;
bool packPointsAtStartValid = false;
i32 gainedPoints;
bool playedPackIsFS = false;
i32 oldScore = 0;

i32 getSurvivalIdForIndex(i32 index) {
    auto it = pvSel::survivalIndexIds.find(index);
    if (it == pvSel::survivalIndexIds.end()) {
        return index + 1;
    }
    return it->second;
}

const char* realLoadSurvivalSprite(i32 index) {
    auto it = pvSel::survivalIndexIds.find(index);
    if (it == pvSel::survivalIndexIds.end()) {
        return "SPR_PS4_RESULT_COURSE_SURVIVAL_%02d";
    }

    i32 id = it->second;

    std::string sprBuf = "SPR_SURVIVAL_COURSE";
    if (id < 10) sprBuf += "0";
    sprBuf += std::to_string(id) + "_RESULT";

    stringRange name = stringRange(sprBuf.c_str());
    u32 *pSprId = GetSpriteId(nullptr, &name);
    u32 sprId = pSprId ? *pSprId : (u32)-1;

    if (sprId == (u32)-1) {
        return "SPR_PS4_RESULT_COURSE_SURVIVAL_MODDED";
    }
    return "SPR_SURVIVAL_COURSE%02d_RESULT";
}

bool StageResultInit(u64 task) {
    (void)task;
    return false;
}

bool StageResultLoop(u64 task) {
    (void)task;
    return false;
}

bool StageResultDestroy(u64 task) {
    (void)task;
    return false;
}

bool GameResultLoop(u64 task) {
    if (task != 0 && IsSurvival() && (LifeGauge() == 0 || SurvivalCleared()) && *(i32 *)(task + 0x68) < 8) {
        *(i32 *)(task + 0x68) = 8;
        *(i32 *)(task + 0x88) = 1;
    }
    return false;
}

bool GameResultDestroy(u64 task) {
    (void)task;
    result_stop_layers();
    return false;
}

bool PVGameInit(u64 task) {
    (void)task;
    GetFSCTRankData(&fsRank, &ctRank, &fsPoints, &ctPoints);

    fsPointsAtStart = fsPoints;
    ctPointsAtStart = ctPoints;
    packPointsAtStartValid = true;
    gainedPoints = 0;

    auto pvData = GetPvLoadData();
    if (!pvData) {
        playedPackIsFS = false;
        oldScore = 0;
        return false;
    }

    auto diff = *(i32 *)(pvData + 0x00);
    auto extra = *(i32 *)(pvData + 0x04);
    auto pvId = *(i32 *)(pvData + 0x20);

    auto entry = getPvDbEntry(pvId);
    playedPackIsFS = entry.has_value() && entry.value()->pack == 1;

    void *scoreRec  = FindScore(GetSaveData(), pvId);
    void *scoreDiff = scoreRec ? GetScoreDifficulty(scoreRec, 0, diff, extra) : nullptr;
    oldScore = scoreDiff ? *(i32 *)((u64)scoreDiff + 0x108) : 0;

    return false;
}

// State 0x5A ("done") at +0x64 for StageResultPS4 (after getter swap).
HOOK_DEFINE_TRAMPOLINE(StageResultSwitchFinished) {
    static bool Callback(u64 task) {
        return task != 0 && *(i32 *)(task + 0x64) == 0x5A;
    }
};

// Commit pack VP delta if the engine did not commit it itself.
HOOK_DEFINE_TRAMPOLINE(GetPoints) {
    static i32 Callback(void *out, i32 *ev, i32 a3) {
        const i32 type = ev ? ev[0] : -1;
        const i32 pvId = ev ? *(i32 *)((u8 *)ev + 0x10) : -1;

        i32 *vpField = nullptr;
        i32 before = 0;
        if (type == 0) {
            void *rec = FindScore(GetSaveData(), pvId);
            if (rec != nullptr) {
                vpField = (i32 *)((u8 *)rec + 0x11a0);
                before = *vpField;
            }
        }

        i32 ret = Orig(out, ev, a3);

        if (type != 0 || out == nullptr) return ret;
        void *res = *(void **)out;
        if (res == nullptr) return ret;

        const i32 gain = *(i32 *)res;
        gainedPoints = gain;

        if (vpField != nullptr && gain > 0 && *vpField == before) {
            *vpField = before + gain;
        }
        return ret;
    }
};

HOOK_DEFINE_TRAMPOLINE(GetRankDataHook) {
    static i32* Callback() {
        auto pvLoadData = GetPvLoadData();
        auto pvId       = pvLoadData ? *(i32 *)(pvLoadData + 0x20) : -1;
        auto entry      = getPvDbEntry(pvId);

        i32 ps4DlcType = 0;
        if (entry.has_value()) {
            ps4DlcType = entry.value()->pack;
        }

        bool isFutureSound = (ps4DlcType == 1);
        bool isPs4Dlc      = (ps4DlcType != 0);

        i32 rank;
        i32 points;

        i32 *pointsRequired = (i32 *)(exl::util::GetMainModuleInfo().m_Total.m_Start + 0x00cdf018 + 0x7c);
        pointsRequired += (39 * isFutureSound);

        if (isFutureSound) {
            rank   = fsRank;
            points = fsPoints;
        } else {
            rank   = ctRank;
            points = ctPoints;
        }

        i32 *data = Orig();
        if (!data) return data;

        if (isPs4Dlc && rank >= 1) {
            data[0]  = gainedPoints;
            data[1]  = points;
            data[2]  = rank;
            data[4]  = pointsRequired[rank - 1];
            data[5]  = pointsRequired[rank];
            data[14] = data[0] > 0;
        } else {
            data[0]  = 0;
            data[1]  = 0;
            data[2]  = rank;
            data[4]  = 0;
            data[5]  = 1;
            data[14] = 0;
        }

        return data;
    }
};

// FUN_00158bf0
HOOK_DEFINE_TRAMPOLINE(PlayRankGauge) {
    static void Callback(u64 a1) {
        if (!a1) return;
        auto ppv = *(PvDbEntry ***)(a1 + 0x100);
        if (!ppv || !*ppv) return;
        if ((*ppv)->pack == 0) return;
        Orig(a1);
    }
};

// FUN_00158da0
HOOK_DEFINE_TRAMPOLINE(PlayRankGaugeLoop) {
    static void Callback(u64 a1) {
        if (!a1) return;
        auto ppv = *(PvDbEntry ***)(a1 + 0x100);
        if (!ppv || !*ppv) return;
        if ((*ppv)->pack == 0) return;
        Orig(a1);
    }
};

HOOK_DEFINE_TRAMPOLINE(LoadSurvivalSpriteHook) {
    static void Callback(i32 index) {
        i32 id = getSurvivalIdForIndex(index);
        Orig(id);
    }
};

static constexpr u64 kSwitchResultVptr = 0xccfcc8; // StageResultSwitch
static constexpr u64 kFtResultVptr     = 0xca44f8; // StageResultPS4
static u64 s_resultObj = 0;

void onAddTask (u64 task, const char *name) {
    if (task == 0 || name == nullptr) return;
    if (name[0] != 'S' || strcmp (name, "STAGE_RESULT_SWITCH") != 0) return;
    s_resultObj = task;
}

// GetStageResultSwitch (0x6dd180): return the static StageResultPS4 object when built.
HOOK_DEFINE_TRAMPOLINE(GetStageResultSwitchHook) {
    static u64 Callback() {
        const u64 base = exl::util::GetMainModuleInfo().m_Total.m_Start;
        const u64 obj = *(volatile u64 *)(base + 0xcdf3a0);
        if (obj != 0) return obj;
        return Orig();
    }
};

static constexpr u64 kOperatorNewAddr    = 0x9f87c0;
static constexpr u64 kOperatorDeleteAddr = 0x9f87a0;
static constexpr u32 kFtResultTaskSize   = 0x400;

HOOK_DEFINE_INLINE (ResultTaskAllocHook) {
    static void Callback (exl::hook::InlineCtx *ctx) {
        u64 base    = exl::util::GetMainModuleInfo ().m_Total.m_Start;
        void *small = (void *) ctx->X[0];

        void *big = ((void *(*) (u64)) (base + kOperatorNewAddr)) (kFtResultTaskSize);
        if (big == nullptr) return;

        memset (big, 0, kFtResultTaskSize);
        if (small != nullptr)
            ((void (*) (void *)) (base + kOperatorDeleteAddr)) (small);

        ctx->X[0] = (u64) big;
    }
};

void init() {
    // ResultTaskAllocHook::InstallAtOffset (0x000e2e64);
    StageResultSwitchFinished::InstallAtOffset(0x006dd1b0);
    GetStageResultSwitchHook::InstallAtOffset(0x006dd180);
    GetPoints::InstallAtOffset(0x006cedb0);
    // GetRankDataHook::InstallAtOffset(0x000e0b50);
    PlayRankGauge::InstallAtOffset(0x00158bf0);
    PlayRankGaugeLoop::InstallAtOffset(0x00158da0);
    // LoadSurvivalSpriteHook disabled: 0x00238660 takes 3 args (out, str, vec), not (int).
    // exl::patch::CodePatcher(0x6dd1a0).Write<uint32_t>(0x39418000);

    {
        taskAddition gameResultAddition;
        gameResultAddition.loop    = GameResultLoop;
        gameResultAddition.destroy = GameResultDestroy;
        addTaskAddition("GameResultTask", gameResultAddition);

        taskAddition pvGameAddition;
        pvGameAddition.init = PVGameInit;
        addTaskAddition("PVGAME", pvGameAddition);

        taskAddition resultAddition;
        resultAddition.init    = StageResultInit;
        resultAddition.loop    = StageResultLoop;
        resultAddition.destroy = StageResultDestroy;
        addTaskAddition("STAGE_RESULT_SWITCH", resultAddition);
    }
}

} // namespace result
