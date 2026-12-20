// LOCAL (ETM): the PlayStation 2 button layout on foot (ps2_controls.cpp)
#pragma once
#include <cstdint>

bool EtmPs2On();  // the setting is on and the player is on foot
void EtmPs2Log(uint32_t bits);
// For the length of the game's pad-to-action call: Controller Config C, whose slots 11 and 14 are strafe left and right.
// The player's own choice ([0x377008], saved with the game) is put back.
struct EtmPs2Config {
    EtmPs2Config();
    ~EtmPs2Config();
    uint32_t before = 0;
    bool on = false;
};
