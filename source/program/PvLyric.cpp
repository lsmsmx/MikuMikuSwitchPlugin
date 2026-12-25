#include "PvLyric.hpp"
#include "lib.hpp"

// In-song lyric line, removing the hardcoded 75-byte limit.
//
// pv_game::set_lyric (0x174710) copies the line into an inline char[76] with a
// bounded copy FUN_00058930 (dst, src, cap) at 0x174828, cap 0x4C -> truncates
// at 75 bytes. The bottom bar renders that struct buffer (pv_game_play_data::disp
// @0x175DC0 tails into text renderer 0x1BF8C0 with the buffer in x1 at 0x175EC8).
//
// 0x58930 is generic but cap 0x4C is used by exactly one caller (set_lyric), so a
// trampoline on it spots the lyric copy and also writes the full line to s_lyric.
// The inline hook at 0x175EBC (after x1 is loaded, before the tail call) feeds
// s_lyric to the renderer. 0x175EBC%8!=0 -> 20-byte window ends exactly at
// 0x175ED0 (next function), so it does not clobber that LAB. (Hooking the tail
// `b` at 0x175EC8 would clobber 0x175ED0.)
//
// NOTE: the upward-growing multi-line variant (trampoline on 0x1BF8C0 + GetFont)
// hung the game even with logging removed -- reverted. `\n` still works; the
// engine just wraps downward. Do not call WriteLog from the render callback.
namespace PvLyric {
    static char s_lyric[0x400];

    HOOK_DEFINE_TRAMPOLINE(BoundedCopyHook) {      // 0x58930: (dst, src, cap)
        static u64 Callback(u64 dst, u64 src, u64 cap) {
            u64 r = Orig(dst, src, cap);
            if (cap == 0x4C) Orig((u64)s_lyric, src, sizeof(s_lyric));   // full line
            return r;
        }
    };

    HOOK_DEFINE_INLINE(LyricDrawHook) {            // 0x175EBC: string is in x1
        static void Callback(exl::hook::InlineCtx* ctx) {
            ctx->X[1] = reinterpret_cast<u64>(s_lyric);
        }
    };

    void init() {
        BoundedCopyHook::InstallAtOffset(0x00058930);
        LyricDrawHook::InstallAtOffset(0x00175ebc);
    }
}