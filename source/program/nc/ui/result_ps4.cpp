#include <stdint.h>
#include <string.h>
#include "../../ft_ui/diva_ftui.hpp"
#include "lib.hpp"
#include "../util.hpp"
#include "../nc_state.hpp"
#include "common.hpp"
#include "result.hpp"
#include "logger.hpp"

// Filled by ft_ui/menus/results.cpp: the VP award (0x6cedb0) and the song-start
// snapshot of the pack totals.
namespace result {
	extern int32_t gainedPoints;
	extern bool playedPackIsFS;   // set at song start by PVGameInit
}

// Offsets are the SWITCH layout, verified against the decompiled
// StageResultPS4 Init (FUN_00154d70), Ctrl (FUN_001553f0) and Disp (FUN_00159ce0).
struct StageResultPS4
{
	uint8_t gap0[100];              // 0x00  (PC: 104)
	int32_t state;                  // 0x64  Ctrl/Disp switch key
	int32_t cmn_bg;                 // 0x68
	int32_t win_base;               // 0x6c  Disp: layer 0x6c
	int32_t win;                    // 0x70  Disp: layer 0x70
	int32_t win_almost;             // 0x74
	int32_t win_achieve;            // 0x78
	int32_t win_score;              // 0x7c
	int32_t logo_img;               // 0x80
	int32_t jk_img;                 // 0x84
	int32_t tit_clear;              // 0x88
	int32_t tit_value;              // 0x8c
	int32_t eff_clear;              // 0x90
	int32_t eff_record;             // 0x94
	int32_t eff_clear_ahv;          // 0x98
	int32_t win_option_base;        // 0x9c
	int32_t win_option;             // 0xa0
	int32_t dwordA8;                // 0xa4
	int32_t result_c;               // 0xa8
	uint8_t gapB0[8];               // 0xac..0xb3
	int32_t result_kansou_tit;      // 0xb4
	int32_t belt_gam_rslt;          // 0xb8  Disp: layer 0xb8
	int32_t rank_max_f;             // 0xbc
	int32_t rank_max_t;             // 0xc0
	int32_t result_tit;             // 0xc4
	int32_t g_level;                // 0xc8
	uint8_t gapD0[4];               // 0xcc..0xcf
	int32_t result_survival_tit;    // 0xd0
	uint8_t gapD4[28];              // 0xd4..0xef  (was gapD8[48])
	int32_t frame_timer;            // 0xf0  0x1c20 / countdown
	int32_t win_flag;               // 0xf4  0/1 (Ctrl case 0)
	int32_t win_value;              // 0xf8
	uint8_t gapFC[4];               // 0xfc..0xff  (present on NS, absent on PC)
	ScoreDetail* detail;            // 0x100
	uint8_t gap108[16];             // 0x108..0x117 (0x108 = PvLoadData ptr)
	uint8_t str118[24];             // 0x118  libcxx string (Disp: layer 0xb8)
	libcxx_string win_base_name;    // 0x130  libcxx string (Disp: layer 0x6c)
	libcxx_string win_name;         // 0x148  libcxx string (Disp: layer 0x70)
	uint8_t str160[24];             // 0x160  libcxx string
	uint8_t str178[24];             // 0x178  libcxx string (Disp: layer 0xa4)
	uint8_t str190[24];             // 0x190  libcxx string (Disp: layer 0xac)
	uint8_t str1a8[24];             // 0x1a8  libcxx string
	uint8_t gap1C0[71];             // 0x1c0..0x206 (rank/gauge ints 0x1c0..0x205)
	uint8_t score_win_in;           // 0x207  Ctrl case 0xb flag
	uint8_t gap208[56];             // 0x208..0x23f
	uint8_t byte240;                // 0x240  (PC name byte278)
	uint8_t byte241;                // 0x241  (PC name byte279)
};

static_assert(__builtin_offsetof(StageResultPS4, state)         == 0x064, "state");
static_assert(__builtin_offsetof(StageResultPS4, win)           == 0x070, "win");
static_assert(__builtin_offsetof(StageResultPS4, win_almost)    == 0x074, "win_almost");
static_assert(__builtin_offsetof(StageResultPS4, frame_timer)   == 0x0f0, "frame_timer");
static_assert(__builtin_offsetof(StageResultPS4, detail)        == 0x100, "detail");
static_assert(__builtin_offsetof(StageResultPS4, win_base_name) == 0x130, "win_base_name");
static_assert(__builtin_offsetof(StageResultPS4, win_name)      == 0x148, "win_name");
static_assert(__builtin_offsetof(StageResultPS4, score_win_in)  == 0x207, "score_win_in");
static_assert(__builtin_offsetof(StageResultPS4, byte240)       == 0x240, "byte240");
static_assert(__builtin_offsetof(StageResultPS4, byte241)       == 0x241, "byte241");

static std::string GetStyleLayerName()
{
	const char* styles[GameStyle_Max] = { "", "console", "mixed" };
	int32_t st = state.GetGameStyle();
	if (st < 0 || st >= GameStyle_Max) st = 0;
	return std::string("ps4_tit_") + styles[st] + GetLanguageSuffix();
}

static std::string GetLocalizedLayerNameOnlyJP(std::string_view name)
{
	return std::string(name) + (GetGameLocale() == GameLocale_JP ? "_jp" : "_en");
}

static void PatchWinAlmost(StageResultPS4* result, const char* name, int32_t flags = 0x20000)
{
	if (result && result->win_almost > 0 && nc::ShouldUseConsoleStyleWin())
	{
		aet::Stop(&result->win_almost);
		result->win_almost = aet::PlayLayer(
			1279,
			3,
			flags,
			name,
			nullptr,
			nullptr,
			nullptr
		);
	}
}

class StyleBelt : public AetElement
{
private:
	AetElement style_txt;

public:
	StyleBelt()
	{
		SetScene(results::AetSceneID);
		SetLayer("ps4_gam_belt_rslt", 3, 14, AetAction_InOnce);
	}

	void Ctrl() override
	{
		if (Ended())
		{
			SetLayer("ps4_gam_belt_rslt", 3, 14, AetAction_Loop);
			style_txt.SetScene(results::AetSceneID);
			style_txt.SetLayer(GetStyleLayerName(), 3, 14, AetAction_InLoop);
		}
	}
};

static std::unique_ptr<StyleBelt> belt;

// Float-impl runtime layout is {floats @ +0x000, GPRs @ +0x200} (inline_asm.s),
// which is NOT InlineFloatCtx's C++ member order -- so ctx->W[1] is garbage.
// GPR word 1 (x1) is at ctx+0x200+8.
static inline uint64_t* DispGpr (exl::hook::nx64::InlineFloatCtx* ctx) {
	return reinterpret_cast<uint64_t*> (reinterpret_cast<uintptr_t> (ctx) + 0x200);
}
HOOK_DEFINE_INLINE(WriteDispAetSceneIDHook) {
	static void Callback(exl::hook::nx64::InlineFloatCtx* ctx) {
		DispGpr (ctx)[1] = (uint64_t) (nc::ShouldUseConsoleStyleWin() ? 14010071 : 1279);
	}
};

static void SetWindowAet(StageResultPS4* result, const std::string& name, bool loop = false)
{
	if (!result || !nc::ShouldUseConsoleStyleWin())
		return;

	aet::Stop(&result->win);
	// Assign the persistent member FIRST and hand the engine THAT buffer, not name.c_str().
	result->win_name = name;
	result->win = aet::PlayLayer(results::AetSceneID, 3, loop ? 0x10000 : 0x20000, result->win_name.c_str(), nullptr, nullptr, nullptr);
}

// 1. PutScoreWindowIn (0x158080)
HOOK_DEFINE_TRAMPOLINE(PutScoreWindowInHook) {
	static void Callback(StageResultPS4* result) {
		Orig(result);
		SetWindowAet(result, GetLocalizedLayerNameOnlyJP("ps4_win_nc_in"));
		PatchWinAlmost(result, "win_almost_in");
	}
};

// 2. PutWinCount (0x158240)
HOOK_DEFINE_TRAMPOLINE(PutWinCountHook) {
	static void Callback(StageResultPS4* result) {
		Orig(result);
		SetWindowAet(result, GetLocalizedLayerNameOnlyJP("ps4_win_nc_count"));
		PatchWinAlmost(result, "win_almost_count");
	}
};

// 3. PutWinLoop (0x1587d0)
HOOK_DEFINE_TRAMPOLINE(PutWinLoopHook) {
	static void Callback(StageResultPS4* result) {
		Orig(result);
		SetWindowAet(result, GetLocalizedLayerNameOnlyJP("ps4_win_nc_loop"), true);
		PatchWinAlmost(result, "win_almost_loop", 0x10000);
	}
};

// 4. PutWinOut (0x1589e0)
HOOK_DEFINE_TRAMPOLINE(PutWinOutHook) {
	static void Callback(StageResultPS4* result) {
		Orig(result);
		SetWindowAet(result, GetLocalizedLayerNameOnlyJP("ps4_win_nc_out"));
		PatchWinAlmost(result, "win_almost_out");
	}
};

static bool s_playedNext = false;

HOOK_DEFINE_TRAMPOLINE(ResultLoopPhaseHook) {
	static void Callback(uint64_t self) {
		Orig(self);
		/* WriteLog("[RESULT] loop phase: a0=%d 9c=%d\n",
			*(int32_t*)(self + 0xa0), *(int32_t*)(self + 0x9c)) */;
	}
};

static void FillPlayerRankData(int32_t* d, bool isFS, int32_t gainedOverride = -1);

static struct {
	bool valid = false;
	bool isFS;
	int32_t gained, awarded, before, after, rankBefore, rankAfter;
	int32_t lb0, lb1, lb2, d9, d14, topUp, packRaw;
} s_rankLog;
static int32_t s_packRaw = -1;

// Nothing in this callback may touch nn::fs (runs inside StageResultPS4Init).
HOOK_DEFINE_INLINE(RankDataFillHook) {
	static void Callback(exl::hook::InlineCtx* ctx) {
		const uint64_t task = ctx->X[20];
		if (task == 0) return;

		const bool isFS = *(uint8_t*)(task + 0x1c7) != 0;

		// Guard both levels of pointer indirection before reading +0x350.
		const uint64_t entryPtr = *(uint64_t*)(task + 0x100);
		const uint64_t entry    = entryPtr ? *(uint64_t*)entryPtr : 0;
		s_packRaw = entry ? *(int32_t*)(entry + 0x350) : -2;

		uint64_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
		int32_t* d = ((int32_t* (*)())(base + 0xe0b50))();
		if (s_packRaw != 1 && s_packRaw != 2) {
			FillPlayerRankData(d, isFS, 0);
			return;
		}
		FillPlayerRankData(d, isFS);
	}
};

static bool s_logResultAet = false;
static bool s_resSetsResident = false;
static bool s_promptReady = false;

// 5. StageResultPS4Init (0x154d70)
HOOK_DEFINE_TRAMPOLINE(StageResultPS4InitHook) {
	static bool Callback(StageResultPS4* result) {
		s_logResultAet = true;
		// Reset per-result flags so consecutive survival results play win_survival_next_in.
		s_playedNext   = false;
		s_promptReady  = false;

		// Reset the whole 24-byte string at +0x1a8 before Orig so cleanup cannot
		// follow a stale heap pointer with the SSO flag still set.
		if (result != nullptr)
			for (int i = 0; i < 24; i++)
				*(volatile uint8_t*)((uint8_t*)result + 0x1a8 + i) = 0;
		bool ret = Orig(result);
		state.ui.ResetAllLayers();

		libcxx_string aetRes;
		prj::string_view sprRes;
		aet::LoadAetSet(results::AetSetID, &aetRes);
		spr::LoadSprSet(results::SprSetID, &sprRes);

		if (result != nullptr) {
			for (int i = 0; i < 24; i++)
				*(uint8_t*)((uint8_t*)result + 0x1a8 + i) = 0;
		}

		if (s_rankLog.valid) {
			s_rankLog.valid = false;
			/* WriteLog("[RESULT] rank data %s: gained=%d (award=%d) before=%d after=%d rank=%d..%d "
				"lb=%d,%d,%d topUp=%d pack=%d d=%d,%d,%d,%d,%d,%d,%d\n",
				s_rankLog.isFS ? "FS" : "CT", s_rankLog.gained, s_rankLog.awarded,
				s_rankLog.before, s_rankLog.after,
				s_rankLog.rankBefore, s_rankLog.rankAfter,
				s_rankLog.lb0, s_rankLog.lb1, s_rankLog.lb2, s_rankLog.topUp, s_rankLog.packRaw,
				0, 0, 0, 0, 0, 0, s_rankLog.d14) */;
		}

		if (result != nullptr)
			nc::InitResultsData(result->detail);

		return ret;
	}
};

// Rebuilds the 15-int player rank block at Expand_BSS2+0x277a28 (0xe0b50).
static void FillPlayerRankData(int32_t* d, bool isFS, int32_t gainedOverride)
{
	uint64_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
	if (d == nullptr) return;

	int32_t fsRank = 0, ctRank = 0, fsPoints = 0, ctPoints = 0;
	((void (*)(int32_t*, int32_t*, int32_t*, int32_t*))(base + 0xe09c0))
		(&fsRank, &ctRank, &fsPoints, &ctPoints);
	int32_t (*rankFromPoints)(int32_t, int32_t) =
		(int32_t (*)(int32_t, int32_t))(base + 0xe0b60);

	const int32_t idx = isFS ? 0 : 1;
	const int32_t engineTotal = isFS ? fsPoints : ctPoints;

	const int32_t awarded = result::gainedPoints;
	int32_t gained = (gainedOverride >= 0) ? gainedOverride : awarded;
	if (gained < 0 || gained > engineTotal) gained = 0;

	static int32_t s_totalFS = 0;
	static int32_t s_totalCT = 0;
	int32_t& cached = isFS ? s_totalFS : s_totalCT;

	int32_t pointsBefore = engineTotal - gained;
	if (pointsBefore < cached) pointsBefore = cached;
	const int32_t pointsAfter = pointsBefore + gained;
	cached = pointsAfter;
	const int32_t rankBefore = rankFromPoints(idx, pointsBefore);

	int32_t topUp = pointsBefore - (engineTotal - gained);
	if (topUp > 0) {
		uint64_t pvData = diva_ftui::GetPvLoadData();
		void* rec = pvData
			? diva_ftui::FindScore(diva_ftui::GetSaveData(), *(int32_t*)(pvData + 0x20))
			: nullptr;
		if (rec != nullptr) {
			*(int32_t*)((uint8_t*)rec + 0x11a0) += topUp;
		} else {
			topUp = -1;
		}
	}

	auto lowerBound = [&](int32_t r) -> int32_t {
		if (r <= 1) return 0;
		int32_t lo = 0, hi = 1 << 30;
		if (rankFromPoints(idx, hi) < r) return hi;
		while (lo < hi) {
			int32_t mid = lo + (hi - lo) / 2;
			if (rankFromPoints(idx, mid) >= r) hi = mid;
			else lo = mid + 1;
		}
		return lo;
	};

	d[0] = gained;                    // gained VP -> "has gain"
	d[1] = pointsBefore;              // gauge starts here
	d[2] = rankBefore;                // rank before the gain
	d[3] = 0;
	d[4] = lowerBound(rankBefore);
	d[5] = lowerBound(rankBefore + 1);
	for (int i = 1; i <= 8; i++) {
		d[5 + i] = lowerBound(rankBefore + 1 + i); // writes d[6..13]
	}
	d[14] = gained > 0 ? 1 : 0;

	s_rankLog.isFS = isFS;
	s_rankLog.gained = gained;
	s_rankLog.awarded = awarded;
	s_rankLog.before = pointsBefore;
	s_rankLog.after = pointsAfter;
	s_rankLog.rankBefore = rankBefore;
	s_rankLog.rankAfter = isFS ? fsRank : ctRank;
	s_rankLog.lb0 = d[4];
	s_rankLog.lb1 = d[5];
	s_rankLog.lb2 = d[6];
	s_rankLog.d9 = d[9];
	s_rankLog.d14 = d[14];
	s_rankLog.topUp = topUp;
	s_rankLog.packRaw = s_packRaw;
	s_rankLog.valid = true;
}

// 6. StageResultPS4Ctrl (0x1553f0)
HOOK_DEFINE_TRAMPOLINE(StageResultPS4CtrlHook) {
	static bool Callback(StageResultPS4* result) {
		if (!result) return Orig(result);

		uint64_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
		int32_t machine = result->state; // verified at +0x64

		static int32_t s_LastState = -1;
		if (machine != s_LastState)
		{
			s_LastState = machine;
			if (machine >= 80) s_promptReady = true;
		}

		if (machine >= 80 && !s_playedNext)
		{
			s_playedNext = true;

			int32_t surv = ((int32_t(*)())(base + 0x15f230))();
			if (surv)
			{
				int32_t id = aet::PlayLayer(1279, 3, 0x20000, "win_survival_next_in",
					nullptr, nullptr, nullptr);
				*(int32_t*)((uint64_t)result + 0xd8) = id;
			}
		}

		if (result->state == 0)
		{
			if (aet::CheckAetSetLoading(results::AetSetID) || spr::CheckSprSetLoading(results::SprSetID))
				return false;
		}

		bool ret = Orig(result);

		if (result->state == 10)
		{
			if (!belt && state.GetGameStyle() != GameStyle_Arcade)
				belt = std::make_unique<StyleBelt>();
		}

		if (belt)
			belt->Ctrl();

		return ret;
	}
};

static void LogGameResultUi()
{
	uint64_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
	uint8_t* ui = *(uint8_t**)(base + 0xcdf838);
	int32_t mode = *(int32_t*)(base + 0xcdf018 + 0x10);
	uint32_t tag = ui ? (ui[0x7f] | (ui[0x81] << 8) | (ui[0x82] << 16) | (ui[0x83] << 24)) : 0xFFFFFFu;
	(void)tag; (void)mode;
	/* WriteLog("[GRES] ui(7f,81,82,83)=0x%x mode=%d\n", tag, mode) */;
	/* WriteLog("[GRES] g190=%p g198=%p g1a0=%p g1a8=%p dst=%d\n",
		(void*)*(uint64_t*)(base + 0xcdf190), (void*)*(uint64_t*)(base + 0xcdf198),
		(void*)*(uint64_t*)(base + 0xcdf1a0), (void*)*(uint64_t*)(base + 0xcdf1a8),
		(void*)(base + 0xce30b8)) */;
}

HOOK_DEFINE_TRAMPOLINE(GameResultDispatchHook) {
	static void Callback(uint64_t task) {
		static bool once = false;
		if (!once) { once = true; LogGameResultUi(); }
		Orig(task);
	}
};

// Result-prompt layers live in scene 1274 (AET_PS4_GAME_MAIN) at priority 0x16.
// Stop them all on every exit path so nothing dangles when the set unloads.
static uint64_t s_gresTask = 0;
static uint64_t s_baseTask = 0;
static int32_t  s_baseId   = 0;
static int      s_hold     = 0;
static int      s_outHold  = 0;
static bool     s_released = false;
static char     s_baseName[24] = { 0 };
static bool     s_baseOut  = false;

void result_stop_layers() {
	if (s_baseId != 0) aet::Stop(&s_baseId);
	if (s_gresTask >= 0x10000ull && s_gresTask < 0x8000000000ull) {
		*(uint32_t*)(s_gresTask + 0x68) = 0;
		aet::Stop(reinterpret_cast<int32_t*>(s_gresTask + 0x70));
		aet::Stop(reinterpret_cast<int32_t*>(s_gresTask + 0x74));
	}
	s_gresTask    = 0;
	s_baseTask    = 0;
	s_hold        = 0;
	s_outHold     = 0;
	s_released    = false;
	s_baseOut     = false;
	s_baseName[0] = 0;
}

HOOK_DEFINE_TRAMPOLINE(UnloadAetSetStopHook) {
	static void Callback(int32_t id) {
		if (id == 1241) result_stop_layers();
		Orig(id);
	}
};

HOOK_DEFINE_TRAMPOLINE(GameResultCtrlHook) {
	static void Callback(uint64_t task) {
		if (!task) return;

		uint64_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;
		int32_t st = *(int32_t*)(task + 0x64);

		s_gresTask = task;
		if (st == 5)
		{
			if (s_baseTask != task)
			{
				// Never overwrite a live base layer handle without stopping it first.
				if (s_baseId != 0) aet::Stop(&s_baseId);

				s_baseTask = task;
				s_hold = 0;
				s_outHold = 0;
				s_released = false;
				s_baseOut = false;

				int32_t* style = ((int32_t*(*)())(base + 0xc95b0))();
				int32_t th = style ? *style : 3;
				char name[24] = "result_add_base";
				strcat(name, (th == 1) ? "_f" : (th == 2) ? "_t" : "_ft");

				strcpy(s_baseName, name); // persistent copy (also used for out replay at state 9)
				s_baseId = aet::PlayLayer(1274, 0x16, s_baseName, AetAction_InOnce);
				/* WriteLog("[GRES] base %s -> %d (style raw=%d)\n", name, s_baseId, th) */;
			}
			if (!s_released)
			{
				s_hold++;
				const bool ended = (s_baseId == 0) ||
					((bool(*)(int32_t))(base + 0x220050))(s_baseId);
				if (!ended && s_hold < 60) return;

				s_released = true;
				/* WriteLog("[GRES] base %s after %d frames -> buttons\n",
					ended ? "ended" : "timeout", s_hold) */;
			}
		}

		if (st == 9 && s_baseId != 0 && !s_baseOut && s_baseName[0] != 0)
		{
			s_baseOut = true;
			s_outHold = 0;

			aet::Stop(&s_baseId);
			s_baseId = aet::PlayLayer(1274, 0x16, s_baseName, AetAction_OutOnce);
			*(uint32_t*)(task + 0x68) = static_cast<uint32_t>(s_baseId);

			/* WriteLog("[GRES] base out -> %d\n", s_baseId) */;
		}

		if (st == 9 && s_baseOut && *(uint32_t*)(task + 0x68) != 0)
		{
			s_outHold++;
			const bool ended = (s_baseId == 0) ||
				((bool(*)(int32_t))(base + 0x220050))(s_baseId);
			if (ended || s_outHold >= 90)
			{
				*(uint32_t*)(task + 0x68) = 0;
			}
		}

		Orig(task);
	}
};

// Holds the result screen once settled (state 90) until GameResultTask writes a destination.
HOOK_DEFINE_TRAMPOLINE(GameResultFinishedHook) {
	static bool Callback(uint64_t self) {
		(void)self;
		uint64_t base = exl::util::GetMainModuleInfo().m_Total.m_Start;

		uint8_t* doneFlag = *(uint8_t**)(base + 0xcdf190);
		if (doneFlag != nullptr && *doneFlag != 0) return true;

		uint64_t task = ((uint64_t(*)())(base + 0x6dd180))();
		if (task == 0) return true;
		if (*(int32_t*)(task + 0x64) != 0x5A) return true;

		uint64_t dstPtr = *(uint64_t*)(base + 0xcdf1a0);
		int32_t dst = dstPtr ? *(int32_t*)dstPtr : 1;
		if (dst != 1) result_stop_layers();
		return dst != 1;
	}
};

// 7. StageResultPS4Dest (0x1599e0)
HOOK_DEFINE_TRAMPOLINE(StageResultPS4DestHook) {
	static bool Callback(uint64_t a1) {
		s_logResultAet = false;
		s_playedNext   = false;
		s_promptReady  = false;
		belt.reset();
		result_stop_layers();
		// Run the engine's own teardown FIRST, then unload the sets.
		bool ret = Orig(a1);
		aet::UnloadAetSet(results::AetSetID);
		spr::UnloadSprSet(results::SprSetID);
		return ret;
	}
};

// 8. StageResultPS4Disp (0x159ce0)
HOOK_DEFINE_TRAMPOLINE(StageResultPS4DispHook) {
	static void Callback(StageResultPS4* result) {
		Orig(result);

		if (!result || !result->win)
			return;

		if (nc::ShouldUseConsoleStyleWin())
			nc::DrawResultsWindowText(result->win, 6);
	}
};

void InstallResultPS4Hooks()
{
	// Drop state 5 waits for the unshipped NSW playlist set (SPR 0x1003 / AET 0x502).
	exl::patch::CodePatcher(0x000e3e9c).Write<uint32_t>(0xD503201F); // spr 0x1003 wait
	exl::patch::CodePatcher(0x000e3ea8).Write<uint32_t>(0xD503201F); // aet 0x502 wait
	exl::patch::CodePatcher(0x000e3eb4).Write<uint32_t>(0xD503201F); // upload-busy wait

	PutScoreWindowInHook::InstallAtOffset(0x158080);
	PutWinCountHook::InstallAtOffset(0x158240);
	PutWinLoopHook::InstallAtOffset(0x1587d0);
	PutWinOutHook::InstallAtOffset(0x1589e0);
	GameResultFinishedHook::InstallAtOffset(0x006dd1a0);
	GameResultDispatchHook::InstallAtOffset(0x000e3300);
	GameResultCtrlHook::InstallAtOffset(0x000e3e50);
	UnloadAetSetStopHook::InstallAtOffset(0x0021f5f0);
	ResultLoopPhaseHook::InstallAtOffset(0x00156ee0);
	StageResultPS4InitHook::InstallAtOffset(0x154d70);
	RankDataFillHook::InstallAtOffset(0x154f44);
	// NOTE: nothing may hook 0xe0b50.
	StageResultPS4CtrlHook::InstallAtOffset(0x1553f0);
	StageResultPS4DestHook::InstallAtOffset(0x1599e0);
	StageResultPS4DispHook::InstallAtOffset(0x159ce0);
	WriteDispAetSceneIDHook::InstallAtOffset(0x15a0b0); // after mov w1,#0x4ff (window, win block +0x70)
}
