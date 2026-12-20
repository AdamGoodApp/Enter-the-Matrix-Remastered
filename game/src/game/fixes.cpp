// Fixes for the game's own bugs (default.xbe). Listed in research\fixes.md. Each is on unless its variable is "0".
// Whole functions are replaced with X86_FUNC; the etm_* functions are mid-function hooks named in config/game.toml.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "fixes_log.h"  // LOCAL (ETM): proof counters

X86_EXTERN_FUNC(__imp__sub_00134150);
X86_EXTERN_FUNC(__imp__sub_001332F0);
X86_EXTERN_FUNC(__imp__sub_001C8A70);
X86_EXTERN_FUNC(__imp__sub_001CE2F0);
X86_EXTERN_FUNC(__imp__sub_001D88A0);

namespace {

bool Enabled(const char* name) {
    const char* v = std::getenv(name);
    return !v || std::strcmp(v, "0") != 0;
}

float Number(const char* name, float fallback) {
    const char* v = std::getenv(name);
    return v && *v ? float(std::atof(v)) : fallback;
}

float ReadFloat(uint32_t va) {
    uint32_t v = kernel::R32(va);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

uint8_t ReadByte(uint32_t va) { return *static_cast<const uint8_t*>(kernel::HostPtr(va)); }

std::string GuestString(uint32_t va, size_t limit = 260) {
    if (va < 0x10000) return "(null)";
    std::string s;
    while (s.size() < limit) {
        char c = char(ReadByte(va++));
        if (!c) break;
        s += c;
    }
    return s;
}

// the game's printf arguments, read from the guest stack at args
std::string GuestFormat(uint32_t format, uint32_t args) {
    std::string f = GuestString(format, 512), out;
    for (size_t i = 0; i < f.size(); i++) {
        if (f[i] != '%') {
            out += f[i];
            continue;
        }
        size_t end = f.find_first_of("diouxXcspfFeEgG%", i + 1);
        if (end == std::string::npos) return out + f.substr(i);
        char type = f[end];
        std::string spec = f.substr(i, end - i + 1);
        i = end;
        if (type == '%') {
            out += '%';
            continue;
        }
        if (spec.find('*') != std::string::npos) return out + "(unformatted) " + spec;
        std::string bare;  // without length modifiers, every integer argument here is 32 bits
        for (char c : spec)
            if (c != 'l' && c != 'h') bare += c;
        char text[320];
        if (type == 's') {
            std::snprintf(text, sizeof(text), "%s", GuestString(kernel::R32(args)).c_str());
            args += 4;
        } else if (std::strchr("fFeEgG", type)) {
            uint64_t v = kernel::R32(args) | uint64_t(kernel::R32(args + 4)) << 32;
            double d;
            std::memcpy(&d, &v, 8);
            std::snprintf(text, sizeof(text), bare.c_str(), d);
            args += 8;
        } else {
            std::snprintf(text, sizeof(text), bare.c_str(), kernel::R32(args));
            args += 4;
        }
        out += text;
    }
    return out;
}

int g_cutscene_tries = 0;

// true: stop retrying this cutscene and let the caller get 0
bool CutsceneGiveUp(uint32_t name) {
    static const bool on = Enabled("ETM_FIX_LOADRETRY");
    static const int limit = int(Number("ETM_CUTSCENE_TRIES", 3));
    int tries = ++g_cutscene_tries;
    if (tries <= limit) LOGE("etm: cutscene \"%s\" failed to load, try %d", GuestString(name).c_str(), tries);
    if (!on || tries < limit) return false;
    LOGE("etm: giving up on cutscene \"%s\" after %d tries, the scene is skipped", GuestString(name).c_str(), tries);
    EtmFixHit(kFixCutsceneGiveUp);
    return true;
}

}  // namespace

// Corner (vertex) collision test, cdecl (ctx, from, to, radius, vertex, outNormal). A sphere that starts inside the
// corner gets the time it LEAVES as the hit, which cancels walking out: characters stick in walls. Report no hit, as
// the edge test does. ETM_FIX_CORNER=0
X86_FUNC(sub_00134150) {
    static const bool on = Enabled("ETM_FIX_CORNER");
    if (on) {
        uint32_t from = kernel::R32(ctx.esp + 8), vertex = kernel::R32(ctx.esp + 0x14);
        double radius = ReadFloat(ctx.esp + 0x10), distance2 = 0;
        for (uint32_t k = 0; k < 12; k += 4) {
            double d = double(ReadFloat(from + k)) - double(ReadFloat(vertex + k));
            distance2 += d * d;
        }
        if (distance2 <= radius * radius) {
            EtmFixHit(kFixCorner);
            kernel::W32(0x3763CC, kernel::R32(0x3763CC) + 1);  // the function's call counter
            ctx.eax = 0;
            ctx.esp += 4;
            return;
        }
    }
    __imp__sub_00134150(ctx, base);
}

// Developer error screen (printf style), which blocks until a button. Log the message, then show it as before.
// ETM_LOG_ERRORS=0
X86_FUNC(sub_001332F0) {
    static const bool on = Enabled("ETM_LOG_ERRORS");
    if (on) {
        std::string text = GuestFormat(kernel::R32(ctx.esp + 4), ctx.esp + 8);
        EtmFixHit(kFixErrorScreen);
        LOGE("etm: game error screen (from %08X): %s", kernel::R32(ctx.esp), text.c_str());
    }
    __imp__sub_001332F0(ctx, base);
}

// Pickup rule, cdecl (actor, pickup), al = allowed. With Unlimited Ammo the MP5 stays full, so the flashlight (an MP5
// pickup, id 0x1A) is refused. The actor state checks at the top of the original still apply. ETM_FIX_FLASHLIGHT=0
X86_FUNC(sub_001C8A70) {
    static const bool on = Enabled("ETM_FIX_FLASHLIGHT");
    uint32_t actor = kernel::R32(ctx.esp + 4), pickup = kernel::R32(ctx.esp + 8);
    __imp__sub_001C8A70(ctx, base);
    if (!on || (ctx.eax & 0xFF) || !actor || !pickup) return;
    if (!(ReadByte(kernel::R32(0x376EF0) + 0x1E4) & 1)) return;
    if (kernel::R32(kernel::R32(pickup + 0x154) + 0x20) != 0x1A) return;
    uint32_t body = kernel::R32(actor + 0x188);
    if (ReadByte(body + 0x340)) return;
    if (!(kernel::R32(body + 0x2C4) & 0x4000000) && !(ReadByte(kernel::R32(actor + 0x178) + 0x19C) & 4)) return;
    ctx.eax |= 1;
    EtmFixHit(kFixFlashlight);
    LOG_FIRST(8, "etm: flashlight pickup allowed with unlimited ammo");
}

// Cutscene load (name, buffer): counts the tries of one call, see the two hooks below
X86_FUNC(sub_001CE2F0) {
    int outer = g_cutscene_tries;
    g_cutscene_tries = 0;
    __imp__sub_001CE2F0(ctx, base);
    g_cutscene_tries = outer;
}

// Level loader (name, ...): returns 0 while still loading and also when it can never succeed, and level setup calls it
// until it works. It is not broken out of (the code after it needs the data); a load stuck for 30 s is named in the log.
// ETM_LOG_ERRORS=0
X86_FUNC(sub_001D88A0) {
    static const bool on = Enabled("ETM_LOG_ERRORS");
    uint32_t name_va = on ? kernel::R32(ctx.esp + 4) : 0;
    __imp__sub_001D88A0(ctx, base);
    if (!on) return;
    using clock = std::chrono::steady_clock;
    struct Wait {
        clock::time_point since, last, next;
        uint32_t calls;
    };
    static std::mutex lock;
    static std::map<std::string, Wait> waits;
    std::string name = GuestString(name_va);
    std::lock_guard<std::mutex> guard(lock);
    if (ctx.eax) {
        waits.erase(name);
        return;
    }
    auto now = clock::now();
    auto [it, fresh] = waits.try_emplace(name);
    Wait& w = it->second;
    // a gap means an earlier load was abandoned, this is a new one
    if (fresh || now - w.last > std::chrono::seconds(5)) w = {now, now, now + std::chrono::seconds(30), 0};
    w.last = now;
    w.calls++;
    if (now >= w.next) {
        EtmFixHit(kFixLoadStuck);
        LOGE("etm: still loading \"%s\" after %lld s (%u tries)", name.c_str(),
             static_cast<long long>(std::chrono::duration_cast<std::chrono::seconds>(now - w.since).count()), w.calls);
        w.next = now + std::chrono::seconds(30);
    }
}

// Mid-function hooks. Declared and exported by the generated headers, so the signatures must stay as they are.

// 0x1C4A59: the precise (per body part) hit test is only for first person views (3, 4). True takes the "precise" path
// in every view for the same shooters. Driving levels (types 1, 2) stay as they were. ETM_FIX_AIM=0
bool etm_precise_aim(X86Context&, uint8_t*) {
    static const bool on = Enabled("ETM_FIX_AIM");
    if (!on) return false;
    uint32_t level = kernel::R32(0x376FD0);
    uint32_t type = level ? kernel::R32(level + 0xF8) : 0;
    if (type == 1 || type == 2) return false;
    EtmFixHit(kFixAim);
    return true;
}

// 0x1B4FD8 fadd st0, st0: the driving partner aims for twice the road speed. True skips the doubling; ST0 is then
// scaled by ETM_PARTNER_SPEED (1.3, so timed chases stay possible). ETM_FIX_PARTNER=0
bool etm_partner_speed(X86Context& ctx, uint8_t*) {
    static const bool on = Enabled("ETM_FIX_PARTNER");
    static const float factor = Number("ETM_PARTNER_SPEED", 1.3f);
    if (!on) return false;
    X87_ST(0) *= factor;
    EtmFixHit(kFixPartner);
    return true;
}

// 0x1CE39D: the read gave no cutscene, about to try again for ever. edi = name, the busy flag is already clear.
bool etm_cutscene_retry(X86Context& ctx, uint8_t*) { return CutsceneGiveUp(ctx.edi); }

// 0x1CE3C5: the same retry on the path that reads into its own buffer (already freed here)
bool etm_cutscene_retry_own(X86Context& ctx, uint8_t*) { return CutsceneGiveUp(ctx.edi); }
