// True ultrawide (research\ultrawide.md). Goes to game\src\game\ultrawide.cpp. NOT BUILT OR RUN YET.
// 3D: the engine's own pixel aspect [0x376578] / [0x37657C] is set for the window's shape, so it is Hor+.
// HUD: 2D positions and widths are squeezed back to their 16:9 shape and anchored left, centre or right.
// Movies, cutscenes, menus without a 3D view: the frame is presented 16:9 (ultrawide_present.patch).
#define NOMINMAX  // LOCAL (ETM): the min/max macros break x86_ops.h
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "app/app.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"

// in game_info.cpp's option table
bool etm_ultrawide = true;             // false: the old 16:9 with bars
bool etm_ultrawide_cutscenes = false;  // true: in-engine cutscenes fill the screen too
bool etm_movie_fill = true;            // LOCAL (ETM): films keep their shape; the side bars get a dimmed, zoomed copy instead of black
bool etm_film_full = true;             // LOCAL (ETM): story films lose their black bars and fill the window (Film below)
uint32_t etm_hud_span = 100;           // 0: HUD stays in the centre 16:9, 100: out to 21:9 edges, ~290: 32:9 edges

X86_EXTERN_FUNC(__imp__sub_00177D00);
X86_EXTERN_FUNC(__imp__sub_00178500);
X86_EXTERN_FUNC(__imp__sub_001BFEC0);
X86_EXTERN_FUNC(__imp__sub_0022A710);
X86_EXTERN_FUNC(__imp__sub_0022A160);
X86_EXTERN_FUNC(__imp__sub_00110DE0);
X86_EXTERN_FUNC(__imp__sub_001117F0);
X86_EXTERN_FUNC(__imp__sub_0010FFF0);
X86_EXTERN_FUNC(__imp__sub_0010FE00);
X86_EXTERN_FUNC(__imp__sub_00111530);
X86_EXTERN_FUNC(__imp__sub_00110E80);
X86_EXTERN_FUNC(__imp__sub_0014ED50);

namespace {

constexpr float k169 = 16.0f / 9.0f, k219 = 43.0f / 18.0f;
constexpr float kGameWide = 1.777f;  // the game's own constant at 0x32E6AC
constexpr float kGlyphFine = 32.0f;  // LOCAL (ETM): a letter's x and width are stored in 1/32 units
constexpr uint32_t kCamera = 0x376A04, kAspectX = 0x376578, kAspectInv = 0x37657C, kWide = 0x376FDC;

std::atomic<uint64_t> g_view_frame{0}, g_movie_frame{0};

// how a 2D element moves. Centre is the default for everything not listed
enum class Anchor { Centre, Zone, Right, Self, Full };
thread_local Anchor t_anchor = Anchor::Centre;
thread_local bool t_in_quad = false;
// LOCAL (ETM) 2026-12-18: a line of text, a text box or a panel moves as one piece: x' = to + (x - group) * k for every
// letter and quad in it. Judged piece by piece (Zone), its parts went to different sides and the text left its box.
struct Unit {
    bool on = false;
    float group = 0, to = 0, k = 1;
};
thread_local Unit t_unit;

uint8_t Byte(uint32_t va) { return *reinterpret_cast<const uint8_t*>(kernel::HostPtr(va)); }
float ReadF(uint32_t va) {
    uint32_t u = kernel::R32(va);
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}
void WriteF(uint32_t va, float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    kernel::W32(va, u);
}

float WindowAspect() {
#if defined(_WIN32)
    RECT r{};
    if (!GetClientRect(static_cast<HWND>(app::Window()), &r) || r.bottom <= 0) return k169;
    return float(r.right) / float(r.bottom);
#else
    const app::Rect r = app::PresentRect();  // the game's part of the screen (a Duo's upper half when split)
    if (!r.height) return k169;
    return float(r.width) / float(r.height);
#endif
}

bool Enabled() {
    const char* v = std::getenv("ETM_ULTRAWIDE");
    return etm_ultrawide && (!v || std::strcmp(v, "0") != 0);
}

bool InCutscene() {
    uint32_t game = kernel::R32(0x376EF0);
    return game && kernel::R32(game + 0x170);
}

bool Recent(const std::atomic<uint64_t>& at) {
    uint64_t seen = at.load(std::memory_order_relaxed);
    return seen && app::g_frames_presented.load(std::memory_order_relaxed) + 1 - seen <= 3;
}
void Mark(std::atomic<uint64_t>& at) { at.store(app::g_frames_presented.load(std::memory_order_relaxed) + 1); }

// the aspect the current picture is made for
float Shape() {
    float a = WindowAspect();
    if (!Enabled() || a < 1.80f || !kernel::R32(kWide)) return k169;
    if (Recent(g_movie_frame) || !Recent(g_view_frame)) return k169;
    if (!etm_ultrawide_cutscenes && InCutscene()) return k169;
    return a;
}

void ApplyAspect() {
    uint32_t w = kernel::R32(0x37655C), h = kernel::R32(0x376560);
    if (!w || !h || !kernel::R32(kWide)) return;  // 4:3 keeps the game's own value
    float a = WindowAspect();
    bool wide = Enabled() && a >= 1.80f && (etm_ultrawide_cutscenes || !InCutscene());
    float pa = (wide ? a : kGameWide) / (float(w) / float(h));
    WriteF(kAspectX, pa);
    WriteF(kAspectInv, 1.0f / pa);
}

// LOCAL (ETM): the move for a whole piece that spans lo..hi
Unit UnitFor(float lo, float hi) {
    Unit u;
    const float a = Shape();
    if (a <= k169 + 0.01f || t_anchor == Anchor::Full) return u;
    const float centre = (lo + hi) * 0.5f;
    u.on = true;
    u.k = k169 / a;
    if (t_anchor == Anchor::Self) {
        u.group = u.to = centre;
        return u;
    }
    u.group = t_anchor == Anchor::Right ? 640.0f : 320.0f;
    if (t_anchor == Anchor::Zone) u.group = centre < 213.0f ? 0.0f : centre > 427.0f ? 640.0f : 320.0f;
    const float reach = std::min(a, k169 + std::min(etm_hud_span, 400u) / 100.0f * (k219 - k169));
    u.to = 320.0f + (u.group - 320.0f) * (reach / a);
    return u;
}

// LOCAL (ETM): the panel drawn last, so that the text on it goes where it went
struct Panel {
    uint64_t frame = 0;
    float x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    Unit unit;
};
thread_local Panel t_panel;

Unit UnitForText(float lo, float hi, float y) {
    if (t_anchor == Anchor::Zone && t_panel.unit.on && app::g_frames_presented.load(std::memory_order_relaxed) - t_panel.frame <= 1 &&
        lo >= t_panel.x0 - 8 && lo < t_panel.x1 && y >= t_panel.y0 - 8 && y < t_panel.y1)
        return t_panel.unit;
    return UnitFor(lo, hi);
}

struct UnitScope {
    Unit before;
    explicit UnitScope(const Unit& u) : before(t_unit) { if (!t_unit.on) t_unit = u; }
    ~UnitScope() { t_unit = before; }
};

// x and width in the game's 640 x 448 2D space
void Remap(float& x, float& width) {
    if (t_unit.on) {  // LOCAL (ETM): part of a piece
        x = t_unit.to + (x - t_unit.group) * t_unit.k;
        width *= t_unit.k;
        return;
    }
    float a = Shape();
    if (a <= k169 + 0.01f || t_anchor == Anchor::Full) return;
    if (x <= 4.0f && x + width >= 636.0f) return;  // fades and backdrops stay full screen
    const float k = k169 / a;
    const float centre = x + width * 0.5f;
    if (t_anchor == Anchor::Self) {  // placed from the 3D view: only its width shrinks
        x = centre - width * k * 0.5f;
        width *= k;
        return;
    }
    float group = t_anchor == Anchor::Right ? 640.0f : 320.0f;
    if (t_anchor == Anchor::Zone) group = centre < 213.0f ? 0.0f : centre > 427.0f ? 640.0f : 320.0f;
    float reach = std::min(a, k169 + std::min(etm_hud_span, 400u) / 100.0f * (k219 - k169));
    float to = 320.0f + (group - 320.0f) * (reach / a);
    x = to + (x - group) * k;
    width *= k;
}

struct Scope {
    Anchor before;
    explicit Scope(Anchor a) : before(t_anchor) { t_anchor = a; }
    ~Scope() { t_anchor = before; }
};

// LOCAL (ETM) 2026-12-18: the story films. A .vid frame is 16:9 (960 x 544) with the film's 2.39 picture between black
// bars. The game draws it as if the frame were 4:3, with a second pair of bars, and that was stretched to 16:9. Here only
// the picture is shown, in its own shape, or over the whole window where the window is nearly that shape (21:9).
// The inner bars are read from the decoded brightness plane of every frame. What is shown starts at the usual picture
// and only ever grows within a film, so a dark scene does not change its size.
constexpr float kFilmTop = 0.131f, kFilmBottom = 0.869f;  // share of the film frame (measured)
constexpr float kFilmInset = 0.003f;                      // the soft edge of the picture
struct Film {
    std::atomic<float> top{0}, bottom{1};  // share of the film frame's height that is shown
    std::atomic<float> drawn{0.75f};       // share of the screen's height the game gives the film frame
    std::atomic<bool> bars{false};
    uint32_t width = 0, height = 0, file = 0;
    uint64_t frame = 0;
    float seen_top = 1, seen_bottom = 0;
} g_film;

// w, h, stride (16 bit), +8 the brightness plane, 16 = black
void ReadFilm(uint32_t picture) {
    if (!picture) return;
    const uint32_t w = kernel::R16(picture), h = kernel::R16(picture + 2), stride = kernel::R16(picture + 4), y = kernel::R32(picture + 8);
    Film& f = g_film;
    const uint64_t now = app::g_frames_presented.load(std::memory_order_relaxed);
    // A new film: another size or file, or a pause since the last one. The New Game film follows the menu's film with no
    // pause at all, so the pause alone is not enough (build 83 left that one with its bars).
    const uint32_t pump = kernel::R32(0x3873D0), file = pump ? kernel::R32(pump) : 0;
    if (f.width != w || f.height != h || f.file != file || now - f.frame > 10) {
        f.width = w;
        f.height = h;
        f.file = file;
        f.top = kFilmTop;
        f.bottom = kFilmBottom;
        f.drawn = 4.0f / 3.0f * float(h) / float(std::max(w, 1u));
        f.bars = w * 10 >= h * 17;  // the menu and logo films are 640 x 448 and have no bars
        f.seen_top = 1;
        f.seen_bottom = 0;
        LOGR("etm: film %ux%u stride %u, bars %d", w, h, stride, int(f.bars));
    }
    f.frame = now;
    if (!f.bars || !y || w < 64 || h < 64 || stride < w) return;
    const uint8_t* plane = kernel::HostPtr(y) ? reinterpret_cast<const uint8_t*>(kernel::HostPtr(y)) : nullptr;
    if (!plane) return;
    auto lit = [&](uint32_t row) {
        uint32_t n = 0;
        for (uint32_t x = 8; x + 8 < w; x += 4) n += plane[size_t(row) * stride + x] > 40;
        return n > w / 160;
    };
    uint32_t first = 0, last = h;
    while (first < h / 2 && !lit(first)) first++;
    while (last > h / 2 && !lit(last - 1)) last--;
    if (first >= h / 2 || last <= h / 2) return;  // a dark frame says nothing
    const float top = float(first) / h, bottom = float(last) / h;
    if (top < f.seen_top - 0.004f || bottom > f.seen_bottom + 0.004f) {
        f.seen_top = std::min(f.seen_top, top);
        f.seen_bottom = std::max(f.seen_bottom, bottom);
        LOGR("etm: film picture rows %.3f to %.3f", f.seen_top, f.seen_bottom);
    }
    if (f.seen_top < f.top) f.top = f.seen_top;
    if (f.seen_bottom > f.bottom) f.bottom = f.seen_bottom;
}

int Round(float f) { return int(f < 0 ? f - 0.5f : f + 0.5f); }

}  // namespace

// for the renderers' BlitFrame (any thread)
float etm_present_aspect() {
    static std::atomic<float> last{k169};
    last = Shape();
    return last;
}

// LOCAL (ETM): true while a film is on screen and the window is wider than the 16:9 picture (BlitFrame fills the bars)
bool etm_present_fill() {
    if (!etm_movie_fill || !Enabled() || WindowAspect() < 1.80f) return false;
    return Recent(g_movie_frame);
}

// LOCAL (ETM): the part of the frame to show (u, v, width, height) and its shape, while a film with bars is on
bool etm_present_film(float* uv, float& aspect) {
    if (!etm_film_full || !Enabled() || !g_film.bars || !Recent(g_movie_frame)) return false;
    const float drawn = g_film.drawn;
    const float top = 0.5f + (g_film.top + kFilmInset - 0.5f) * drawn, height = (g_film.bottom - g_film.top - 2 * kFilmInset) * drawn;
    if (height < 0.3f) return false;
    uv[0] = 0; uv[1] = top; uv[2] = 1; uv[3] = height;
    aspect = 4.0f / 3.0f / height;
    const float window = WindowAspect();
    if (std::fabs(window / aspect - 1.0f) < 0.08f) aspect = window;
    return true;
}

// LOCAL (ETM): film frame to the texture (thiscall, [ecx] = player, its +8 = the decoded picture)
X86_FUNC(sub_0022A160) {
    if (const uint32_t player = kernel::R32(ctx.ecx)) ReadFilm(kernel::R32(player + 8));
    __imp__sub_0022A160(ctx, base);
}

// set vertical fov: (degrees, camera, pixel aspect)
X86_FUNC(sub_00177D00) {
    if (kernel::R32(ctx.esp + 8) == kCamera) {
        ApplyAspect();
        if (kernel::R32(kWide)) kernel::W32(ctx.esp + 12, kernel::R32(kAspectX));
    }
    __imp__sub_00177D00(ctx, base);
}

// builds the camera's frustum: a frame with this on the main camera has a 3D view
X86_FUNC(sub_00178500) {
    if (kernel::R32(ctx.esp + 4) == kCamera) Mark(g_view_frame);
    __imp__sub_00178500(ctx, base);
}

// view setup, writes the 16:9 pixel aspect
X86_FUNC(sub_001BFEC0) {
    __imp__sub_001BFEC0(ctx, base);
    ApplyAspect();
}

// movie pump, al = a movie is playing
X86_FUNC(sub_0022A710) {
    __imp__sub_0022A710(ctx, base);
    if (ctx.eax & 0xFF) Mark(g_movie_frame);
    void EtmMovieFramePumped(bool delivered);  // LOCAL (ETM): movie_sync.cpp shares this hook (one X86_FUNC only)
    EtmMovieFramePumped(ctx.eax & 0xFF);
}

// set 2D position (x, y, z); quads and text both come through here
X86_FUNC(sub_00110DE0) {
    const uint32_t at = ctx.esp + 4;
    const uint32_t x0 = kernel::R32(at);
    if (!t_in_quad) {
        float x = float(int32_t(x0)), w = 0;
        Remap(x, w);
        kernel::W32(at, uint32_t(Round(x)));
    }
    __imp__sub_00110DE0(ctx, base);
    kernel::W32(at, x0);
    if (!t_in_quad) kernel::W32(0x3699E8, x0);  // the text cursor stays in the game's units
}

// textured quad (u0, v0, u1, v1, x, y, z, width, height)
X86_FUNC(sub_001117F0) {
    const uint32_t x_at = ctx.esp + 4 + 4 * 4, w_at = ctx.esp + 4 + 4 * 7;
    const uint32_t x0 = kernel::R32(x_at), w0 = kernel::R32(w_at);
    float x = float(int32_t(x0)), w = float(int32_t(w0));
    float left = x, width = w;
    Remap(left, width);
    // round both edges, not the width, so that tiled pieces still meet
    int l = Round(left), r = Round(left + width);
    kernel::W32(x_at, uint32_t(l));
    kernel::W32(w_at, uint32_t(r - l));
    t_in_quad = true;
    __imp__sub_001117F0(ctx, base);
    t_in_quad = false;
    kernel::W32(x_at, x0);
    kernel::W32(w_at, w0);
    kernel::W32(0x3699E8, x0);
}

// glyph (u, v, src w, src h, x, width, height)
X86_FUNC(sub_0010FFF0) {
    const uint32_t x_at = ctx.esp + 4 + 4 * 4, at = ctx.esp + 4 + 4 * 5;
    const uint32_t x0 = kernel::R32(x_at), w0 = kernel::R32(at);
    float x = float(int32_t(x0)), w = float(int32_t(w0));
    if (kernel::R32(0x373684) & 0xFF) {  // vertical text: the argument is y, x came with the position
        float a = Shape();
        if (a > k169 + 0.01f && t_anchor != Anchor::Full) kernel::W32(at, uint32_t(Round(w * k169 / a)));
    } else {
        // LOCAL (ETM): the letter's place moves too, not only its width. Stored in 1/32 units (etm_glyph_fine reads them
        // back): whole units are 5 pixels wide on a 3440 screen and would leave uneven gaps once the line is squeezed
        Remap(x, w);
        const float fx = x * kGlyphFine;
        kernel::W32(x_at, fx < 0 || fx > 65535.0f ? 65535u : uint32_t(Round(fx)));  // off the screen stays off the screen
        kernel::W32(at, uint32_t(Round(w * kGlyphFine)));
    }
    __imp__sub_0010FFF0(ctx, base);
    kernel::W32(x_at, x0);
    kernel::W32(at, w0);
}

// LOCAL (ETM): replay of a horizontal glyph (mid-function hooks, config\game.toml). [esp+0x14] is the x scale.
// 0x205F43: the glyph's x has just been read. 0x206260: its quad is done.
namespace { thread_local float t_glyph_scale = 0; }
void etm_glyph_fine(X86Context& ctx, uint8_t*) {
    t_glyph_scale = ReadF(ctx.esp + 0x14);
    WriteF(ctx.esp + 0x14, t_glyph_scale / kGlyphFine);
}
void etm_glyph_done(X86Context& ctx, uint8_t*) {
    if (t_glyph_scale == 0) return;
    WriteF(ctx.esp + 0x14, t_glyph_scale);
    t_glyph_scale = 0;
}

// LOCAL (ETM): draw string (char*), the printf calls end here. Its extent, as the game's own measure 0x1100B0 has it
X86_FUNC(sub_00111530) {
    const uint32_t text = kernel::R32(ctx.esp + 4), font = kernel::R32(0x373660);
    if (t_unit.on || !text || !font) return __imp__sub_00111530(ctx, base);
    const int32_t scale = int32_t(kernel::R32(0x369A04)), gap = int32_t(kernel::R32(0x3699F4)), space = int32_t(kernel::R32(0x3699FC));
    int32_t line = 0, widest = 0;
    for (uint32_t i = 0; i < 1024; i++) {
        const uint8_t c = Byte(text + i);
        if (!c) break;
        if (c == 10) { line = 0; continue; }
        if (c == 32) line += (space + gap) >> 1;
        else line += (int32_t(int8_t(Byte(font + c * 8 + 6)) + int8_t(Byte(font + c * 8 + 7))) * scale >> 8) + gap;
        widest = std::max(widest, line);
    }
    const float lo = float(int32_t(kernel::R32(0x3699E8)));
    UnitScope unit(UnitForText(lo, lo + widest, float(int32_t(kernel::R32(0x3699EC)))));
    __imp__sub_00111530(ctx, base);
}

// LOCAL (ETM): text box (box, skip, measure): [box] = layout (x +0x30, y +0x34, letter +0x3C, gap +0x44, wrap width +0x5C,
// flags +0x6C: 8 = go on at the cursor), [box+4] = 16 bit text. Button pictures inside the text use the same move
X86_FUNC(sub_00110E80) {
    const uint32_t box = kernel::R32(ctx.esp + 4), at = box ? kernel::R32(box) : 0, text = box ? kernel::R32(box + 4) : 0;
    if (t_unit.on || !at || !text) return __imp__sub_00110E80(ctx, base);
    int32_t line = 0, longest = 0;
    for (uint32_t i = 0; i < 2048; i++) {
        const uint16_t c = kernel::R16(text + i * 2);
        if (!c) break;
        line = c == 10 ? 0 : line + 1;
        longest = std::max(longest, line);
    }
    const bool go_on = Byte(at + 0x6C) & 8;
    const float lo = float(int32_t(kernel::R32(go_on ? 0x3699E8 : at + 0x30))), y = float(int32_t(kernel::R32(go_on ? 0x3699EC : at + 0x34)));
    float width = longest * (0.7f * int32_t(kernel::R32(at + 0x3C)) + int32_t(kernel::R32(at + 0x44)));
    const int32_t wrap = int32_t(kernel::R32(at + 0x5C));
    if (wrap > 0) width = std::min(width, float(wrap));
    UnitScope unit(UnitForText(lo, lo + width, y));
    __imp__sub_00110E80(ctx, base);
}

// LOCAL (ETM): panel (x, y, width, height, ...), nine quads
X86_FUNC(sub_0014ED50) {
    const float x = float(int32_t(kernel::R32(ctx.esp + 4))), y = float(int32_t(kernel::R32(ctx.esp + 8)));
    const float w = float(int32_t(kernel::R32(ctx.esp + 12))), h = float(int32_t(kernel::R32(ctx.esp + 16)));
    if (t_unit.on || (x <= 4.0f && x + w >= 636.0f)) return __imp__sub_0014ED50(ctx, base);
    const Unit u = UnitFor(x, x + w);
    t_panel = {app::g_frames_presented.load(std::memory_order_relaxed), x, x + w, y, y + h, u};
    UnitScope unit(u);
    __imp__sub_0014ED50(ctx, base);
}

// four-cornered sprite, rotated ones included: (float corners[4][3], ...)
X86_FUNC(sub_0010FE00) {
    const uint32_t v = kernel::R32(ctx.esp + 4);
    float x0[4], lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < 4; i++) {
        x0[i] = ReadF(v + i * 12);
        lo = std::min(lo, x0[i]);
        hi = std::max(hi, x0[i]);
    }
    float left = lo, width = hi - lo;
    if (width > 0) {
        Remap(left, width);
        for (int i = 0; i < 4; i++) WriteF(v + i * 12, left + (x0[i] - lo) * width / (hi - lo));
    }
    __imp__sub_0010FE00(ctx, base);
    for (int i = 0; i < 4; i++) WriteF(v + i * 12, x0[i]);
}

// HUD elements
#define ETM_HUD(addr, anchor)             \
    X86_EXTERN_FUNC(__imp__sub_##addr);   \
    X86_FUNC(sub_##addr) {                \
        Scope scope(Anchor::anchor);      \
        __imp__sub_##addr(ctx, base);     \
    }

ETM_HUD(00128830, Zone)  // health, focus, weapon
ETM_HUD(00127EF0, Zone)  // health, level type 7
ETM_HUD(00124310, Zone)  // ally / boss name and percent
ETM_HUD(00124630, Zone)  // boss meter
ETM_HUD(00125060, Zone)  // timer
ETM_HUD(00124E50, Zone)  // timer
ETM_HUD(00118730, Zone)  // clock text
ETM_HUD(001185E0, Zone)  // clock text
ETM_HUD(0011AE50, Centre)  // LOCAL (ETM): Instant Message panel = hud_IM01 (x30..308) + hud_IM02 (x315..593), one unit; Zone tore it into left and right pieces
ETM_HUD(0011B720, Zone)  // button prompt
ETM_HUD(0011B870, Right)  // LOCAL (ETM): tip box, slides in from the right edge (x..640); Zone tore its left end off
ETM_HUD(001233D0, Zone)  // button prompt
ETM_HUD(00127320, Zone)  // ship: radar and top box
ETM_HUD(00122360, Zone)  // ship: cannon
ETM_HUD(00121CF0, Zone)  // ship: side panels
ETM_HUD(001229E0, Zone)  // ship: arrow and dial
// target reticle. LOCAL (ETM) build44 link fix: aim.cpp also wraps it; one hook, aim's code runs inside the scope
X86_EXTERN_FUNC(etm_aim_reticle);
X86_FUNC(sub_0011CCB0) {
    Scope scope(Anchor::Self);
    etm_aim_reticle(ctx, base);
}
ETM_HUD(0011D600, Self)  // target distance
ETM_HUD(0011D300, Self)  // marker distance
ETM_HUD(00119320, Self)  // ship: lock-on
ETM_HUD(001198B0, Self)  // ship: lock-on, reload
ETM_HUD(0011C850, Full)  // sniper scope mask
ETM_HUD(001141B0, Full)  // panavision frame
