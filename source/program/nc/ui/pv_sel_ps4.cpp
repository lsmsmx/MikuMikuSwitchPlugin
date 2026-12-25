#include <stdint.h>
#include <cstddef>
#include "lib.hpp"
#include "../diva_nc.hpp"
#include "../save_data.hpp"
#include "pv_sel.hpp"
#include "logger.hpp"
#include "../../Config.hpp"

#include "../../overlays/Hints.hpp"
#include "../../overlays/SongQuickJump.hpp"

struct CommonMenu
{
	int32_t selected_index;
	uint8_t gap4[8];
	int32_t max_count;
};

struct PvDataPS4
{
	pvsel::PvData2* data2;
	uint8_t gap8[64];
};

struct PVselPS4
{
	INSERT_PADDING(0x64);
	int32_t prev_state;   // 0x64  (PVselPS4Ctrl copies state here)
	int32_t state;        // 0x68  (VERIFIED: ldr w8,[x19,#0x68]; cmp w8,#8; values 0..8)
	int32_t unk_0x6C;     // 0x6C  (byte flag set to 1 by Ctrl -- was misread as `state`)
	INSERT_PADDING(0x4FC8);
	CommonMenu cmn_menu;

	INSERT_PADDING(0x2E8B8);
	pvsel::SelPvList sel_pv_list;

	// Per-category vectors: the game's base is +0x33A10 with stride 0x18 through
	// +0x33D10, i.e. 32 entries indexed by mode*8 + sub*2 + edition (byte form
	// mode*0xC0 + sub*0x30 + ed*0x18). The old 0x33AA0 / 26 layout pointed every
	// lookup 6 vectors too far (wrong song counts) and ran past the end for
	// sort_mode 3 (the score-sort crash).
	static_assert(0x33A10 == 0x33900 + sizeof(pvsel::SelPvList), "SelPvList size changed");
	libcxx_vector_base<PvDataPS4> sorted_pv_lists[32];
	libcxx_vector_base<PvDataPS4>* cur_pv_list;

	INSERT_PADDING(0x18);
	PvDataPS4 random_pv;
	int32_t song_counts[21];

	int32_t all_sort_index;
	int32_t* cur_sort_index;

	INSERT_PADDING(0x4);
	int32_t pv_id;
	int32_t sort_mode;
	int32_t sort_indices[4];
	int32_t sort_change_dir;
	int32_t difficulty;
	int32_t edition;
};

static_assert(offsetof(PVselPS4, sort_mode) == 0x33DE0, "Offset error: sort_mode");
static_assert(offsetof(PVselPS4, difficulty) == 0x33DF8, "Offset error: difficulty");
static_assert(offsetof(PVselPS4, sorted_pv_lists) == 0x33A10, "Offset error: sorted_pv_lists");
static_assert(offsetof(PVselPS4, cur_pv_list) == 0x33D10, "Offset error: cur_pv_list");
static_assert(offsetof(PVselPS4, song_counts) == 0x33D78, "Offset error: song_counts");
static_assert(offsetof(PVselPS4, cur_sort_index) == 0x33DD0, "Offset error: cur_sort_index");
static_assert(offsetof(PVselPS4, pv_id) == 0x33DDC, "Offset error: pv_id");

static bool style_dirty = false;

static inline void PVListSetSelectedIndexPS4(PVselPS4* sel, int32_t index)
{
	uintptr_t base = reinterpret_cast<uintptr_t>(sel);
	*reinterpret_cast<int32_t*>(base + 0x339D0) = index;
	*reinterpret_cast<uint8_t*>(base + 0x33A08) = 0;
	*reinterpret_cast<uint8_t*>(base + 0x33A09) = 1;
}

static void SetGlobalStateSelectedData(const PVselPS4* sel)
{
	static int32_t pv_id = -1;

	int32_t cur_pv = sel->pv_id;
	if (cur_pv == -2 && sel->random_pv.data2 != nullptr && sel->random_pv.data2->pv_db_entry != nullptr)
		cur_pv = *sel->random_pv.data2->pv_db_entry;

	if (cur_pv != pv_id || style_dirty)
	{
		if (cur_pv != -2)
		{
			state.nc_song_entry.reset();
			state.nc_chart_entry.reset();
		}

		if (int32_t style = pvsel::GetSelectedStyleOrDefault(); style != GameStyle_Arcade)
		{
			if (const auto* entry = db::FindSongEntry(cur_pv); entry != nullptr)
			{
				state.nc_song_entry = *entry;
				if (const auto* chart = entry->FindChart(sel->difficulty, sel->edition, style); chart != nullptr)
					state.nc_chart_entry = *chart;
			}
		}

		pv_id = cur_pv;
		style_dirty = false;
	}
}

static int32_t GetSelectedIndex(PVselPS4* sel)
{
	if (sel->pv_id == -2)
		return sel->sel_pv_list.GetSongCount() - 1;
	return pvsel::GetSelectedPVIndex(sel);
}

static inline FUNCTION_PTR(bool, __fastcall, IsPlaylistMode, 0x148250);
static inline FUNCTION_PTR(bool, __fastcall, IsSurvivalMode, 0x15f230);
// Same engine fade check the Switch PVsel uses (0x41a0b0).
static inline FUNCTION_PTR(bool, __fastcall, IsFadeEnd, 0x41a0b0);
static inline FUNCTION_PTR(void, __fastcall, PVselPS4ChangeSortFilter, 0x116cb0, PVselPS4* sel, int32_t dir);
static inline FUNCTION_PTR(void, __fastcall, InitCommonMenuPVList, 0x11c0f0, CommonMenu* cmn, pvsel::SelPvList* pv_list);
static inline FUNCTION_PTR(void*, __fastcall, FindOrCreateScore, 0xc61e0, void* saveData, int32_t pvId);

// NOTE: Original CheckSongPertainsGlobal function on Switch (6 params)
static inline FUNCTION_PTR(bool, __fastcall, CheckSongPertainsGlobal, 0x5d4740,
	const pvsel::PvData2* data2, int32_t param_2, uint32_t param_3, int32_t sort_mode, uint32_t difficulty, int32_t edition);

// NOTE: Wrapper for PS4 mode struct
static bool CheckSongPertainsWrapperPS4(PVselPS4* sel, const PvDataPS4* pv, int32_t param_3, int32_t param_4)
{
	if (!pv || !pv->data2) return false;

	int32_t mode = sel->sort_mode;
	if (mode != 0)
	{
		if (mode == 1) {
			if (param_3 == -1) param_3 = sel->sort_indices[1];
			if (param_4 == -1) param_4 = sel->sort_indices[1];
		}
		else if (mode == 2) {
			if (param_3 == -1) param_3 = sel->sort_indices[2];
			if (param_4 == -1) param_4 = sel->sort_indices[2];
		}
		else if (mode == 3) {
			if (param_3 == -1) param_3 = sel->sort_indices[3];
			if (param_4 == -1) param_4 = sel->sort_indices[3];
		}
	}

	if (param_3 == -1) param_3 = sel->sort_indices[0];
	if (param_4 == -1) param_4 = sel->sort_indices[0];

	return CheckSongPertainsGlobal(pv->data2, param_3, (uint32_t)param_4, mode, (uint32_t)sel->difficulty, sel->edition);
}

HOOK_DEFINE_TRAMPOLINE(PVselPS4CreateSortedPVListHook) {
	// The call site (0x10c8e0 `mov x0,x25` -> 0x10c8e4 `bl 0x10dee0`) sets ONLY x0, and
	// the function has no defined return value: Ghidra's 8-arg / undefined-return guess
	// was wrong. Inventing a bool return made the hook bail before sorting.
	static void Callback(PVselPS4* sel) {
		Orig(sel);
		// NC off: leave the game's own list untouched (only search/render stay).
		if (!Config::enableNewClassics)
			return;
		if (IsSurvivalMode() || IsPlaylistMode())
			return;

		auto song_counts = pvsel::GetSongCountPerStyle(sel);
		{ static int s = 0;
		  if (s++ < 6) {
		      /* WriteLog("[PVSEL] sorted\n") */;
		      /* WriteLog("[PVSEL] c0=%d\n", song_counts[0]) */;
		      /* WriteLog("[PVSEL] c1=%d\n", song_counts[1]) */;
		      /* WriteLog("[PVSEL] c2=%d\n", song_counts[2]) */;
		  } }

		if (pvsel::gs_win && pvsel::gs_win->SetAvailableOptions(song_counts))
			style_dirty = true;

		int32_t start_style = pvsel::GetSelectedStyleOrDefault();
		if (start_style < 0) start_style = 0;

		int32_t count = 0;
		for (int32_t style = start_style; count < 3; style++)
		{
			const int32_t s = style % 3;
			if (song_counts[s] > 0)
			{
				auto songs = pvsel::SortWithStyle(sel->sel_pv_list, sel->difficulty, sel->edition, s);

				auto* game_vec = sel->sel_pv_list.pv_data;
				if (game_vec) {
					game_vec->end_ = game_vec->begin_;
					pvsel::PvData** ptr = game_vec->begin_;
					pvsel::PvData** cap = game_vec->cap_;
					for (auto* pv : songs) {
						if (ptr < cap) {
							*ptr = pv;
							ptr++;
						}
					}
					game_vec->end_ = ptr;
				}

				// cur_sort_index has no static_assert on its offset, so validate both pointer and bounds.
				if (sel->cur_sort_index != nullptr) {
					const int32_t idx = *sel->cur_sort_index;
					if (idx >= 0 && idx < 21)
						sel->song_counts[idx] = song_counts[s];
				}
				pvsel::CalculateAllSongCount(sel, CheckSongPertainsWrapperPS4);

				PVListSetSelectedIndexPS4(sel, GetSelectedIndex(sel));
				InitCommonMenuPVList(&sel->cmn_menu, &sel->sel_pv_list);
				return;
			}

			count++;
		}
	}
};

HOOK_DEFINE_TRAMPOLINE(PVselPS4InitHook) {
	static bool Callback(PVselPS4* sel) {
		{ static int s = 0; if (s++ < 4) /* WriteLog("[PVSEL] Init gs_win=%d\n", pvsel::gs_win ? 1 : 0) */; }
		// Same clean start as the Switch hook: no plugin overlay carries over
		// from whatever screen ran before.
		Hints::SetPvSelActive(false);
		Hints::SetSongConfirmActive(false);
		SongQuickJump::SetPvSelActive(false);
		if (Config::enableNewClassics) pvsel::RequestAssetsLoad();
		// NC-only: the game-style selector window is a New Classics feature; the
		// song list / search must keep working with it off, so only create it
		// when enableNewClassics is set.
		if (Config::enableNewClassics && !pvsel::gs_win && !IsPlaylistMode())
		{
			pvsel::gs_win = std::make_unique<pvsel::GSWindow>();
			pvsel::gs_win->SetPreferredStyle(nc::GetSharedData().pv_sel_selected_style);
		}

		state.nc_song_entry.reset();
		state.nc_chart_entry.reset();
		// Force SetGlobalStateSelectedData to repopulate even if the cursor re-opens on the same pv_id.
		style_dirty = true;

		return Orig(sel);
	}
};

// The name-sort tab strip is 12 tiles (name_01..name_12: A-B, C-D, E-H, I-L,
// M-N, O-R, S, T, U-Z, 1-9, ALL, FAVOURITE). The loader leaves slot 10 empty and
// parks name_11/name_12 one slot late, so FUN_0011b830 plays nothing for ALL
// (the cursor freezes on "1-9") and plays the ALL tile for FAVOURITE -- the
// heart tile is unreachable. Slide the two tail entries back one slot.
static void PatchNameRowTable()
{
	auto& mod = exl::util::GetMainModuleInfo().m_Total;
	auto* tbl = reinterpret_cast<uintptr_t*>(mod.m_Start + 0xca3d68);
	if (tbl[10] == 0 && tbl[11] != 0 && tbl[12] != 0)
	{
		tbl[10] = tbl[11];
		tbl[11] = tbl[12];
		/* WriteLog("[PVSEL] name row patched: slot10=name_11, slot11=name_12\n") */;
	}
}

// Port of the Switch PVsel gate (pv_sel_switch.cpp) to the PS4 task.
HOOK_DEFINE_TRAMPOLINE(PVselPS4CtrlHook) {
	static bool Callback(PVselPS4* sel) {
		if (!sel) return Orig(sel);

		// state 0 = loading: hold input and keep the plugins off until assets are up.
		if (Config::enableNewClassics && sel->state == 0 && !pvsel::CheckAssetsLoaded()) {
			Hints::SetPvSelActive(false);
			Hints::SetSongConfirmActive(false);
			SongQuickJump::SetPvSelActive(false);
			return false;
		}

		bool ret = Orig(sel);

		PatchNameRowTable();

		// Favourite toggle: done by BYTE PATCHES now (mod_ft patches the game's
		// own key-0x11 checks to key 0x49).

		if (!IsSurvivalMode() && !IsPlaylistMode())
		{
			// The customize menu runs the same Ctrl on top of this task, so the
			// style badge must go away while it is open.
			const bool customizeOpen = game::IsCustomizeSelTaskReady();

			if (pvsel::gs_win && pvsel::CheckAssetsLoaded() && !customizeOpen)
			{
				pvsel::gs_win->SetVisible(true);

				if (pvsel::gs_win->Ctrl())
				{
					PVselPS4ChangeSortFilter(sel, 0);
					style_dirty = true;
				}

				pvsel::SetSongToggleable(sel);
			}
			else if (pvsel::gs_win)
			{
				pvsel::gs_win->SetVisible(false);
			}

			SetGlobalStateSelectedData(sel);
			nc::GetSharedData().pv_sel_selected_style = pvsel::GetSelectedStyleOrDefault();

			// PS4 state machine: state 6 is the song list, state 8 is start-settings / confirmation.
			if (sel->state == 6)
			{
				if (!customizeOpen && IsFadeEnd())
				{
					Hints::ProcessInput();
					Hints::SetPvSelActive(true);
					Hints::SetSongConfirmActive(false);
					SongQuickJump::SetPvSelActivePs4(true, sel);
				}
				else
				{
					Hints::SetPvSelActive(false);
					Hints::SetSongConfirmActive(false);
					SongQuickJump::SetPvSelActive(false);
				}
			}
			else if (sel->state == 8)
			{
				// Start-settings / confirmation screen.
				Hints::ProcessInput();
				Hints::SetPvSelActive(false);
				Hints::SetSongConfirmActive(true);
				SongQuickJump::SetPvSelActive(false);
			}
			else
			{
				Hints::SetPvSelActive(false);
				Hints::SetSongConfirmActive(false);
				SongQuickJump::SetPvSelActive(false);
			}
		}
		else
		{
			if (pvsel::gs_win)
				pvsel::gs_win->SetVisible(false);
			Hints::SetPvSelActive(false);
			Hints::SetSongConfirmActive(false);
			SongQuickJump::SetPvSelActive(false);
		}

		return ret;
	}
};

HOOK_DEFINE_TRAMPOLINE(PVselPS4DestHook) {
	static bool Callback(uint64_t a1) {
		// Engine teardown FIRST.  Resetting gs_win / unloading the PVsel sets
		// before Orig let the engine's Dest walk state that pointed into what we
		// had already dropped on the PVsel -> customize hand-off.
		bool ret = Orig(a1);
		pvsel::gs_win.reset();
		pvsel::UnloadAssets();
		return ret;
	}
};

extern volatile bool g_pvselDispActive;
extern volatile uint64_t g_pvselObj;

HOOK_DEFINE_TRAMPOLINE(PVselPS4DispHook) {
	static void Callback(uint64_t a1) {
		g_pvselObj        = a1;
		g_pvselDispActive = true;
		Orig(a1);
		g_pvselDispActive = false;
		if (pvsel::gs_win) {
			static int s = 0; if (s++ < 8) { /* WriteLog("[PVSEL] Disp gs_win=%d\n", pvsel::gs_win ? 1 : 0) */; }
			pvsel::gs_win->Disp();
		}
	}
};

void InstallPvSelPS4Hooks()
{
	PVselPS4CreateSortedPVListHook::InstallAtOffset(0x10dee0);
	PVselPS4InitHook::InstallAtOffset(0x10c1e0);
	PVselPS4CtrlHook::InstallAtOffset(0x10e9c0);
	// Real teardown is FUN_001173e0 (frees the sorted-list vector, DelTask, resets
	// +0x3478/-0x347c/-0x3484, returns !CheckTaskReady); it is called through a vtable
	// slot. 0x12c5d8 was a PC-derived address and hooked nothing.
	PVselPS4DestHook::InstallAtOffset(0x1173e0);
	PVselPS4DispHook::InstallAtOffset(0x118050);
}
