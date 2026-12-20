// LOCAL (ETM) 2026-12-18: finds a place for the camera that is clear of bodies (research\camera_characters.md).
// No game or host types in here, so research\camera_tools\replay.cpp runs the same code on recorded fights.
#pragma once
#include <algorithm>
#include <cmath>
#include <cstring>

namespace etm_resolve {

struct Cap {  // a limb: segment with a radius
    float a[3], b[3], r;
    bool own;  // the player's
};

// the limbs of the game's 30-bone human skeleton: parent joint, joint, radius in cm (clothes included)
struct Limb {
    int from, to;
    float r, past;  // past: how far the limb goes on beyond the joint
};
inline constexpr Limb kLimbs[] = {
    {0, 1, 14, 0},   {0, 3, 14, 0},   {0, 2, 16, 0},   {2, 6, 17, 0},   {6, 7, 17, 0},   {7, 12, 12, 0},
    {12, 15, 10, 0}, {12, 15, 12, 11},                                             // neck, head
    {1, 8, 11, 0},   {3, 9, 11, 0},   {8, 10, 9, 0},   {9, 13, 9, 0},   {10, 16, 7, 6}, {13, 18, 7, 6},  // legs
    {7, 11, 14, 0},  {7, 14, 14, 0},  {11, 17, 12, 0}, {14, 19, 12, 0},            // shoulders
    {17, 22, 9, 0},  {19, 23, 9, 0},  {22, 26, 8, 14}, {23, 27, 8, 14}};           // arms, hands
inline constexpr int kLimbCount = int(sizeof(kLimbs) / sizeof(kLimbs[0]));

// joints: world positions, at least 28. Returns how many were written (kLimbCount at most)
inline int Build(const float (*j)[3], bool own, Cap* out) {
    int n = 0;
    for (const Limb& l : kLimbs) {
        Cap& c = out[n++];
        float d[3], len = 0;
        for (int i = 0; i < 3; i++) d[i] = j[l.to][i] - j[l.from][i], len += d[i] * d[i];
        len = std::max(std::sqrt(len), 1e-3f);
        for (int i = 0; i < 3; i++) c.a[i] = j[l.from][i], c.b[i] = j[l.to][i] + d[i] / len * l.past;
        c.r = l.r;
        c.own = own;
    }
    return n;
}

struct Tune {
    float hard = 10.0f;    // the eye never ends closer than this to a body while a clear place exists (near corner ~1.2)
    float want = 26.0f;    // start moving away here, so that most moves are done before they have to be
    float keep = 32.0f;    // and only come back when this is clear
    float rate = 420.0f;   // cm/s the offset moves when it is not an emergency
    float back = 150.0f;   // cm/s on the way back
    float reach = 150.0f;  // longest offset
    int walls = 48;        // wall tests in a tick, so that the worst tick stays cheap
};

inline float SegDist(const float* p, const Cap& c) {
    float d[3], w[3], dd = 0, wd = 0;
    for (int i = 0; i < 3; i++) d[i] = c.b[i] - c.a[i], w[i] = p[i] - c.a[i], dd += d[i] * d[i], wd += w[i] * d[i];
    const float t = dd > 1e-6f ? std::clamp(wd / dd, 0.0f, 1.0f) : 0.0f;
    float s = 0;
    for (int i = 0; i < 3; i++) s += (w[i] - d[i] * t) * (w[i] - d[i] * t);
    return std::sqrt(s) - c.r;
}
inline float Clear(const float* p, const Cap* caps, int n) {
    float best = 1e9f;
    for (int i = 0; i < n; i++) best = std::min(best, SegDist(p, caps[i]));
    return best;
}

struct Frame {  // this tick's camera without bodies
    float eye[3], pivot[3];           // where walls left the camera; the player's head
    float right[3], up[3], fwd[3];    // the view's axes
    float tan_h = 1.0f, tan_v = 0.6f;
    float dt = 1 / 60.0f;
};

struct Result {
    float eye[3];
    float clear = 1e9f;  // to the bodies as the solver saw them
    int state = 0;       // 0 nothing near, 1 offset held or easing back, 2 moved away, 3 no clear place found
    int walls = 0;       // wall tests used
};

class Solver {
public:
    Tune t;
    float off[3] = {};  // right, up, forward of the view, cm

    void Reset() { off[0] = off[1] = off[2] = 0; }

    // wall(eye, strict) true: nothing solid between the player's head and eye, and room round it. strict: as much room
    // as the camera normally keeps; else only what the near plane needs (a player down in a corner leaves no more).
    template <class Wall>
    Result Solve(const Frame& f, const Cap* caps, int n, Wall&& wall) {
        Result r;
        const float len = Len(off);
        std::memcpy(r.eye, f.eye, sizeof(r.eye));
        const float base = Clear(f.eye, caps, n);
        r.clear = base;
        if (len < 0.5f && base >= t.want) {
            Reset();
            return r;
        }
        auto ok = [&](const float* o, float margin, float* clear) {
            float e[3];
            At(f, o, e);
            const float c = Clear(e, caps, n);
            if (clear) *clear = c;
            if (c < margin) return false;
            if (Len(o) < 0.5f) return true;
            r.walls++;
            return bool(wall(e, false));
        };
        auto take = [&](const float* o, int state, float c) {
            std::memcpy(off, o, sizeof(off));
            At(f, off, r.eye);
            r.state = state;
            r.clear = c;
            return r;
        };
        float c = 0;
        // 1. back towards no offset, if that stays well clear
        if (len > 0.0f) {
            float o[3];
            const float k = std::max(len - t.back * f.dt, 0.0f) / std::max(len, 1e-3f);
            for (int i = 0; i < 3; i++) o[i] = off[i] * k;
            if (ok(o, t.keep, &c)) return take(o, 1, c);
            if (ok(off, t.want, &c)) return take(off, 1, c);
        }
        // 2. the cheapest clear place: near where the offset is now, small, with the player still in the picture
        float target[3], tc = 0;
        bool found = false;
        for (bool strict : {true, false}) {
            for (float margin : {t.want + 3.0f, 0.5f * (t.want + t.hard), t.hard + 2.0f})
                if (!found && Search(f, caps, n, margin, strict, wall, r, target, tc)) found = true;
            if (found) break;
        }
        if (!found) {
            // nowhere clear: the least bad of staying and no offset; whoever is in the way is not drawn (2091C0 hook)
            float held = 0;
            const float zero[3] = {};
            if (len > 0.5f && ok(off, -1e9f, &held)) {
                if (held > base) return take(off, 3, held);
                float o[3];  // ease back, not a jump
                const float k = std::max(len - 2.0f * t.rate * f.dt, 0.0f) / len;
                for (int i = 0; i < 3; i++) o[i] = off[i] * k;
                if (ok(o, -1e9f, &held)) return take(o, 3, held);
            }
            return take(zero, 3, base);
        }
        // 3. go there at a limited speed while that is safe, at once when it is not
        float o[3], d[3], dl = 0;
        for (int i = 0; i < 3; i++) d[i] = target[i] - off[i], dl += d[i] * d[i];
        dl = std::sqrt(dl);
        float step = t.rate * f.dt;
        for (int tries = 0; tries < 4 && step < dl; tries++, step *= 2.0f) {
            for (int i = 0; i < 3; i++) o[i] = off[i] + d[i] * step / dl;
            if (ok(o, t.hard, &c)) return take(o, 2, c);
        }
        return take(target, 2, tc);
    }

private:
    static float Len(const float* v) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
    static void At(const Frame& f, const float* o, float* e) {
        for (int i = 0; i < 3; i++) e[i] = f.eye[i] + f.right[i] * o[0] + f.up[i] * o[1] + f.fwd[i] * o[2];
    }

    float Cost(const Frame& f, const float* o) const {
        float move = 0;
        for (int i = 0; i < 3; i++) move += (o[i] - off[i]) * (o[i] - off[i]);
        float cost = std::sqrt(move) + 0.5f * Len(o);
        // the player's chest stays inside the picture and in front of the camera
        float e[3], v[3] = {};
        At(f, o, e);
        for (int i = 0; i < 3; i++) {
            const float w = f.pivot[i] - (i == 1 ? 30.0f : 0.0f) - e[i];
            v[0] += w * f.right[i], v[1] += w * f.up[i], v[2] += w * f.fwd[i];
        }
        if (v[2] < 40.0f) cost += 200.0f + (40.0f - v[2]);
        else cost += 150.0f * std::max(std::fabs(v[0]) / (v[2] * f.tan_h) - 0.7f, 0.0f) +
                     150.0f * std::max(std::fabs(v[1]) / (v[2] * f.tan_v) - 0.8f, 0.0f) +
                     (std::fabs(v[0]) > v[2] * f.tan_h || std::fabs(v[1]) > v[2] * f.tan_v ? 60.0f : 0.0f);
        if (o[1] < 0) cost += -0.6f * o[1];  // down is the worst way out
        return cost;
    }

    template <class Wall>
    bool Search(const Frame& f, const Cap* caps, int n, float margin, bool strict, Wall&& wall, Result& r, float* out, float& clear) {
        struct Cand {
            float o[3], cost, clear;
        };
        constexpr int kDirs = 5 * 4 * 4;
        Cand best[kDirs * 2];  // the cheapest clear place in each direction, so that one wall does not use up the tests
        int nb = 0;
        static const float kLen[] = {6, 12, 20, 30, 42, 56, 72, 90, 110, 135};
        for (int x = -2; x <= 2; x++)
            for (int y = -1; y <= 2; y++)
                for (int z = -1; z <= 2; z++) {
                    if (!x && !y && !z) continue;
                    const float l = std::sqrt(float(x * x + y * y + z * z));
                    for (int from = 0; from < (Len(off) > 0.5f ? 2 : 1); from++) {  // from no offset, and from where it is
                        Cand c{{}, 1e9f, 0};
                        for (float k : kLen) {
                            float o[3] = {x / l * k, y / l * k, z / l * k}, e[3];
                            if (from)
                                for (int i = 0; i < 3; i++) o[i] += off[i];
                            if (Len(o) > t.reach) continue;
                            const float cost = Cost(f, o);
                            if (cost >= c.cost) continue;
                            At(f, o, e);
                            const float room = Clear(e, caps, n);
                            if (room >= margin) c = Cand{{o[0], o[1], o[2]}, cost, room};
                        }
                        if (c.cost < 1e9f) best[nb++] = c;
                    }
                }
        std::sort(best, best + nb, [](const Cand& a, const Cand& b) { return a.cost < b.cost; });
        const int tests = strict ? t.walls / 6 : t.walls / 3;  // strict gets at most half of them
        for (int k = 0; k < nb && k < tests && r.walls < t.walls; k++) {
            float e[3];
            At(f, best[k].o, e);
            r.walls++;
            if (!wall(e, strict)) continue;
            std::memcpy(out, best[k].o, sizeof(best[k].o));
            clear = best[k].clear;
            return true;
        }
        return false;
    }
};

}  // namespace etm_resolve
