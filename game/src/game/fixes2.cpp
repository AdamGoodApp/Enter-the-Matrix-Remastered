// Second batch of fixes for the game's own bugs (default.xbe). Notes and switches: research\fixes.md (merge fixes2.md).
// Goes to game\src\game\fixes2.cpp, with the [[hook]] entries of game_hooks.toml added to config\game.toml.
// X86_FUNC replaces a whole function; the etm_* functions are mid-function hooks.
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "fixes_log.h"  // LOCAL (ETM): proof counters

X86_EXTERN_FUNC(__imp__sub_0017CFF0);
X86_EXTERN_FUNC(__imp__sub_00198940);
X86_EXTERN_FUNC(__imp__sub_001C3980);

namespace {

// on unless the variable is "0"
bool On(const char* name) {
    const char* v = std::getenv(name);
    return !v || std::strcmp(v, "0") != 0;
}

// off unless the variable is "1"
bool OptIn(const char* name) {
    const char* v = std::getenv(name);
    return v && std::strcmp(v, "1") == 0;
}

float Number(const char* name, float fallback) {
    const char* v = std::getenv(name);
    return v && *v ? float(std::atof(v)) : fallback;
}

float ReadFloat(uint32_t va) {
    float f;
    std::memcpy(&f, kernel::HostPtr(va), 4);
    return f;
}
uint8_t ReadByte(uint32_t va) { return *static_cast<const uint8_t*>(kernel::HostPtr(va)); }
void WriteByte(uint32_t va, uint8_t v) { *static_cast<uint8_t*>(kernel::HostPtr(va)) = v; }

uint32_t Deref(uint32_t va) { return va >= 0x10000 ? kernel::R32(va) : 0; }

// ---- car rescue (B2, C7) ----------------------------------------------------------------------------------------
// Physics body: linear velocity +0xB0, angular +0xC0, quaternion +0xD0, 4x4 matrix +0x110 (rows right, up, forward,
// position; y is up). Car wrapper: body +0x14, flags +0x3C (8 = vehicle, 0x40 = left the level box).

struct Pose {
    uint32_t step;
    uint32_t matrix[16], quat[4];
};

struct Car {
    uint32_t wrapper = 0, body = 0;
    uint32_t step = 0;
    std::deque<Pose> poses;  // one per half second of upright, untroubled driving
    bool deep = false, outside = false;  // seen during the current physics step
    uint32_t deep_start = 0, deep_last = 0, deep_steps = 0;
    float deep_x = 0, deep_z = 0;
    uint32_t outside_steps = 0, last_rescue = 0;
} car;

// the car the player sits in (driver or gunner), 0 when not in a driving level
uint32_t PlayerCar() {
    uint32_t level = kernel::R32(0x376FD0), game = kernel::R32(0x376EF0);
    if (!level || !game) return 0;
    uint32_t type = kernel::R32(level + 0xF8);
    if (type != 1 && type != 2) return 0;
    uint32_t seat = Deref(Deref(game + 0x3C) ? Deref(game + 0x3C) + 0x1A8 : 0);
    uint32_t wrapper = seat ? Deref(seat + 0x10) : 0;
    if (!wrapper || !(kernel::R32(wrapper + 0x3C) & 8) || !kernel::R32(wrapper + 0x14)) return 0;
    return wrapper;
}

bool Rescue(const char* why, uint32_t incident_start) {
    // a second rescue soon after the first: that pose led straight back, go further
    if (car.last_rescue && car.step - car.last_rescue < 300 && car.poses.size() > 1) car.poses.pop_back();
    // the newest pose at least 2 s older than the trouble
    while (car.poses.size() > 1 && car.poses.back().step + 60 > incident_start) car.poses.pop_back();
    if (car.poses.empty()) return false;
    const Pose& p = car.poses.back();
    for (int i = 0; i < 16; i++) kernel::W32(car.body + 0x110 + i * 4, p.matrix[i]);
    for (int i = 0; i < 4; i++) kernel::W32(car.body + 0xD0 + i * 4, p.quat[i]);
    for (uint32_t k = 0; k < 12; k += 4) {
        kernel::W32(car.body + 0xB0 + k, 0);
        kernel::W32(car.body + 0xC0 + k, 0);
    }
    LOGE("etm: car rescued (%s), back to where it was %.1f s ago", why, (car.step - p.step) / 30.0f);
    EtmFixHit(kFixCarRescue);
    car.last_rescue = car.step;
    car.deep_steps = car.outside_steps = 0;
    return true;
}

// after each 1/30 s physics step
void CarStep() {
    uint32_t wrapper = PlayerCar();
    uint32_t body = wrapper ? kernel::R32(wrapper + 0x14) : 0;
    if (wrapper != car.wrapper || body != car.body) {
        car = Car{};
        car.wrapper = wrapper;
        car.body = body;
        if (wrapper) LOGR("etm: car rescue watching %08X", wrapper);
        return;
    }
    if (!wrapper) return;
    car.step++;
    const bool deep = car.deep, outside = car.outside;
    car.deep = car.outside = false;
    const bool cutscene = kernel::R32(kernel::R32(0x376EF0) + 0x170) != 0;

    float x = ReadFloat(body + 0x140), y = ReadFloat(body + 0x144), z = ReadFloat(body + 0x148);
    float vx = ReadFloat(body + 0xB0), vy = ReadFloat(body + 0xB4), vz = ReadFloat(body + 0xB8);

    // inside a wall: deep contacts for 2 s, going nowhere
    if (deep) {
        if (!car.deep_steps || car.step - car.deep_last > 10) {
            car.deep_start = car.step;
            car.deep_steps = 0;
            car.deep_x = x;
            car.deep_z = z;
        }
        car.deep_steps++;
        car.deep_last = car.step;
    } else if (car.deep_steps && car.step - car.deep_last > 10) {
        car.deep_steps = 0;
    }

    // out of the level box: keep the body (0x19AEF3 drops the physics of flagged objects on the next step)
    if (outside && !cutscene && !car.poses.empty()) {
        kernel::W32(wrapper + 0x3C, kernel::R32(wrapper + 0x3C) & ~0x40u);
        car.outside_steps++;
    } else {
        car.outside_steps = 0;
    }

    if (!cutscene) {
        if (car.outside_steps >= 15 && Rescue("outside the world", car.step - car.outside_steps)) return;
        if (!car.poses.empty()) {
            float last_y;
            std::memcpy(&last_y, &car.poses.back().matrix[13], 4);
            if (vy < -15.0f && y < last_y - 60.0f && Rescue("fell out of the world", car.step)) return;
        }
        if (car.deep_steps >= 30 && car.step - car.deep_start >= 60) {
            float dx = x - car.deep_x, dz = z - car.deep_z;
            if (dx * dx + dz * dz < 16.0f && vx * vx + vz * vz < 16.0f && Rescue("stuck in a wall", car.deep_start))
                return;
        }
    }

    if (car.step % 15 || cutscene || outside || car.deep_steps || std::fabs(vy) > 2.0f) return;
    if (!(ReadFloat(body + 0x124) > 0.85f) || !std::isfinite(x + y + z)) return;  // upright, sane
    Pose p;
    p.step = car.step;
    for (int i = 0; i < 16; i++) p.matrix[i] = kernel::R32(body + 0x110 + i * 4);
    for (int i = 0; i < 4; i++) p.quat[i] = kernel::R32(body + 0xD0 + i * 4);
    car.poses.push_back(p);
    if (car.poses.size() > 32) car.poses.pop_front();
}

bool CarOn() {
    static const bool on = On("ETM_FIX_CARRESCUE");
    return on;
}

}  // namespace

// Physics world step, thiscall with one unused argument. +0x105 = paused. ETM_FIX_CARRESCUE=0
X86_FUNC(sub_00198940) {
    const bool paused = ReadByte(ctx.ecx + 0x105) != 0;
    __imp__sub_00198940(ctx, base);
    if (CarOn() && !paused) CarStep();
}

// 0x194E6C, car contact: [esp+0x10] = deepest contact (m), edi = the car. Over 0.5 the game keeps 10% of the speed.
void etm_car_contact(X86Context& ctx, uint8_t*) {
    if (CarOn() && ctx.edi == car.wrapper && ReadFloat(ctx.esp + 0x10) > 0.5f) {
        if (!car.deep) EtmFixHit(kFixCarDeep);
        car.deep = true;
    }
}

// 0x199259, car triangle query: esi = the car, which is outside the level box
void etm_car_outside(X86Context& ctx, uint8_t*) {
    if (CarOn() && ctx.esi == car.wrapper) car.outside = true;
}

// ---- fight camera (C11) -----------------------------------------------------------------------------------------
// Side selector, thiscall (reason). It sets the current side (+0x2FC) and the wanted side (+0x300) together, so the
// camera cuts across in one tick. Keep the current side and let the per tick mover (0x17FFFC) take it across; the
// hooks below slow that mover from 4.0 (instant) to ETM_FIGHTCAM_STEP. ETM_FIX_FIGHTCAM=0
namespace {
bool FightCamOn() {
    static const bool on = On("ETM_FIX_FIGHTCAM");
    return on;
}
float FightCamStep() {
    static const float step = Number("ETM_FIGHTCAM_STEP", 0.07f);  // of -1..1 per tick, about half a second
    return step;
}
}  // namespace

X86_FUNC(sub_0017CFF0) {
    const uint32_t camera = ctx.ecx, caller = kernel::R32(ctx.esp);
    if (!FightCamOn() || caller == 0x17F4EC) {  // the call at the start of a fight still snaps
        __imp__sub_0017CFF0(ctx, base);
        return;
    }
    const uint32_t side = kernel::R32(camera + 0x2FC);
    const uint8_t cut = ReadByte(camera + 0x338);
    __imp__sub_0017CFF0(ctx, base);
    if (kernel::R32(camera + 0x2FC) != side) {
        EtmFixHit(kFixFightCam);
        kernel::W32(camera + 0x2FC, side);
        WriteByte(camera + 0x338, cut);
    }
}

// 0x180028 fadd [esi+0x2FC]: ST0 = the step
void etm_fightcam_up(X86Context& ctx, uint8_t*) {
    if (FightCamOn()) X87_ST(0) = FightCamStep();
}

// 0x180062 fst [esi+0x2FC]: ST0 = side - step
void etm_fightcam_down(X86Context& ctx, uint8_t*) {
    if (FightCamOn()) X87_ST(0) = ReadFloat(ctx.esi + 0x2FC) - FightCamStep();
}

// ---- AI ---------------------------------------------------------------------------------------------------------

// 0x1A44F, C4: the AI presses Jump on every update while it touches a wall. Allow a quarter second of presses, then
// none for the rest of 2 s. esi = actor. True skips the press. ETM_FIX_AIJUMP=0
bool etm_ai_jump(X86Context& ctx, uint8_t*) {
    static const bool on = On("ETM_FIX_AIJUMP");
    if (!on) return false;
    using clock = std::chrono::steady_clock;
    static std::mutex lock;
    static std::map<uint32_t, clock::time_point> first;
    std::lock_guard<std::mutex> guard(lock);
    const auto now = clock::now();
    if (first.size() > 512) first.clear();
    auto [it, fresh] = first.try_emplace(ctx.esi, now);
    if (!fresh && now - it->second > std::chrono::seconds(2)) it->second = now;
    const bool skip = now - it->second > std::chrono::milliseconds(250);
    if (skip) EtmFixHit(kFixAiJump);
    return skip;
}

// 0x1B9FF0, C5, OFF by default (guards notice more easily): one failed look zeroes the time a guard has seen the
// target. Keep three quarters of it instead. ebp = the guard's sight list (entries of 8 from +0x30: target, flags,
// +6 seen time), edx = entry being written, [esp+0x24] / [esp+0x38] = count and copy of the last list.
// ETM_FIX_NOTICE=1
bool etm_notice_decay(X86Context& ctx, uint8_t*) {
    static const bool on = OptIn("ETM_FIX_NOTICE");
    if (!on) return false;
    const uint32_t entry = ctx.ebp + ctx.edx * 8 + 0x30, target = kernel::R32(entry);
    uint32_t count = kernel::R32(ctx.esp + 0x24);
    if (count > 20) count = 0;
    uint8_t seen = 0;
    for (uint32_t i = 0; i < count; i++)
        if (kernel::R32(ctx.esp + 0x38 + i * 8) == target) {
            seen = ReadByte(ctx.esp + 0x3E + i * 8);
            break;
        }
    WriteByte(entry + 6, uint8_t(seen * 3 / 4));
    EtmFixHit(kFixNotice);
    return true;  // past the zeroing
}

// 0x141D29, A8: a section unseen for 250 passes is put to sleep with its enemies. ebx = section, ebp = level.
// The awake list (+0x35C, count +0x354) holds 100, so near that the original limit applies.
// True keeps the section awake. ETM_FIX_FREEZE=0, ETM_SECTION_LIMIT (default 500)
bool etm_section_awake(X86Context& ctx, uint8_t*) {
    static const bool on = On("ETM_FIX_FREEZE");
    static const int limit = int(Number("ETM_SECTION_LIMIT", 500));
    const int unseen = int(kernel::R32(ctx.ebx + 8));
    const bool room = int(kernel::R32(ctx.ebp + 0x354)) < 80;
    const bool awake = unseen < (on && room ? limit : 250);
    if (awake && unseen >= 250) EtmFixHit(kFixSectionAwake);
    return awake;
}

// ---- fixed limits (E1, E4, E7) ----------------------------------------------------------------------------------

// 0x1C5E76, E1: ecx = [esp+0x28] = section id of a spawn, [eax+0x4C] = section count. A bad id is reported and then
// used anyway (negative ids pass unreported), pointing the actor outside the section array. Use the player's section.
// ETM_FIX_SPAWNID=0
void etm_spawn_section(X86Context& ctx, uint8_t*) {
    static const bool on = On("ETM_FIX_SPAWNID");
    const uint32_t count = kernel::R32(ctx.eax + 0x4C);
    if (!on || ctx.ecx < count) return;
    const uint32_t player = Deref(ctx.ebx + 0x3C);
    const uint32_t section = player ? Deref(player + 0x1B4) : 0;
    const uint32_t first = kernel::R32(kernel::R32(ctx.ebx + 0x34) + 0xA4);
    uint32_t id = section >= first ? (section - first) / 0xD0 : 0;
    if (id >= count) id = 0;
    LOGE("etm: spawn with bad section id %d (of %u), using %u", int(ctx.ecx), count, id);
    EtmFixHit(kFixSpawnId);
    ctx.ecx = id;
    kernel::W32(ctx.esp + 0x28, id);
}

// 0x1C3F16, E4: ecx = trigger callback number. The game checks only the upper bounds, so a negative number calls
// through memory before the table. True skips the call. ETM_FIX_TRIGGERID=0
bool etm_trigger_bad(X86Context& ctx, uint8_t*) {
    static const bool on = On("ETM_FIX_TRIGGERID");
    if (!on || int32_t(ctx.ecx) > 0) return false;
    EtmFixHit(kFixTriggerId);
    LOG_FIRST(8, "etm: trigger callback %d skipped", int(ctx.ecx));
    return true;
}

// 0x1415EC, E7: the portal walk found the list full (100), reports it and adds the section anyway. True skips the
// portal. ETM_FIX_PORTALS=0
bool etm_portals_full(X86Context&, uint8_t*) {
    static const bool on = On("ETM_FIX_PORTALS");
    if (on) EtmFixHit(kFixPortals);
    if (on) LOG_FIRST(8, "etm: too many portals, one skipped");
    return on;
}

// Draw list insert, cdecl (list, ...): list = count, max, ... The error appears only when count reaches max and the
// next insert writes past the array. Drop the item instead. ETM_FIX_DRAWLIST=0
X86_FUNC(sub_001C3980) {
    static const bool on = On("ETM_FIX_DRAWLIST");
    const uint32_t list = kernel::R32(ctx.esp + 4);
    if (on && int32_t(kernel::R32(list)) >= int32_t(kernel::R32(list + 4))) {
        EtmFixHit(kFixDrawList);
        LOG_FIRST(8, "etm: draw list full (%u), item dropped", kernel::R32(list + 4));
        ctx.esp += 4;
        return;
    }
    __imp__sub_001C3980(ctx, base);
}
