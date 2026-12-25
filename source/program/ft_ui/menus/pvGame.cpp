 #include "../diva_ftui.hpp"
#include "menus.hpp"
#include <string>

namespace pvGame {
using namespace diva_ftui;

i32 prcInfoId = 0;
InputType previousInputType = InputType::UNKNOWN;

FUNCTION_PTR(bool, isPractice, 0x000dff90);

bool PVGameInit(u64 This) {
    if (isPractice()) {
        InputType input = getInputType();
        previousInputType = input;

        std::string buf = "prc_info_";
        if ((int)input < 10) buf += "0";
        buf += std::to_string((u8)input);

        AetLayerArgs layer("AET_NSWGAM_GAME_MAIN", buf.c_str(), 0xD, AetAction::IN_LOOP);
        layer.play(&prcInfoId);
    }
    return false;
}

bool PVGameLoop(u64 This) {
    InputType input = getInputType();
    if (isPractice() && input != previousInputType) {
        StopAet(&prcInfoId);
        previousInputType = input;

        std::string buf = "prc_info_";
        if ((int)input < 10) buf += "0";
        buf += std::to_string((u8)input);

        AetLayerArgs layer("AET_NSWGAM_GAME_MAIN", buf.c_str(), 0xD, AetAction::LOOP);
        layer.play(&prcInfoId);
    }
    return false;
}

bool PVGameDestroy(u64 This) {
    StopAet(&prcInfoId);
    return false;
}

void init() {
    taskAddition addition;
    addition.init    = PVGameInit;
    addition.loop    = PVGameLoop;
    addition.destroy = PVGameDestroy;
    addTaskAddition("PVGAME", addition);
}

} // namespace pvGame
