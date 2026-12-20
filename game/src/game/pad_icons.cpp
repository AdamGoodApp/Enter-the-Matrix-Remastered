// LOCAL (ETM): PlayStation button icons when a PlayStation pad is in use (research\button_prompts.md, "Button icons").
// The HUD and menus draw the face buttons as 32x32 cells of the material "xbox_buttons" (frontend_XBOX.3d2_42,
// texture 0): select material 0x205560 (2D command 8), then sprite command 7 with u, v, w, h in texels; the
// command player calls D3DDevice_SetTexture(0, [material+0x3C]) (0x205D3C). Here, when that material is selected
// and the pad family is PlayStation, the four face-button cells of its texture are redrawn in guest memory with
// shapes made by this code (cross, circle, square, triangle on a dark disc; no artwork files), and the texture is
// marked dirty so the renderer uploads it again. Which cell is which button is found from the original colours
// (Xbox A green, B red, X blue, Y yellow). Back to an Xbox pad: the original bytes are put back.
// ETM_PAD_ICONS=0 switches it off. ETM_PAD_NAMES=ps5|ps4|xbox forces the family (as button_prompts.cpp).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "core/input.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "gpu/texture.h"
#include "kernel/kernel.h"

X86_EXTERN_FUNC(__imp__sub_00205560);
X86_EXTERN_FUNC(__imp__sub_001101D0);  // LOCAL (ETM) QA 2026-12-17

namespace {

constexpr uint32_t kCell = 32;  // cell size at level 0 (u, v, w, h of every draw site are multiples of 0x20)
enum Kind { kNone = -1, kCross, kCircle, kSquare, kTriangle };  // by Xbox face button A, B, X, Y
const char* const kKindName[] = {"A->cross", "B->circle", "X->square", "Y->triangle"};

bool IconsOn() {
    static const bool on = [] {
        const char* v = std::getenv("ETM_PAD_ICONS");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return on;
}

// PlayStation pad in use (2 = PS3/PS4, 3 = PS5); asked at most twice a second (input::Family takes the pad lock)
bool WantPlayStation() {
    static int family = 0;
    static auto asked = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    if (now - asked > std::chrono::milliseconds(500)) {
        asked = now;
        family = input::Family(0);
        if (const char* v = std::getenv("ETM_PAD_NAMES")) {
            if (!std::strcmp(v, "xbox")) family = 1;
            if (!std::strcmp(v, "ps4")) family = 2;
            if (!std::strcmp(v, "ps5")) family = 3;
            if (!std::strcmp(v, "switch")) family = 4;
        }
    }
    return family == 2 || family == 3;
}

// ---- pixels ----
struct Rgba {
    uint8_t r, g, b, a;
};

uint16_t To565(const Rgba& c) {
    return uint16_t(((c.r * 31 + 127) / 255) << 11 | ((c.g * 63 + 127) / 255) << 5 | ((c.b * 31 + 127) / 255));
}
Rgba From565(uint16_t v) {
    uint8_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return {uint8_t(r << 3 | r >> 2), uint8_t(g << 2 | g >> 4), uint8_t(b << 3 | b >> 2), 255};
}
int Dist(const Rgba& a, const Rgba& b) {
    int dr = a.r - b.r, dg = a.g - b.g, db = a.b - b.b;
    return dr * dr + dg * dg + db * db;
}
Rgba Mix(const Rgba& a, const Rgba& b, int wa, int wb) {
    int t = wa + wb;
    return {uint8_t((a.r * wa + b.r * wb) / t), uint8_t((a.g * wa + b.g * wb) / t), uint8_t((a.b * wa + b.b * wb) / t), 255};
}

// one DXT colour block: 4-colour mode, or (dxt1 only) 3-colour + transparent
void DecodeColour(const uint8_t* blk, bool dxt1, Rgba out[16]) {
    uint16_t c0 = uint16_t(blk[0] | blk[1] << 8), c1 = uint16_t(blk[2] | blk[3] << 8);
    uint32_t idx = uint32_t(blk[4] | blk[5] << 8 | blk[6] << 16 | uint32_t(blk[7]) << 24);
    Rgba p[4] = {From565(c0), From565(c1), {}, {}};
    if (!dxt1 || c0 > c1) {
        p[2] = Mix(p[0], p[1], 2, 1);
        p[3] = Mix(p[0], p[1], 1, 2);
    } else {
        p[2] = Mix(p[0], p[1], 1, 1);
        p[3] = {0, 0, 0, 0};
    }
    for (int i = 0; i < 16; i++) out[i] = p[(idx >> (2 * i)) & 3];
}

void EncodeColour(const Rgba in[16], bool dxt1, uint8_t* blk) {
    bool any_clear = false;
    int a = -1, b = -1, best = -1;
    for (int i = 0; i < 16; i++) {
        if (in[i].a < 128) { any_clear = true; continue; }
        for (int j = i; j < 16; j++) {
            if (in[j].a < 128) continue;
            int d = Dist(in[i], in[j]);
            if (d > best) best = d, a = i, b = j;
        }
    }
    const bool three = dxt1 && any_clear;  // only DXT1 has the transparent index
    uint16_t c0 = a < 0 ? 0 : To565(in[a]), c1 = b < 0 ? 0 : To565(in[b]);
    if (three ? c0 > c1 : c0 < c1) std::swap(c0, c1);
    Rgba p[4] = {From565(c0), From565(c1), {}, {}};
    const bool four = !three && c0 > c1;
    if (four) {
        p[2] = Mix(p[0], p[1], 2, 1);
        p[3] = Mix(p[0], p[1], 1, 2);
    } else {
        p[2] = Mix(p[0], p[1], 1, 1);
    }
    uint32_t idx = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t k = 0;
        if (three && in[i].a < 128) {
            k = 3;
        } else {
            int n = four ? 4 : 3, bd = 1 << 30;
            for (int j = 0; j < n; j++)
                if (int d = Dist(in[i], p[j]); d < bd) bd = d, k = uint32_t(j);
        }
        idx |= k << (2 * i);
    }
    blk[0] = uint8_t(c0), blk[1] = uint8_t(c0 >> 8), blk[2] = uint8_t(c1), blk[3] = uint8_t(c1 >> 8);
    for (int i = 0; i < 4; i++) blk[4 + i] = uint8_t(idx >> (8 * i));
}

void DecodeAlpha5(const uint8_t* blk, uint8_t out[16]) {
    uint8_t a0 = blk[0], a1 = blk[1], p[8] = {a0, a1};
    for (int k = 2; k < 8; k++)
        p[k] = a0 > a1 ? uint8_t(((8 - k) * a0 + (k - 1) * a1) / 7) : k < 6 ? uint8_t(((6 - k) * a0 + (k - 1) * a1) / 5) : k == 6 ? 0 : 255;
    uint64_t bits = 0;
    for (int i = 0; i < 6; i++) bits |= uint64_t(blk[2 + i]) << (8 * i);
    for (int i = 0; i < 16; i++) out[i] = p[(bits >> (3 * i)) & 7];
}

void EncodeAlpha5(const Rgba in[16], uint8_t* blk) {
    // a0 = 255, a1 = 0: index 0 opaque, 1 clear, 2..7 = (8-k)/7 steps between
    blk[0] = 255, blk[1] = 0;
    uint64_t bits = 0;
    for (int i = 0; i < 16; i++) {
        uint32_t best = 0;
        int bd = 1 << 30;
        for (uint32_t k = 0; k < 8; k++) {
            int v = k == 0 ? 255 : k == 1 ? 0 : (int(8 - k) * 255) / 7;
            if (int d = std::abs(v - in[i].a); d < bd) bd = d, best = k;
        }
        bits |= uint64_t(best) << (3 * i);
    }
    for (int i = 0; i < 6; i++) blk[2 + i] = uint8_t(bits >> (8 * i));
}

// ---- the texture ----
struct Layout {
    gpu::TextureDesc d;
    uint32_t bpp = 0;  // uncompressed: bytes per texel; compressed: bytes per 4x4 block
    bool compressed = false;
};

uint32_t Log2(uint32_t v) {
    uint32_t n = 0;
    while ((1u << n) < v) n++;
    return n;
}
// Xbox swizzle: x and y bits interleave from the lowest, an axis drops out once its size is used up
uint32_t Morton(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t r = 0, bit = 1, lx = Log2(w), ly = Log2(h);
    for (uint32_t i = 0; i < lx || i < ly; i++) {
        if (i < lx) { if (x >> i & 1) r |= bit; bit <<= 1; }
        if (i < ly) { if (y >> i & 1) r |= bit; bit <<= 1; }
    }
    return r;
}

bool Supported(uint32_t f) {
    switch (f) {
        case 0x02: case 0x10:  // A1R5G5B5
        case 0x04: case 0x1D:  // A4R4G4B4
        case 0x06: case 0x12:  // A8R8G8B8
        case 0x07: case 0x1E:  // X8R8G8B8
        case 0x0C: case 0x0E: case 0x0F:  // DXT1, DXT3, DXT5
            return true;
        default: return false;
    }
}

Rgba ReadTexel(uint32_t f, const uint8_t* p) {
    switch (f) {
        case 0x02: case 0x10: {
            uint16_t v = uint16_t(p[0] | p[1] << 8);
            auto e = [](uint32_t c) { return uint8_t(c << 3 | c >> 2); };
            return {e(v >> 10 & 31), e(v >> 5 & 31), e(v & 31), uint8_t(v & 0x8000 ? 255 : 0)};
        }
        case 0x04: case 0x1D: {
            uint16_t v = uint16_t(p[0] | p[1] << 8);
            return {uint8_t((v >> 8 & 15) * 17), uint8_t((v >> 4 & 15) * 17), uint8_t((v & 15) * 17), uint8_t((v >> 12) * 17)};
        }
        case 0x07: case 0x1E: return {p[2], p[1], p[0], 255};
        default: return {p[2], p[1], p[0], p[3]};
    }
}

void WriteTexel(uint32_t f, uint8_t* p, const Rgba& c) {
    switch (f) {
        case 0x02: case 0x10: {
            uint16_t v = uint16_t((c.a >= 128 ? 0x8000 : 0) | (c.r >> 3) << 10 | (c.g >> 3) << 5 | (c.b >> 3));
            p[0] = uint8_t(v), p[1] = uint8_t(v >> 8);
            break;
        }
        case 0x04: case 0x1D: {
            uint16_t v = uint16_t((c.a >> 4) << 12 | (c.r >> 4) << 8 | (c.g >> 4) << 4 | (c.b >> 4));
            p[0] = uint8_t(v), p[1] = uint8_t(v >> 8);
            break;
        }
        case 0x07: case 0x1E: p[0] = c.b, p[1] = c.g, p[2] = c.r, p[3] = 255; break;
        default: p[0] = c.b, p[1] = c.g, p[2] = c.r, p[3] = c.a; break;
    }
}

// a w x h rectangle of level `level` at texel (x0, y0) to or from rgba (rows of w); compressed: x0, y0, w, h multiples of 4
void Access(const Layout& L, uint32_t level, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h, std::vector<Rgba>& rgba,
            bool write) {
    const uint32_t lw = std::max(L.d.width >> level, 1u), lh = std::max(L.d.height >> level, 1u);
    uint8_t* base = static_cast<uint8_t*>(kernel::HostPtr(L.d.data)) + gpu::LevelOffset(L.d, level);
    const uint32_t f = L.d.format;
    if (!write) rgba.assign(size_t(w) * h, Rgba{});
    if (L.compressed) {
        const uint32_t bw = std::max(1u, (lw + 3) / 4);
        for (uint32_t by = y0 / 4; by < (y0 + h) / 4; by++)
            for (uint32_t bx = x0 / 4; bx < (x0 + w) / 4; bx++) {
                uint8_t* blk = base + (size_t(by) * bw + bx) * L.bpp;
                uint8_t* colour = f == 0x0C ? blk : blk + 8;
                Rgba px[16];
                if (write) {
                    for (int i = 0; i < 16; i++) px[i] = rgba[size_t(by * 4 + i / 4 - y0) * w + bx * 4 + i % 4 - x0];
                    EncodeColour(px, f == 0x0C, colour);
                    if (f == 0x0E)
                        for (int i = 0; i < 8; i++)
                            blk[i] = uint8_t((px[2 * i].a >> 4) | (px[2 * i + 1].a >> 4) << 4);
                    if (f == 0x0F) EncodeAlpha5(px, blk);
                } else {
                    DecodeColour(colour, f == 0x0C, px);
                    if (f == 0x0E)
                        for (int i = 0; i < 16; i++) px[i].a = uint8_t(((blk[i / 2] >> (4 * (i & 1))) & 15) * 17);
                    if (f == 0x0F) {
                        uint8_t a[16];
                        DecodeAlpha5(blk, a);
                        for (int i = 0; i < 16; i++) px[i].a = a[i];
                    }
                    for (int i = 0; i < 16; i++) rgba[size_t(by * 4 + i / 4 - y0) * w + bx * 4 + i % 4 - x0] = px[i];
                }
            }
        return;
    }
    for (uint32_t y = y0; y < y0 + h && y < lh; y++)
        for (uint32_t x = x0; x < x0 + w && x < lw; x++) {
            const size_t off = L.d.linear ? size_t(y) * L.d.pitch + size_t(x) * L.bpp : size_t(Morton(x, y, lw, lh)) * L.bpp;
            Rgba& c = rgba[size_t(y - y0) * w + (x - x0)];
            if (write) WriteTexel(f, base + off, c);
            else c = ReadTexel(f, base + off);
        }
}

// ---- the icons, drawn by code ----
float Segment(float px, float py, float ax, float ay, float bx, float by) {
    float dx = bx - ax, dy = by - ay;
    float t = std::clamp(((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
    float ex = px - ax - t * dx, ey = py - ay - t * dy;
    return std::sqrt(ex * ex + ey * ey);
}

// one sample, unit square: dark disc with a lighter rim, the symbol in its colour on top
Rgba Sample(Kind k, float x, float y) {
    const float cx = x - 0.5f, cy = y - 0.5f, r = std::sqrt(cx * cx + cy * cy);
    constexpr float kDisc = 0.47f, kRim = 0.045f, kStroke = 0.058f;  // stroke = half width
    float d = 1.0f;
    switch (k) {
        case kCross:
            d = std::min(Segment(x, y, 0.32f, 0.32f, 0.68f, 0.68f), Segment(x, y, 0.32f, 0.68f, 0.68f, 0.32f));
            break;
        case kCircle: d = std::fabs(r - 0.195f); break;
        case kSquare: d = std::fabs(std::max(std::fabs(cx), std::fabs(cy)) - 0.175f); break;
        case kTriangle:
            d = std::min({Segment(x, y, 0.5f, 0.28f, 0.29f, 0.65f), Segment(x, y, 0.29f, 0.65f, 0.71f, 0.65f),
                          Segment(x, y, 0.71f, 0.65f, 0.5f, 0.28f)});
            break;
        default: break;
    }
    // PlayStation-like symbol colours: blue cross, red circle, pink square, green triangle
    static const Rgba kSymbol[] = {{124, 178, 236, 255}, {242, 92, 92, 255}, {229, 139, 200, 255}, {63, 209, 176, 255}};
    if (d <= kStroke) return kSymbol[k];
    if (r <= kDisc - kRim) return {30, 30, 34, 255};
    if (r <= kDisc) return {120, 120, 128, 255};
    return {0, 0, 0, 0};
}

// a size x size cell, 4x4 samples per texel; colour unpremultiplied
void DrawIcon(Kind k, uint32_t size, std::vector<Rgba>& out) {
    out.assign(size_t(size) * size, Rgba{});
    for (uint32_t y = 0; y < size; y++)
        for (uint32_t x = 0; x < size; x++) {
            uint32_t r = 0, g = 0, b = 0, a = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    Rgba s = Sample(k, (x + (sx + 0.5f) / 4) / size, (y + (sy + 0.5f) / 4) / size);
                    r += s.r * s.a, g += s.g * s.a, b += s.b * s.a, a += s.a;
                }
            Rgba& o = out[size_t(y) * size + x];
            o.a = uint8_t(a / 16);
            if (a) o.r = uint8_t(r / a), o.g = uint8_t(g / a), o.b = uint8_t(b / a);
        }
}

// ---- state ----
struct Cell {
    uint32_t cx, cy;
    Kind kind;
};

struct Sheet {
    uint32_t mat = 0, tex = 0, data = 0;
    Layout L;
    bool usable = false;
    bool ps_shown = false;
    std::vector<uint8_t> original;  // all levels as loaded
    std::vector<Cell> cells;
    uint64_t expect = 0;  // hash of what the texture holds now (the original, or ours)
};
Sheet g_sheet;

uint64_t Hash(const uint8_t* p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

uint8_t* Bytes(const Sheet& s) { return static_cast<uint8_t*>(kernel::HostPtr(s.L.d.data)); }
size_t Total(const Sheet& s) { return gpu::TotalSize(s.L.d); }

// which cell shows which Xbox face button, by its mean colour
void Classify(Sheet& s) {
    s.cells.clear();
    const uint32_t gx = s.L.d.width / kCell, gy = s.L.d.height / kCell;
    float best[4] = {0, 0, 0, 0};
    Cell pick[4] = {};
    std::vector<Rgba> px;
    for (uint32_t cy = 0; cy < gy; cy++)
        for (uint32_t cx = 0; cx < gx; cx++) {
            Access(s.L, 0, cx * kCell, cy * kCell, kCell, kCell, px, false);
            double r = 0, g = 0, b = 0;
            uint32_t n = 0;
            for (const Rgba& c : px)
                if (c.a >= 128) r += c.r, g += c.g, b += c.b, n++;
            if (n < kCell * kCell / 8) continue;
            r /= n, g /= n, b /= n;
            const double mx = std::max({r, g, b}), mn = std::min({r, g, b}), sat = mx - mn;
            if (sat < 50 || mx < 70) continue;
            double hue;
            if (mx == r) hue = std::fmod(60 * (g - b) / sat + 360, 360);
            else if (mx == g) hue = 60 * (b - r) / sat + 120;
            else hue = 60 * (r - g) / sat + 240;
            Kind k = kNone;
            if (hue < 20 || hue >= 330) k = kCircle;         // B red
            else if (hue >= 38 && hue < 72) k = kTriangle;   // Y yellow
            else if (hue >= 80 && hue < 165) k = kCross;     // A green
            else if (hue >= 185 && hue < 260) k = kSquare;   // X blue
            if (k == kNone) continue;
            const float score = float(n * sat);
            LOGI("etm pad icons: cell (%u,%u) mean %.0f,%.0f,%.0f hue %.0f -> %s", cx * kCell, cy * kCell, r, g, b, hue,
                 kKindName[k]);
            if (score > best[k]) best[k] = score, pick[k] = {cx, cy, k};
        }
    for (int k = 0; k < 4; k++)
        if (best[k] > 0) {
            s.cells.push_back(pick[k]);
            LOGR("etm pad icons: %s at u %u v %u", kKindName[k], pick[k].cx * kCell, pick[k].cy * kCell);
        }
}

bool Load(Sheet& s, uint32_t mat, uint32_t tex) {
    s = Sheet{};
    s.mat = mat;
    s.tex = tex;
    if (!gpu::Describe(tex, s.L.d) || s.L.d.cube || s.L.d.depth != 1) return false;
    s.data = s.L.d.data;
    const uint32_t f = s.L.d.format;
    if (!Supported(f) || s.L.d.width < kCell || s.L.d.height < kCell) {
        LOGR("etm pad icons: xbox_buttons is format %02X %ux%u, not handled; icons stay Xbox", f, s.L.d.width,
             s.L.d.height);
        return false;
    }
    s.L.compressed = f == 0x0C || f == 0x0E || f == 0x0F;
    s.L.bpp = s.L.compressed ? (f == 0x0C ? 8 : 16) : gpu::Format(f).bits / 8;
    s.original.assign(Bytes(s), Bytes(s) + Total(s));
    s.expect = Hash(s.original.data(), s.original.size());
    LOGR("etm pad icons: xbox_buttons texture %08X data %08X format %02X %ux%u levels %u", tex, s.data, f,
         s.L.d.width, s.L.d.height, s.L.d.levels);
    Classify(s);
    s.usable = !s.cells.empty();
    return s.usable;
}

void ShowPlayStation(Sheet& s) {
    std::vector<Rgba> icon;
    for (const Cell& c : s.cells)
        for (uint32_t level = 0; level < s.L.d.levels; level++) {
            const uint32_t size = kCell >> level;
            if (size < (s.L.compressed ? 4u : 2u)) break;
            DrawIcon(c.kind, size, icon);
            Access(s.L, level, c.cx * size, c.cy * size, size, size, icon, true);
        }
    s.ps_shown = true;
    s.expect = Hash(Bytes(s), Total(s));
    gpu::MarkDirty(s.tex);
}

void ShowXbox(Sheet& s) {
    std::memcpy(Bytes(s), s.original.data(), s.original.size());
    s.ps_shown = false;
    s.expect = Hash(s.original.data(), s.original.size());
    gpu::MarkDirty(s.tex);
}

// LOCAL (ETM) QA 2026-12-17: the selected pointer is NOT the 0x6C named record (no name at +4: build55 dump showed
// 0x50-byte runtime records, size at +0x18/+0x1C, format at +0x20, texture at +0x3C). Find-by-name 0x1101D0 (cdecl
// bank, name) returns [bank+0xB4] + index*0x50: remember what it returns for "xbox_buttons" and match on that.
std::atomic<uint32_t> g_button_recs[8];
void RememberButtonSheet(uint32_t rec) {
    for (auto& r : g_button_recs) {
        uint32_t v = r.load();
        if (v == rec) return;
        if (!v && r.compare_exchange_strong(v, rec)) {
            LOGR("etm pad icons: \"xbox_buttons\" is record %08X", rec);
            return;
        }
    }
}
bool IsButtonSheet(uint32_t mat) {
    for (auto& r : g_button_recs)
        if (r.load() == mat) return true;
    return false;
}

void OnSelect(uint32_t mat) {
    // LOCAL (ETM) QA 2026-12-17: ETM_PAD_ICONS_LOG=1 dumps the first distinct selected records
    if (std::getenv("ETM_PAD_ICONS_LOG") && mat) {
        static std::vector<uint32_t> seen;
        if (seen.size() < 24 && std::find(seen.begin(), seen.end(), mat) == seen.end()) {
            seen.push_back(mat);
            std::string hex, txt;
            for (uint32_t o = 0; o < 0x70; o += 4) {
                char b[12];
                std::snprintf(b, sizeof(b), "%08X ", kernel::R32(mat + o));
                hex += b;
            }
            for (uint32_t o = 0; o < 0x70; o++) {
                const char c = kernel::G<char>(mat + o);
                txt += (c >= 32 && c < 127) ? c : '.';
            }
            LOGR("etm pad icons: material %08X: %s| %s", mat, hex.c_str(), txt.c_str());
        }
    }
    if (!mat || !IsButtonSheet(mat)) return;
    const uint32_t tex = kernel::R32(mat + 0x3C);  // the texture the command player binds (0x205D3C)
    if (!tex) return;
    Sheet& s = g_sheet;
    gpu::TextureDesc d;
    const bool described = gpu::Describe(tex, d);
    const bool same = s.mat == mat && s.tex == tex && described && d.data == s.data;
    // the memory is checked a few times a second, not on every select (the sheet is selected many times a frame)
    static auto checked = std::chrono::steady_clock::time_point{};
    const auto now = std::chrono::steady_clock::now();
    const bool check = now - checked > std::chrono::milliseconds(250);
    if (check) checked = now;
    if (!same) {
        // our icons still in the same memory under a new material or header: put the game's bytes back first,
        // or they would be taken for the original
        if (s.ps_shown && described && d.data == s.data && Hash(Bytes(s), Total(s)) == s.expect) ShowXbox(s);
        if (!Load(s, mat, tex)) return;
    } else if (!s.usable) {
        return;
    } else if (check && Hash(Bytes(s), Total(s)) != s.expect) {
        // the level loaded again into the same memory: the bytes are the game's again
        if (!Load(s, mat, tex)) return;
    }
    const bool ps = WantPlayStation();
    if (ps && !s.ps_shown) {
        ShowPlayStation(s);
        LOGR("etm pad icons: PlayStation icons on");
    } else if (!ps && s.ps_shown) {
        ShowXbox(s);
        LOGR("etm pad icons: Xbox icons back");
    }
}

}  // namespace

// select material for the 2D layer (command 8), cdecl (material*); called through [0x376754]
X86_FUNC(sub_00205560) {
    if (IconsOn()) OnSelect(kernel::R32(ctx.esp + 4));
    __imp__sub_00205560(ctx, base);
}

// LOCAL (ETM) QA 2026-12-17: find material by name, cdecl (bank*, name*) -> 0x50-byte record or 0; called through [0x376784]
X86_FUNC(sub_001101D0) {
    const uint32_t name = kernel::R32(ctx.esp + 8);
    __imp__sub_001101D0(ctx, base);
    if (IconsOn() && name && ctx.eax) {
        static const char kName[] = "xbox_buttons";
        const char* p = static_cast<const char*>(kernel::HostPtr(name));
        if (std::memcmp(p, kName, sizeof(kName)) == 0) RememberButtonSheet(ctx.eax);
    }
}
