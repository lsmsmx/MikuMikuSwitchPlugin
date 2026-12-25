#include "MotionSlider.hpp"
#include "logger.hpp"
#include <cmath>
#include <cstdint>

// Note-gated gesture model - NOT time based:
//   * AutoPlay reports each frame whether a slide note is near / in its window.
//   * While NO slide is near, the neutral follows the phone: a resting grip in
//     any position is tilt 0, so nothing self-fires.
//   * While a slide IS near, the neutral is frozen at that moment, so the tilt
//     measured is "did the player tilt for THIS note". Holding covers it; a
//     short/fast tilt fires the impulse (flick).
namespace MotionSlider {
namespace {

constexpr u64   kTicksPerMs    = 19200ull;        // 19.2 MHz system tick

constexpr float kRecal         = 1.40f;   // rad; instant reposition
constexpr float kGyroLive      = 0.30f;
constexpr float kImpulseGyro   = 1.30f;   // gyro rad/s spike = flick
constexpr float kImpulseDisp   = 0.50f;   // accel fallback: rad of turn per window
constexpr u64   kFallbackWinMs = 30;

constexpr float kTiltEngage    = 0.20f;   // rad (~11.5 deg) from neutral -> gesture
constexpr float kTiltRelease   = 0.12f;   // rad (~7 deg) back to neutral -> release
constexpr int   kEngageFrames  = 2;
constexpr int   kReleaseFrames = 8;
constexpr u64   kMinHoldMs     = 150;

constexpr u64   kImpulseWindowMs   = 150;
constexpr u64   kImpulseCooldownMs = 260;
constexpr u64   kInitRetryMs   = 1000;
constexpr u64   kGameplayFreshMs = 300;
constexpr int   kDeadReadsToSwitch = 45;

struct Cand { u32 id; u32 style; };
Cand s_cands[3];
int  s_candCount = 0;
int  s_candIdx   = 0;

u32  s_handle       = 0;
bool s_inited       = false;
int  s_deadReads    = 0;
u64  s_nextInitTry  = 0;
u64  s_impulseUntil = 0;
u64  s_nextImpulse  = 0;
u64  s_lastGameplay = 0;

bool  s_hold = false;
int   s_eng  = 0, s_rel = 0;
u64   s_holdUntil = 0;

bool  s_slidesNear = false;
bool  s_needRelease = false;   // after a consume: must return before another tilt
int   s_chainDir = 0;          // chain/slider stick direction while due (L stick)
int   s_chainDir2 = 0;         // second simultaneous slide (R stick)
int   s_flickDir = 0;          // flick D-pad direction while due
int   s_curNote = -1;          // target_index of the due slide
bool  s_newNote = false;       // re-base the neutral on the next update
u64   s_motionUntil = 0;       // brief "still moving" tail so the stick is steady
bool  s_starTap = false;       // due note is a star -> pulse, not hold
bool  s_prevMove = false;
u64   s_starPulseUntil = 0;

bool  s_saInit  = false;
float s_saX = 0.0f, s_saY = 0.0f, s_saZ = 0.0f;

bool  s_calInit = false;
float s_nx = 0.0f, s_ny = 0.0f, s_nz = 1.0f;      // neutral pose (unit gravity)

u64   s_winT = 0;
float s_winH = 0.0f, s_winV = 0.0f;

static inline u64 Now() { return (u64)nn::os::GetSystemTick().GetInt64Value(); }
static inline float Len3(float x, float y, float z) { return std::sqrt(x * x + y * y + z * z); }
static void ResetHold() { s_hold = false; s_eng = 0; s_rel = 0; s_holdUntil = 0; }

static u32 s_builtH = 0xFFFFFFFFu, s_builtP1 = 0xFFFFFFFFu;

// The candidate styles depend on the CURRENT controller modes: dock / handheld /
// tabletop change what GetNpadStyleSet reports, and the six-axis handle from the
// old mode dies with it.  Rebuild whenever the reported set differs from what we
// built for; CheckStyleChange() then re-inits, so switching modes works WITHOUT
// restarting the game.
static void BuildCandidates() {
    const u32 stH = (nn::hid::GetNpadStyleSet != nullptr)
                        ? nn::hid::GetNpadStyleSet(nn::hid::CONTROLLER_HANDHELD) : 0u;
    const u32 st0 = (nn::hid::GetNpadStyleSet != nullptr)
                        ? nn::hid::GetNpadStyleSet(nn::hid::CONTROLLER_PLAYER_1) : 0u;
    if (s_candCount > 0 && stH == s_builtH && st0 == s_builtP1) return;
    s_builtH = stH; s_builtP1 = st0;
    s_candCount = 0;
    /* WriteLog("[MOT] styles h=0x%x p1=0x%x\n", stH, st0) */;
    auto add = [](u32 id, u32 style) { if (s_candCount < 3) s_cands[s_candCount++] = { id, style }; };
    if (stH & nn::hid::NPAD_STYLE_HANDHELD) add(nn::hid::CONTROLLER_HANDHELD, nn::hid::NPAD_STYLE_HANDHELD);
    if (st0 & nn::hid::NPAD_STYLE_FULLKEY)  add(nn::hid::CONTROLLER_PLAYER_1, nn::hid::NPAD_STYLE_FULLKEY);
    if (st0 & nn::hid::NPAD_STYLE_JOYDUAL)  add(nn::hid::CONTROLLER_PLAYER_1, nn::hid::NPAD_STYLE_JOYDUAL);
    if (s_candCount == 0) {
        add(nn::hid::CONTROLLER_HANDHELD, nn::hid::NPAD_STYLE_HANDHELD);
        add(nn::hid::CONTROLLER_PLAYER_1, nn::hid::NPAD_STYLE_FULLKEY);
        add(nn::hid::CONTROLLER_PLAYER_1, nn::hid::NPAD_STYLE_JOYDUAL);
    }
}

static bool TryInit() {
    if (s_inited) return true;
    if (nn::hid::GetSixAxisSensorHandles == nullptr || nn::hid::StartSixAxisSensor == nullptr ||
        nn::hid::GetSixAxisSensorState == nullptr) {
        /* WriteLog("[MOT] six-axis symbols missing\n") */;
        return false;
    }
    const u64 t = Now();
    if (t < s_nextInitTry) return false;
    s_nextInitTry = t + kInitRetryMs * kTicksPerMs;

    BuildCandidates();
    for (int k = 0; k < s_candCount; ++k) {
        const int idx = (s_candIdx + k) % s_candCount;
        const Cand& c = s_cands[idx];
        u32 h = 0;
        const int32_t rc = nn::hid::GetSixAxisSensorHandles(&h, 1, c.id, c.style);
        const int32_t sr = (rc >= 0 && h != 0) ? nn::hid::StartSixAxisSensor(h) : -1;
        if (rc >= 0 && h != 0 && sr >= 0) {
            s_candIdx = idx; s_handle = h; s_inited = true; s_deadReads = 0;
            /* WriteLog("[MOT] six-axis ready idx=%d handle=%u\n", idx, h) */;
            return true;
        }
    }
    return false;
}

static void DropToNextStyle() {
    s_inited = false; s_deadReads = 0; s_handle = 0; ResetHold();
    s_candIdx = (s_candIdx + 1) % (s_candCount > 0 ? s_candCount : 1);
    s_nextInitTry = 0;
}

// Re-init when the controller mode changes (dock<->handheld<->tabletop): the
// old six-axis handle stops reporting in the new mode, and the old candidate
// styles are wrong.  Without this the motion only worked after a game restart.
static void CheckStyleChange() {
    const u32 stH = (nn::hid::GetNpadStyleSet != nullptr)
                        ? nn::hid::GetNpadStyleSet(nn::hid::CONTROLLER_HANDHELD) : 0u;
    const u32 st0 = (nn::hid::GetNpadStyleSet != nullptr)
                        ? nn::hid::GetNpadStyleSet(nn::hid::CONTROLLER_PLAYER_1) : 0u;
    if (stH == s_builtH && st0 == s_builtP1) return;
    s_inited = false; s_handle = 0; s_deadReads = 0; s_nextInitTry = 0;
    ResetHold();
    BuildCandidates();   // rebuilds for the new styles
    s_candIdx = 0;
}

} // namespace

void init() { s_nextInitTry = 0; }

void SetSlidesNear(bool near) { s_slidesNear = near; }
void SetChainDir(int dir) { s_chainDir = dir; }
void SetChainDir2(int dir) { s_chainDir2 = dir; }
void SetStarTap(bool on) { s_starTap = on; }
void SetNote(int index) { if (index != s_curNote) { s_curNote = index; s_newNote = true; } }
void SetFlickDir(int dir) { s_flickDir = dir; }

void ConsumeHold() { s_hold = false; s_eng = 0; s_needRelease = true; }

void MarkGameplay() {
    const u64 n = Now();
    if (s_lastGameplay == 0 || n - s_lastGameplay > 500 * kTicksPerMs) {
        ResetHold();
        s_winT = 0;
    }
    s_lastGameplay = n;
}

void Update(nn::hid::NpadHandheldState* state) {
    if (state == nullptr) return;
    CheckStyleChange();
    if (!TryInit()) return;

    nn::hid::SixAxisSensorState st = {};
    nn::hid::GetSixAxisSensorState(&st, s_handle);

    const float ax = st.acceleration.x, ay = st.acceleration.y, az = st.acceleration.z;
    const float gx = st.angularVelocity.x;
    const float gy = st.angularVelocity.y;
    const float gz = st.angularVelocity.z;
    const float gmag = std::sqrt(gx * gx + gy * gy + gz * gz);
    const u64 now = Now();
    constexpr float kMoveLive = 0.30f;   // below this the motion is ignored (no stick)
    const bool moving = (gmag >= kMoveLive);
    if (moving) s_motionUntil = now + 120 * kTicksPerMs;   // motion grace
    if (s_starTap && moving && !s_prevMove) s_starPulseUntil = now + 90 * kTicksPerMs;  // flick edge
    s_prevMove = moving;

    if (ax == 0.0f && ay == 0.0f && az == 0.0f &&
        gx == 0.0f && gy == 0.0f && gz == 0.0f) {
        if (++s_deadReads >= kDeadReadsToSwitch) DropToNextStyle();
    } else {
        s_deadReads = 0;
    }

    float tH = 0.0f, tV = 0.0f, tMag = 0.0f;
    bool hasTilt = false;
    const float alen = Len3(ax, ay, az);
    const bool accOk = (alen > 0.2f && alen < 3.0f);
    const bool inGame = (s_lastGameplay != 0) &&
                        (now - s_lastGameplay <= kGameplayFreshMs * kTicksPerMs);

    if (accOk) {
        if (!s_saInit) { s_saX = ax; s_saY = ay; s_saZ = az; s_saInit = true; }
        s_saX = 0.65f * s_saX + 0.35f * ax;
        s_saY = 0.65f * s_saY + 0.35f * ay;
        s_saZ = 0.65f * s_saZ + 0.35f * az;
        const float gl = Len3(s_saX, s_saY, s_saZ);
        if (gl > 1e-4f) {
            const float ux0 = s_saX / gl, uy0 = s_saY / gl, uz0 = s_saZ / gl;
            if (!s_calInit) { s_nx = ux0; s_ny = uy0; s_nz = uz0; s_calInit = true; }
            if (s_newNote) {   // new slide: re-base neutral to the current pose
                s_nx = ux0; s_ny = uy0; s_nz = uz0;
                ResetHold(); s_newNote = false;
            }

            float dref = s_nx * ux0 + s_ny * uy0 + s_nz * uz0;
            if (dref > 1.0f) dref = 1.0f;
            if (dref < -1.0f) dref = -1.0f;
            tMag = std::acos(dref);

            float ulen = std::sqrt(s_nx * s_nx + s_ny * s_ny);
            float bux, buy, buz;
            if (ulen < 1e-3f) { bux = 1.0f; buy = 0.0f; buz = 0.0f; }
            else { bux = s_ny / ulen; buy = -s_nx / ulen; buz = 0.0f; }
            const float bvx = s_ny * buz - s_nz * buy;
            const float bvy = s_nz * bux - s_nx * buz;
            const float bvz = s_nx * buy - s_ny * bux;
            {
                float px = ux0 - dref * s_nx, py = uy0 - dref * s_ny, pz = uz0 - dref * s_nz;
                const float plen = Len3(px, py, pz);
                if (plen > 1e-4f) {
                    px /= plen; py /= plen; pz /= plen;
                    tH = tMag * (px * bux + py * buy + pz * buz);
                    tV = tMag * (px * bvx + py * bvy + pz * bvz);
                    hasTilt = true;
                }
            }

            if (!inGame || !s_slidesNear) {
                // No slide due: neutral follows the phone's pose (any resting
                // grip is tilt 0 -> nothing self-fires).
                s_nx = ux0; s_ny = uy0; s_nz = uz0;
                ResetHold();
                s_needRelease = false;
                if (!inGame) { s_impulseUntil = 0; s_winT = 0; }
                tMag = 0.0f;
            } else if (tMag > kRecal) {
                s_nx = ux0; s_ny = uy0; s_nz = uz0;
                tMag = 0.0f; s_winT = 0; ResetHold();
            } else if (!s_hold) {
                // Slide near: neutral frozen (captured at note arrival), so tMag
                // = "did the player tilt for THIS note".
                if (s_needRelease) {
                    // Previous note used this gesture: must return to neutral
                    // before a new tilt can cover the next note.
                    if (tMag <= kTiltRelease) s_needRelease = false;
                    s_eng = 0;
                } else if (tMag >= kTiltEngage) {
                    if (++s_eng >= kEngageFrames) {
                        s_hold = true;
                        s_holdUntil = now + kMinHoldMs * kTicksPerMs;
                    }
                } else {
                    s_eng = 0;
                }
            } else {
                if (tMag <= kTiltRelease) { if (s_rel < 99) ++s_rel; }
                else s_rel = 0;
                if (now >= s_holdUntil && s_rel >= kReleaseFrames) {
                    s_hold = false;
                    s_eng = 0;
                }
            }
        }
    }

    // Flick impulse (short/fast tilt).
    if (inGame) {
        if (gmag >= kGyroLive) {
            s_winT = 0;
            if (gmag >= kImpulseGyro && now >= s_nextImpulse) {
                s_impulseUntil = now + kImpulseWindowMs * kTicksPerMs;
                s_nextImpulse  = now + kImpulseCooldownMs * kTicksPerMs;
            }
        } else if (accOk && hasTilt) {
            if (s_winT == 0) {
                s_winT = now; s_winH = tH; s_winV = tV;
            } else if (now - s_winT >= kFallbackWinMs * kTicksPerMs) {
                const float dH = tH - s_winH, dV = tV - s_winV;
                const float disp = std::sqrt(dH * dH + dV * dV);
                if (disp >= kImpulseDisp && now >= s_nextImpulse) {
                    s_impulseUntil = now + kImpulseWindowMs * kTicksPerMs;
                    s_nextImpulse  = now + kImpulseCooldownMs * kTicksPerMs;
                }
                s_winT = now; s_winH = tH; s_winV = tV;
            }
        }
    }

    // Like TouchSlider: deflect the stick immediately on a TILT (the accel
    // angle changes the instant the device turns), not on gyro velocity (which
    // ramps up and caused the delay). Small threshold = snappy.
    if (inGame && !s_needRelease && now < s_motionUntil) {
        // Continuous while moving (works for slides and stars; a pulsed version
        // missed half the stars).
        if (s_chainDir != 0) { state->analogStickL[0] = s_chainDir * 32767; state->analogStickL[1] = 0; }
        if (s_chainDir2 != 0) { state->analogStickR[0] = s_chainDir2 * 32767; state->analogStickR[1] = 0; }
    }
}

bool SlideImpulseActive() {
    return s_impulseUntil != 0 && Now() < s_impulseUntil;
}

bool SlideHoldActive() {
    return s_hold;
}

} // namespace MotionSlider