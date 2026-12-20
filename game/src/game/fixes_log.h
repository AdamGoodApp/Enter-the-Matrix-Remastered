// LOCAL (ETM): proof counters for the game-bug fixes (fixes.cpp, fixes2.cpp, fixes3.cpp, fixes4.cpp). One log line the first time
// each fix fires, then at 10, 100, 1000 ... hits. ETM_FIX_LOG=1 also logs every 60th hit and a summary every 30 s.
#pragma once
#include <cstdint>

enum EtmFix : int {
    kFixCorner, kFixAim, kFixPartner, kFixFlashlight, kFixCutsceneGiveUp,
    kFixCarDeep, kFixCarRescue, kFixFightCam, kFixAiJump, kFixNotice, kFixSectionAwake,
    kFixSpawnId, kFixTriggerId, kFixPortals, kFixDrawList, kFixErrorScreen, kFixLoadStuck,
    kFixLowGravity, kFixTriggerSweep, kFixErrorOverlay, kFixReticle,  // LOCAL (ETM): aim.cpp
    kFixAiCollide,  // LOCAL (ETM): ai_collision.cpp
     // LOCAL (ETM): fixes4.cpp
    kFixCount
};

void EtmFixHit(EtmFix id);
uint32_t EtmFixCount(EtmFix id);
