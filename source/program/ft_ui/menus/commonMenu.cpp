#include "../diva_ftui.hpp"
#include "lib.hpp"
#include "logger.hpp"
#include "../../nc/diva_nc.hpp"
#include "../../overlays/PluginHelpUi.hpp"

namespace commonMenu {
using namespace diva_ftui;

InputType prevInput = InputType::UNKNOWN;
bool inited = false;
i32 sceneId = -1;
const char *layerName = nullptr;

bool CommonMenuDisplay (u64 This) {
	// The FT main menu is this task and its display pass runs every frame it is
	// up -- hand the object to the help overlay as its per-frame liveness ping.
	PluginHelpUi::NotifyMainMenuTask (This);
	// +0x6C is the game's own footer slot (PlayHeaderFooter plays <name>+"_footer" there);
	// +0x70 is the invisible "download" layer, which the game SetVisible(0)s -- playing
	// our footer there means it never shows (and on the wrong task, corrupts it).
	auto footer_id = (i32 *)(This + 0x6C);
	auto input     = getInputType ();

	
	// sceneId starts at -1 and is only set by the PlayHeaderFooter hook; building an
	// AetLayerArgs with -1 (CreateAetLayerData(-1,...)) is what died on the first
	// main-menu frame.
	if (sceneId < 0 || layerName == nullptr) return false;

	if (!inited || input != prevInput) {
		prevInput = input;
		inited    = true;

		char buf[128];
		sprintf (buf, "%s_footer_%02d", layerName ? layerName : "", (i32)input);
		// Play through nc's proven helper (diva_nc.hpp): DefaultAetArgs +
		// CreateAetArgsOrg + PlayLayerAetArgs, the path the rest of this mod uses.
		i32 newId = aet::PlayLayer((u32)sceneId, 0xE, buf, 0);
		*footer_id = newId;
	}

	return false;
}

HOOK_DEFINE_TRAMPOLINE(PlayHeaderFooter) {
	static void Callback(u64 a1, u32 id, const char *name) {
		inited    = false;
		sceneId   = id;
		layerName = name;

		Orig(a1, id, name);
	}
};

void init () {
	taskAddition addition;
	addition.display = CommonMenuDisplay;
	// The task IS "CMN_MENU" on Switch too: AddTask(0x4d0ed0a8, "CMN_MENU") (0xabec44),
	// and FUN_0021dad0 stores the name at task+0x2e. "CS_MENU" was a DIFFERENT task object
	// (heap) whose draw pass we were matching by mistake -- CommonMenuDisplay then wrote the
	// footer handle into THAT object's +0x70, corrupting it (the frame-5..10 crash).
	// NOTE: do NOT also register this on the loop path. Loop callbacks run from RunTask
	// *before* Orig(task), and playing an AET layer there crashes the game -- that is
	// precisely why the display pass is a separate pass.
	addTaskAddition ("CMN_MENU", addition);

	PlayHeaderFooter::InstallAtOffset(0x7c0f0);
}
} // namespace commonMenu
