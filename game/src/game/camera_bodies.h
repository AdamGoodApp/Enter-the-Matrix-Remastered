// LOCAL (ETM) 2026-12-18: the real animated bodies, for the camera (research\camera_characters.md).
#pragma once
#include <cstdint>

#include "camera_resolve.h"

struct EtmCameraTick {  // what the camera update did this tick, written by camera.cpp
    uint32_t mode = 0, prev = 0, path = 0;  // path: 0 the game's own result, 1 our collision, 2 ours then bodies
    float blend = 1, weight = 0;
    float raw[3] = {}, own[3] = {}, walls[3] = {}, final[3] = {};  // before walls, the game's, our walls, committed
    uint32_t flags = 0;
};
extern EtmCameraTick etm_camera_tick;
void EtmTraceHidden(uint32_t actor);  // an actor the camera hides this frame: its pose is up to date, for the trace only

bool EtmCameraBodiesOn();  // ETM_CAMERA_BODIES, the solver and the same-frame hiding
// limbs of everyone near a point as they will probably be drawn this frame (last drawn pose led by one tick)
int EtmBodyCaps(const float* near_to, etm_resolve::Cap* out, int max);
bool EtmCameraTracing();  // ETM_CAMERA_TRACE is set
