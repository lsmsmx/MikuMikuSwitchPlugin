namespace exitMenu {
void init ();
} // namespace exitMenu
namespace pvSel {
void init ();
void hide ();
void unhide ();
extern std::unordered_map<i32, i32> survivalIndexIds;
} // namespace pvSel
namespace gallery {
void init ();
} // namespace gallery
namespace options {
void init ();
} // namespace options
namespace pause_menu {
void init ();
} // namespace pause
namespace customize {
void init ();
void onAddTask (void *task, const char *name);
// Called by ChangeSubGameStateHook when the game leaves customize (MENU_SWITCH):
// drop the "customize owns the footer" state BEFORE the main menu replays its
// own chrome, so the fresh footer is not hidden by us.
void onLeave ();
// Destroy the customize chara-badge layers (text / number / plates). Called on
// EVERY game-state change: while still on the customize screen they are rebuilt
// on the next tick, and on a real exit that creates no menu task (TRIANGLE ->
// song list) this is what takes them down.
void charaStopAll ();
// Called from the layer-creation funnel when the customize scene builds a layer.
void EnsureCustomizeBg (int sceneId);
} // namespace customize
namespace result {
void init ();
// Called from the shared AddTask hook (installed by the pause swap) so the
// result task can be re-pointed at the PS4 class, same recipe as the pause.
void onAddTask (u64 task, const char *name);
} // namespace result
namespace decoration {
void init ();
} // namespace decoration
namespace pvWatch {
void init ();
} // namespace pvWatch
namespace pvGame {
void init (bool screenshot_l_s = false);
} // namespace pvGame
namespace genericDialog {
void init ();
// Installs only the dialog-on-screen detection (s_id) -- used when ft_ui is off.
void InstallDetectionOnly ();
// True while a generic dialog (help / limit message) is on screen.
bool IsUp ();
} // namespace genericDialog
namespace commonUi {
void init ();
} // namespace commonUi
namespace commonMenu {
void init ();
} // namespace commonMenu
namespace leaderboard {
void init ();
} // namespace leaderboard
