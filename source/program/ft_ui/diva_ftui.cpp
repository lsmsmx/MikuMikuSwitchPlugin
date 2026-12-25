#include "diva_ftui.hpp"
#include "lib.hpp"
#include "Types.hpp"
#include "Allocator.hpp"
#include "logger.hpp"
#include "ModLoader.hpp"

extern i32 theme;

namespace diva_ftui {
FUNCTION_PTR (void *, GetInputState, 0x1fd450, i32 a1); // FUN_001fd450
FUNCTION_PTR (bool, IsButtonTapped, 0x1fc910, void *state, Button button, i32 mode); // FUN_001fc910
FUNCTION_PTR (bool, IsButtonDown, 0x1fcbb0, void *state, Button button, i32 mode); // FUN_001fcbb0
FUNCTION_PTR (void *, CreateAetLayerData, 0x1db4c0, AetLayerArgs *args, i32 aetSceneId, const char *layerName, i32 priority, AetAction action); // FUN_001db4c0
FUNCTION_PTR (i32, PlayAetLayer, 0x21f930, AetLayerArgs *args, i32 id); // FUN_0021f930
FUNCTION_PTR (void, GetComposition, 0x2201c0, AetComposition *composition, i32 id); // FUN_002201c0
FUNCTION_PTR (void, ApplyAetLayerLocation_Raw, 0x71e3d0, float x, float y, float z, AetLayerArgs *args); // FUN_0071e3d0
FUNCTION_PTR (void, PlaySoundEffect, 0x607db0, const char *name, float volume); // FUN_00607db0
FUNCTION_PTR (u64, GetPvLoadData, 0x3d41a0); // FUN_003d41a0
FUNCTION_PTR (void, FreeSubLayers_Raw, 0x7cee0, AetComposition *sublayerData, void *node);
FUNCTION_PTR (void, RealStopAet, 0x021fab0, i32 *id); // FUN_0021fab0
FUNCTION_PTR (void *, operatorNew, 0x9F87C0, u64); // already present
FUNCTION_PTR (void *, operatorDelete, 0x9F87A0, void*); // already present
FUNCTION_PTR (void, GetFSCTRankData, 0xe09c0, i32 *fsRank, i32 *ctRank, i32 *fsPoints, i32 *ctPoints); // FUN_000e09c0
FUNCTION_PTR (bool, IsSurvival, 0x15f230); // FUN_0015f230
FUNCTION_PTR (bool, SurvivalCleared, 0x15f650); // FUN_0015f650
FUNCTION_PTR (i32, LifeGauge, 0x15f510); // FUN_0015f510
FUNCTION_PTR (FontInfo *, GetFont, 0x2194b0, FontInfo *font, FontId id); // FUN_002194b0
FUNCTION_PTR (FontInfo *, GetLangFont, 0x2194e0, FontInfo *font, FontId id, bool langSpecific); // FUN_002194e0
FUNCTION_PTR (void, GetSpriteFont, 0x219690, FontInfo *font, i32 sprId, i32 width, i32 height); // FUN_00219690
FUNCTION_PTR (void, SetFontSize, 0x219670, FontInfo *font, f32 width, f32 height); // FUN_00219670
FUNCTION_PTR (DrawParams *, DefaultDrawParams, 0x2197a0, DrawParams *params); // FUN_002197a0
FUNCTION_PTR (void, DrawTextA, 0x219cd0, DrawParams *params, u32 flags, const char *text); // FUN_00219cd0
FUNCTION_PTR (void, DrawTextFmt, 0x219a60, DrawParams *params, u32 flags, const char *fmt, ...); // FUN_00219a60
FUNCTION_PTR (void, DefaultSprArgs, 0x615240, SprArgs *args); // FUN_00615240
FUNCTION_PTR (SprArgs *, DrawSpr, 0x612310, SprArgs *args); // FUN_00612310
FUNCTION_PTR (Texture *, TextureLoadTex2D, 0x66a3d0, u32 id, i32 format, u32 width, u32 height, i32 mip_levels, void **data, i32 unk, bool generate_mips); // FUN_0066a3d0
FUNCTION_PTR (void, TextureRelease, 0x66aa00, Texture *);
FUNCTION_PTR (void, GetPlayerRank, 0x6cf050, i32 *exp, i32 *rank); // FUN_006cf050
FUNCTION_PTR (void *, GetSaveData, 0xc9590); // FUN_000c9590
FUNCTION_PTR (void *, FindScore, 0xc7890, void *saveData, i32 pvId); // FUN_000c7890
FUNCTION_PTR (void *, GetScoreDifficulty, 0xcac90, void *score, i32 unk, i32 diff, i32 extra); // FUN_000cac90
FUNCTION_PTR (bool, IsScoreDifficultyUnlocked, 0xca300, void *scoreDifficulty); // FUN_000ca300
FUNCTION_PTR (void *, FindModule, 0xc8c30, void *saveData, u32 moduleId); // FUN_000c8c30
FUNCTION_PTR (void *, FindCstmItem, 0xc8870, void *saveData, u32 itemId); // FUN_000c8870
FUNCTION_PTR (void *, FindHairstyle, 0xc8850, void *saveData, u32 hairId); // FUN_000c8850
FUNCTION_PTR (void *, DivaDbMgr,    0x420d70, void);                                 // FUN_00420d70
FUNCTION_PTR (void,   DivaDbLookup, 0x4217a0, void *mgr, u32 id, void *out);         // FUN_004217a0
FUNCTION_PTR (bool, CheckModuleUnlocked, 0xc8670, void *moduleSaveData);  // FUN_000c8670
FUNCTION_PTR (void, LoadAetSet, 0x21f510, i32 id,  libcxx_string *out); // FUN_0021f510
FUNCTION_PTR (bool, LoadAetSetFinish, 0x21f5c0, i32 id); // FUN_0021f5c0
FUNCTION_PTR (void, LoadSprSet, 0x611fa0, i32 id, stringRange *out); // FUN_00611fa0
FUNCTION_PTR (bool, LoadSprSetFinish, 0x6120a0, i32 id); // FUN_006120a0
FUNCTION_PTR (void, UnloadAetSet, 0x21f5f0, i32 id); // FUN_0021f5f0
FUNCTION_PTR (void, UnloadSprSet, 0x612180, i32 id); // FUN_00612180
FUNCTION_PTR (bool, ResolveFilePath, 0x1f4480, libcxx_string *from, libcxx_string *out); // FUN_001f4480
FUNCTION_PTR (u32 *, GetSpriteId, 0x61db40, void *a1, stringRange *name); // FUN_0061db40
FUNCTION_PTR (u32 *, GetSprSetId, 0x61d910, void *a1, stringRange *name); // FUN_0061d910
FUNCTION_PTR (bool, CheckTaskReady, 0x21d160, Task *task); // FUN_0021d160
FUNCTION_PTR (bool, AddTask, 0x21dab0, Task *task, const char *name); // FUN_0021dab0
FUNCTION_PTR (bool, DelTask, 0x21d930, Task *task);  // FUN_0021d930

// DB manager fields. Each holds a *pointer* and may be NULL until initialised.
DbPtr<vector<PvDbEntry *>>         pvs        {0xCE1B90 + 0xA0};
DbPtr<libcxx_map<i32, PvSpriteId>> pvSprites  {0xCC7A28};
DbPtr<vector<AetDbSceneEntry>>     aetDbScenes{0xCDF520 + 0x118};
DbPtr<libcxx_map<i32, AetData>>    aets       {0xCDF700 + 0x88};
DbPtr<vector<ModuleData>>          modules    {0xCE1708};
DbPtr<vector<libcxx_string>>       romDirs    {0xCDF7C0};

inline void ApplyAetLayerLocation(AetLayerArgs *args, Vec3 *locationData) {
	if (args && locationData) {
		ApplyAetLayerLocation_Raw(locationData->x, locationData->y, locationData->z, args);
	}
}

inline void FreeSubLayers(AetComposition *sublayerData, AetComposition *sublayerData2, void *first_element) {
	FreeSubLayers_Raw(sublayerData, first_element != nullptr ? first_element : sublayerData2);
}

FontInfo::FontInfo () {
	memset (this, 0, sizeof (FontInfo));
	GetLangFont (this, FontId::FNT_36_DIVA_36_38, true);
}

DrawParams::DrawParams () {
	memset (this, 0, sizeof (DrawParams));
	DefaultDrawParams (this);
}

SprArgs::SprArgs () { DefaultSprArgs (this); }

void appendThemeInPlace (char *name) {
	if (!name) return;
	switch (GetThemeValue ()) {
	case 1: strcat (name, "_f"); break;
	case 2: strcat (name, "_t"); break;
	default: strcat (name, "_ft"); break;
	}
}

void appendThemeInPlaceDx (char *name) {
	if (!name) return;
	switch (GetThemeValue ()) {
	case 1: strcat (name, "_f"); break;
	case 2: strcat (name, "_t"); break;
	case 3: strcat (name, "_dx"); break;
	default: strcat (name, "_ft"); break;
	}
}

char * appendTheme (const char *name) {
	if (!name) return nullptr;
	char *themeStr = (char *)calloc (strlen (name) + 5, sizeof (char));
	if (!themeStr) return nullptr;
	strcpy (themeStr, name);
	appendThemeInPlace (themeStr);
	return themeStr;
}

char * appendThemeDx (const char *name) {
	if (!name) return nullptr;
	char *themeStr = (char *)calloc (strlen (name) + 5, sizeof (char));
	if (!themeStr) return nullptr;
	strcpy (themeStr, name);
	appendThemeInPlaceDx (themeStr);
	return themeStr;
}

void appendStringInPlace (string *str, const char *append) {
	if (str && append) {
		*str += append;
	}
}

void appendThemeInPlaceString (string *name) {
	if (!name) return;
	// Fixed off-by-one: match appendThemeInPlace (1 = _f, 2 = _t, else _ft).
	switch (GetThemeValue ()) {
	case 1: appendStringInPlace (name, "_f"); break;
	case 2: appendStringInPlace (name, "_t"); break;
	default: appendStringInPlace (name, "_ft"); break;
	}
}

InputType getInputType () {
	void *st = (void *)GetInputState (0);
	if (!st) return InputType::UNKNOWN;
	return (InputType)*(i32 *)((u64)st + 0x2E8);
}

bool isMovieOnly (PvDbEntry *entry) {
	if (!entry) return false;
	for (auto i = 0; i < 5; i++)
		for (auto it = entry->difficulties[i].begin (); it != entry->difficulties[i].end (); it++)
			if (it->isMovieOnly) return true;

	return false;
}

std::optional<PvDbEntry *> getPvDbEntry (i32 id) {
	if (id < 0 || !pvs) return std::nullopt;
	for (auto entry = pvs->begin(); entry != pvs->end(); entry++) {
		if (!*entry || (*entry)->id != id) continue;
		return std::optional (*entry);
	}
	return std::nullopt;
}

Vec4 getPlaceholderRect (AetLayoutData layer) {
	float xDiff = layer.width / 2;
	float yDiff = layer.height / 2;

	Vec4 vec;
	vec.x = layer.position.x - xDiff;
	vec.y = layer.position.x + xDiff;
	vec.z = layer.position.y - yDiff;
	vec.w = layer.position.y + yDiff;

	return vec;
}

Vec2 getClickedPos (void *inputState) {
	if (!inputState) return Vec2 (0.0f, 0.0f);
	f32 x = *(f32 *)((u64)inputState + 0x158);
	f32 y = *(f32 *)((u64)inputState + 0x15C);
	return Vec2 (x, y);
}

void StopAet (i32 *id) {
	if (!id) return;
	RealStopAet (id);
	*id = 0;
}

AetLayerArgs::AetLayerArgs (const char *sceneName, const char *layerName, i32 priority, AetAction action) { this->create (sceneName, layerName, priority, action); }
AetLayerArgs::AetLayerArgs (i32 sceneId, const char *layerName, i32 priority, AetAction action) { this->create (sceneId, layerName, priority, action); }

void AetLayerArgs::create (const char *sceneName, const char *layerName, i32 priority, AetAction action) {
	i32 sceneId = -1;
	if (sceneName && aetDbScenes) {
		for (auto it = aetDbScenes->begin (); it != aetDbScenes->end (); it++) {
			if (it->name.c_str () && strcmp (it->name.c_str (), sceneName) == 0) {
				sceneId = it->id;
				break;
			}
		}
	}
	CreateAetLayerData (this, sceneId, layerName, priority, action);
}

void AetLayerArgs::create (i32 sceneId, const char *layerName, i32 priority, AetAction action) {
	CreateAetLayerData (this, sceneId, layerName, priority, action);
}

void AetLayerArgs::play (i32 *id) {
	if (!id) return;
	*id = PlayAetLayer (this, *id);
}

void AetLayerArgs::setPosition (Vec3 position) {
	ApplyAetLayerLocation (this, &position);
}

std::multimap<std::string, taskAddition> taskAdditions;

// task->name is a fixed char[32]. Always copy into a bounded, NUL-terminated buffer.
static const char* BoundedTaskName(const Task* task, char (&buf)[33]) {
    int i = 0;
    for (; i < 32; i++) { char c = task->name[i]; if (c == 0) break; buf[i] = c; }
    buf[i] = 0;
    return buf;
}

HOOK_DEFINE_TRAMPOLINE(RunTask) {
    static void Callback(Task *task) {
        if (!task) return;

        // Avoid double-calling Orig(task) on non-RUNNING tasks while still
        // letting INIT/DESTROY additions run once.
        if (task->state != TaskState::RUNNING &&
            task->op != TaskOp::INIT &&
            task->op != TaskOp::DESTROY) {
            Orig(task);
            return;
        }

        char nm[33];
        auto it = taskAdditions.equal_range (BoundedTaskName(task, nm));
        std::optional<taskFunction> func;
        for (auto functions = it.first; functions != it.second; functions++) {
            auto funcs = functions->second;
            if (task->op == TaskOp::INIT && (func = funcs.init)) {
                if (func.value () ((u64)task)) return;
            } else if (task->op == TaskOp::LOOP && (func = funcs.loop)) {
                if (func.value () ((u64)task)) return;
            } else if (task->op == TaskOp::DESTROY && (func = funcs.destroy)) {
                if (func.value () ((u64)task)) return;
            }
        }

        auto op = task->op;
        Orig(task);
        if (op == TaskOp::LOOP && task->nextState == TaskState::NONE) {
            for (auto functions = it.first; functions != it.second; functions++) {
                auto funcs = functions->second;
                if (auto func = funcs.destroy) func.value () ((u64)task);
            }
        }
    }
};

// exlaunch does NOT support installing ONE HOOK_DEFINE_INLINE at more than one address.
// Each display call site gets its own hook definition, and all three share RunTaskDispBody.
static void RunTaskDispBody(exl::hook::InlineCtx* ctx) {
    Task* task = reinterpret_cast<Task*>(ctx->X[0]);
    if (!task) return;

    if ((task->state == TaskState::RUNNING || task->state == TaskState::SUSPENDED)
        && task->op != TaskOp::INIT && task->op != TaskOp::DESTROY) {

        char nm[33];
        auto it = taskAdditions.equal_range(BoundedTaskName(task, nm));
        for (auto functions = it.first; functions != it.second; functions++) {
            if (auto func = functions->second.display) {
                if (func.value()((u64)task)) return;
            }
        }
    }
}

void (*DisplayTick)() = nullptr;

HOOK_DEFINE_INLINE(RunTaskDispInline0) {
    static void Callback(exl::hook::InlineCtx* ctx) {
        if (DisplayTick != nullptr) {
            auto fn = DisplayTick;
            DisplayTick = nullptr; // once per frame, even with several tasks on layer 0
            fn();
        }
        RunTaskDispBody(ctx);
    }
};
HOOK_DEFINE_INLINE(RunTaskDispInline1) { static void Callback(exl::hook::InlineCtx* ctx) { RunTaskDispBody(ctx); } };
HOOK_DEFINE_INLINE(RunTaskDispInline2) { static void Callback(exl::hook::InlineCtx* ctx) { RunTaskDispBody(ctx); } };

void addTaskAddition (const char *name, taskAddition addition) {
	if (!name) return;
	taskAdditions.insert (std::pair (name, addition));
}

void init() {
    RunTask::InstallAtOffset(0x21dd00);

    RunTaskDispInline0::InstallAtOffset(0x21d4e8);
    RunTaskDispInline1::InstallAtOffset(0x21d5a8);
    RunTaskDispInline2::InstallAtOffset(0x21d668);
}

} // namespace diva_ftui
