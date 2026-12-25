#pragma once
#include "hid.hpp"

// Motion-sensor slide input. Self-contained: it only reports whether a slide
// gesture is active. AutoPlay's slide coverage reads these two flags.
//   * flick  = a short/fast tilt (impulse)
//   * slider = a tilt held away from the resting pose (hold)
namespace MotionSlider {

    void init();
    void Update(nn::hid::NpadHandheldState* state);
    void MarkGameplay();

    // Reported by AutoPlay each frame: is a slide note near / in its hit window.
    void SetSlidesNear(bool near);

    // Direction (-1 left / +1 right / 0 none) of the chain/slider due now.
    // While the player holds a tilt this is fed to the left stick so the ENGINE
    // runs the chain itself (one Cool, correct break) instead of force-hitting.
    void SetChainDir(int dir);

    // Second simultaneous slide (opposite-direction dual): drives the RIGHT
    // stick so the engine sees both directions at once (like TouchSlider's two
    // screen zones).
    void SetChainDir2(int dir);

    // True when the due note is a STAR: drive the stick as a short PULSE on each
    // motion wave (a discrete flick, like AutoPlay's tap) instead of a hold.
    void SetStarTap(bool on);

    // target_index of the slide note currently due. When it changes (a new
    // note), the neutral is re-based to the current pose, so the tilt is judged
    // for THAT note and a resting grip never latches a gesture.
    void SetNote(int index);

    // Flick direction (FourDirections, -1 left / +1 right). Flicks read the
    // engine's 0x1352c..0x1352f flags (D-pad), NOT the stick, so we drive the
    // D-pad while gesturing; chains use the stick (0x13530/0x13531).
    void SetFlickDir(int dir);

    // Called by AutoPlay after a note is covered: the gesture is used up, so the
    // next flick/slide needs a fresh wave (return + tilt again).
    void ConsumeHold();

    bool SlideImpulseActive();
    bool SlideHoldActive();

} // namespace MotionSlider