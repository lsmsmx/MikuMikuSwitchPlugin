#pragma once

namespace nc {
enum GameStyle : int32_t { GameStyle_Arcade = 0, GameStyle_Console = 1, GameStyle_Mixed = 2, GameStyle_Max };
} // namespace nc

// NOTE: this header used to also declare a set of function-pointer variables
// (nc::DbReady, nc::CheckSongHasStyleAvailable, nc::SetStateSong,
// nc::ResetStateSong, nc::FindSongEntry, nc::FindDifficultyEntry,
// nc::FindChart) that nothing ever assigned.  Worse, because they carried the
// same extern "C" names as the real nc/ functions, the linker resolved the
// variable symbols to those functions, so a call read the function's first
// code bytes as an address and branched into nothing (SIGSEGV -- the
// `blr x0` seen in pvSel::OnPvDbRead).  The callers now call the real
// functions directly, so the indirection is gone.
