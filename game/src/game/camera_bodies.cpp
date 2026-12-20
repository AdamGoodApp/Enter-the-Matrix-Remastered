// LOCAL (ETM) 2026-12-18: the real animated bodies, for the camera (research\camera_characters.md).
// Read from the x86: the draw pass 0x1C7E10 goes through the actors; 0x1C79E0 works out an actor's pose for this frame
// (0x18A0C0 -> 0x189140) into actor+0x18C, one 4x4 a bone in WORLD space (translation +0x30), and then calls the draw
// callback [0x376650] = 0x2091C0(actor). These are SKIN matrices (bind pose -> world): the joint itself is the model's
// bind position of that bone ([character+0x2C0]+0x20, 3 floats each) times the matrix. Bones: character+0x2F0 of them;
// the first 30 are the same human skeleton for everyone (parents at [character+0x38C]+0x14+0x7C*i+0x74), the rest coats
// and hair. So at 0x2091C0 the pose is exactly what is about to be drawn, and the view (0x376C44) is already final.
// The camera keeps clear of these bodies (camera_resolve.h, called from camera.cpp). When it finds no clear place the
// body the eye is in is left out of the picture here, with this frame's pose and this frame's eye, shadow kept.
// On unless ETM_CAMERA_BODIES=0. ETM_CAMERA_TRACE=file writes every frame's camera and bones (binary, read by research\camera_tools).
// Hooks: 0x1C7E10 (draw pass), 0x2091C0 (draw an actor: model, reflection, shadow), 0x2074B0 (its model).
#include "camera_bodies.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

X86_EXTERN_FUNC(__imp__sub_001C7E10);
X86_EXTERN_FUNC(__imp__sub_002091C0);
X86_EXTERN_FUNC(__imp__sub_002074B0);

EtmCameraTick etm_camera_tick;

namespace {

constexpr uint32_t kWorld = 0x376EF0, kView = 0x376C44;

float F(uint32_t va) {
    float f;
    std::memcpy(&f, kernel::HostPtr(va), 4);
    return f;
}

FILE* Trace() {
    static FILE* f = [] {
        const char* v = std::getenv("ETM_CAMERA_TRACE");
        FILE* h = v && *v ? std::fopen(v, "wb") : nullptr;
        if (h) std::setvbuf(h, nullptr, _IOFBF, 1 << 20);
        return h;
    }();
    return f;
}

std::vector<uint8_t> g_frame;
uint32_t g_actors = 0;
void Put(const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    g_frame.insert(g_frame.end(), b, b + n);
}

// the eye the view matrix is built from: -(translation * rows transposed)
void ViewEye(float* eye) {
    for (int i = 0; i < 3; i++)
        eye[i] = -(F(kView + 0x30) * F(kView + 0x10 * i) + F(kView + 0x34) * F(kView + 0x10 * i + 4) +
                   F(kView + 0x38) * F(kView + 0x10 * i + 8));
}

// world position of joint i
void Joint(uint32_t bind, uint32_t pose, uint32_t i, float* out) {
    const float b[3] = {F(bind + i * 12), F(bind + i * 12 + 4), F(bind + i * 12 + 8)};
    const uint32_t m = pose + i * 0x40;
    for (int c = 0; c < 3; c++)
        out[c] = b[0] * F(m + 4 * c) + b[1] * F(m + 0x10 + 4 * c) + b[2] * F(m + 0x20 + 4 * c) + F(m + 0x30 + 4 * c);
}

void TraceActor(uint32_t actor, uint32_t hidden) {
    const uint32_t character = kernel::R32(actor + 0x188), pose = kernel::R32(actor + 0x18C);
    if (character < 0x10000 || pose < 0x10000) return;
    const uint32_t skeleton = kernel::R32(character + 0x38C), bones = kernel::R32(character + 0x2F0);
    if (skeleton < 0x10000 || bones == 0 || bones > 128) return;
    const uint32_t model = kernel::R32(character + 0x2C0), bind = model >= 0x10000 ? kernel::R32(model + 0x20) : 0;
    if (bind < 0x10000) return;
    const uint32_t world = kernel::R32(kWorld);
    const uint32_t head[7] = {actor, skeleton, bones, kernel::R32(skeleton + 4), world && kernel::R32(world + 0x3C) == actor,
                              kernel::R32(actor + 0x388), hidden};
    Put(head, sizeof(head));
    for (uint32_t i = 0; i < bones; i++) {
        float j[3];
        Joint(bind, pose, i, j);
        Put(j, sizeof(j));
    }
    g_actors++;
}

// the last drawn pose of each person
struct Pose {
    uint32_t actor = 0, pass = 0;  // pass: draw pass number it was seen in
    bool player = false, led = false;
    float now[30][3], before[30][3];
} g_poses[32];
uint32_t g_pass = 0;

const Pose* Remember(uint32_t actor) {
    const uint32_t character = kernel::R32(actor + 0x188), pose = kernel::R32(actor + 0x18C);
    if (character < 0x10000 || pose < 0x10000 || kernel::R32(actor + 0x388)) return nullptr;
    const uint32_t bones = kernel::R32(character + 0x2F0), model = kernel::R32(character + 0x2C0);
    const uint32_t bind = model >= 0x10000 ? kernel::R32(model + 0x20) : 0;
    if (bones < 28 || bones > 128 || bind < 0x10000) return nullptr;
    Pose* slot = nullptr;
    for (Pose& p : g_poses) {
        if (p.actor == actor) {
            slot = &p;
            break;
        }
        if (!slot || p.pass < slot->pass) slot = &p;
    }
    if (slot->actor != actor) slot->pass = 0;
    const bool next = slot->actor == actor && slot->pass + 1 == g_pass;
    if (next) std::memcpy(slot->before, slot->now, sizeof(slot->now));
    for (uint32_t i = 0; i < 30; i++) Joint(bind, pose, std::min(i, bones - 1), slot->now[i]);
    slot->led = next;
    slot->actor = actor;
    slot->pass = g_pass;
    const uint32_t world = kernel::R32(kWorld);
    slot->player = world && kernel::R32(world + 0x3C) == actor;
    return slot;
}

uint32_t g_left_out = 0;   // the actor being drawn now, when the eye is inside it
uint32_t g_left_count = 0;

bool OnFoot() {
    const uint32_t world = kernel::R32(kWorld), level = kernel::R32(0x376FD0);
    return world && level && !kernel::R32(level + 0xF8) && !kernel::R32(world + 0x170);
}

}  // namespace

bool EtmCameraTracing() { return Trace() != nullptr; }

bool EtmCameraBodiesOn() {
    static const bool on = [] {
        const char* v = std::getenv("ETM_CAMERA_BODIES");
        return !v || !*v || std::strcmp(v, "0") != 0;
    }();
    return on;
}

int EtmBodyCaps(const float* near_to, etm_resolve::Cap* out, int max) {
    int n = 0;
    for (const Pose& p : g_poses) {
        if (!p.actor || p.pass != g_pass || n + etm_resolve::kLimbCount > max) continue;
        if (std::fabs(p.now[7][0] - near_to[0]) + std::fabs(p.now[7][1] - near_to[1]) + std::fabs(p.now[7][2] - near_to[2]) > 900.0f) continue;
        float led[30][3];
        for (int i = 0; i < 30; i++)
            for (int c = 0; c < 3; c++) {
                const float d = p.led ? p.now[i][c] - p.before[i][c] : 0.0f;
                led[i][c] = p.now[i][c] + (std::fabs(d) < 60.0f ? d : 0.0f);  // more: a cut or the world's origin moved
            }
        n += etm_resolve::Build(led, p.player, out + n);
    }
    return n;
}

void EtmTraceHidden(uint32_t actor) {
    if (EtmCameraBodiesOn()) Remember(actor);
    if (Trace()) TraceActor(actor, 1);
}

// draw pass, cdecl (char)
X86_FUNC(sub_001C7E10) {
    const uint32_t pass = kernel::R32(ctx.esp + 4) & 0xFF;
    g_pass++;
    if (!Trace()) {
        __imp__sub_001C7E10(ctx, base);
        return;
    }
    g_frame.clear();
    g_actors = 0;
    __imp__sub_001C7E10(ctx, base);
    static uint32_t number = 0;
    const uint32_t world = kernel::R32(kWorld), level = kernel::R32(0x376FD0);
    struct {
        uint32_t magic = 0x4D414332, size, number, pass, actors, cutscene, level_type, paused;
        double ms;
        float eye[3], near_z, half_h, half_v, view[16];
        EtmCameraTick tick;
    } h;
    h.size = uint32_t(g_frame.size());
    h.number = ++number;
    h.pass = pass;
    h.actors = g_actors;
    h.cutscene = world ? kernel::R32(world + 0x170) : 0;
    h.level_type = level ? kernel::R32(level + 0xF8) : 99;
    h.paused = kernel::R32(0x37649C);
    h.ms = std::chrono::duration<double, std::milli>(std::chrono::system_clock::now().time_since_epoch()).count();
    ViewEye(h.eye);
    h.near_z = F(0x387434);
    h.half_h = F(0x376A44);
    h.half_v = F(0x376A48);
    std::memcpy(h.view, kernel::HostPtr(kView), 64);
    h.tick = etm_camera_tick;
    std::fwrite(&h, sizeof(h), 1, Trace());
    std::fwrite(g_frame.data(), 1, g_frame.size(), Trace());
    if (number % 60 == 0) std::fflush(Trace());
}

// draw one actor, cdecl (actor, ...): its pose is this frame's
X86_FUNC(sub_002091C0) {
    const uint32_t actor = kernel::R32(ctx.esp + 4);
    bool inside = false;
    if (EtmCameraBodiesOn() && OnFoot()) {
        static uint32_t last_left = 0, last_pass = 0;
        if (const Pose* p = Remember(actor)) {
            const uint32_t mode = etm_camera_tick.mode;
            if (mode == 1 || mode == 2) {
                float eye[3];
                ViewEye(eye);
                etm_resolve::Cap caps[etm_resolve::kLimbCount];
                const float c = etm_resolve::Clear(eye, caps, etm_resolve::Build(p->now, p->player, caps));
                inside = c < (last_left == actor && g_pass - last_pass < 3 ? 9.0f : 3.0f);
                if (inside) {
                    last_left = actor, last_pass = g_pass;
                    etm_camera_tick.flags |= p->player ? 4 : 2;
                    static const bool log = std::getenv("ETM_CAMERA_LOG") != nullptr;
                    if (log && (++g_left_count <= 20 || g_left_count % 60 == 0))
                        LOGR("etm camera bodies: %s not drawn, eye %.1f from the skin (%u frames so far)", p->player ? "player" : "character", c, g_left_count);
                }
            }
        } else if (last_left && g_pass - last_pass < 2) {  // what he wears or holds goes with him
            const uint32_t world = kernel::R32(kWorld);
            inside = kernel::R32(actor + 0x388) == last_left ||
                     (kernel::R32(world + 0x3C) == last_left && kernel::R32(last_left + 0x3C4) == actor);
        }
    }
    if (Trace()) TraceActor(actor, inside ? 2 : 0);
    g_left_out = inside ? actor : 0;
    __imp__sub_002091C0(ctx, base);
    g_left_out = 0;
}

// an actor's model, cdecl (actor, reflected, ...)
X86_FUNC(sub_002074B0) {
    if (g_left_out && kernel::R32(ctx.esp + 4) == g_left_out && !kernel::R32(ctx.esp + 8)) return (void)(ctx.esp += 4);
    __imp__sub_002074B0(ctx, base);
}
