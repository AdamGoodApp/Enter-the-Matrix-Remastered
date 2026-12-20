// Tutorial prompts name the buttons of the connected controller (research\button_prompts.md).
// Copy to game\src\game\ after applying input_pad_type.patch. Text is changed in memory only.
// Hook: 0x148DE0 (get string: thiscall, ecx = text table, args id, params*; returns UTF-16LE).
// ETM_BUTTON_PROMPTS=0 switches it off; ETM_PAD_NAMES=ps5|ps4|xbox|switch forces the names (self-tests).
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/input.h"
#include "core/log.h"
#include "cpu/x86_ops.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "keyboard.h"

extern bool etm_free_camera;  // camera.cpp: first person is on R3 while it is on

extern bool etm_ps2_controls;  // ps2_controls.cpp: the PlayStation 2 layout on foot

X86_EXTERN_FUNC(__imp__sub_00148DE0);

namespace {

struct Names {
    const char16_t *a, *b, *x, *y, *white, *black, *lt, *rt, *ls, *rs, *start;
};
// indexed by input::Family() - 1
constexpr Names kNames[] = {
    {u"A", u"B", u"X", u"Y", u"LB", u"RB", u"LT", u"RT", u"LEFT STICK CLICK", u"RIGHT STICK CLICK", u"MENU"},
    {u"CROSS", u"CIRCLE", u"SQUARE", u"TRIANGLE", u"L1", u"R1", u"L2", u"R2", u"L3", u"R3", u"START"},
    {u"CROSS", u"CIRCLE", u"SQUARE", u"TRIANGLE", u"L1", u"R1", u"L2", u"R2", u"L3", u"R3", u"OPTIONS"},
    {u"B", u"A", u"Y", u"X", u"L", u"R", u"ZL", u"ZR", u"LEFT STICK CLICK", u"RIGHT STICK CLICK", u"+"},
};

int Family() {
    if (const char* v = std::getenv("ETM_PAD_NAMES")) {
        if (!std::strcmp(v, "xbox")) return 1;
        if (!std::strcmp(v, "ps4")) return 2;
        if (!std::strcmp(v, "ps5")) return 3;
        if (!std::strcmp(v, "switch")) return 4;
    }
    // LOCAL (ETM) 2026-12-18: a wireless pad that falls asleep must not turn CIRCLE back into "KICK": keep the last one seen
    static int last = 0;
    if (const int now = input::Family(0)) last = now;
    return last;
}

// LOCAL (ETM) 2026-12-18: the keyboard's names while it is what the player uses (keyboard.cpp)
using Words = std::pair<const char16_t*, std::u16string>;
const std::vector<Words>& KeyWords(bool vehicle) {
    static const std::vector<Words> foot = {
        {u"ENTER/EXIT 1ST PERSON", u"V"}, {u"ENTER/EXIT FIRST PERSON", u"V"}, {u"STRAFE LEFT/RIGHT", u"RIGHT CLICK"},
        {u"STRAFE LEFT", u"A"}, {u"STRAFE RIGHT", u"D"}, {u"TARGET LOCK", u"RIGHT CLICK"}, {u"SECONDARY WEAPON", u"G"},
        {u"WEAPONS MENU", u"TAB"}, {u"PAUSE MENU", u"ESC"}, {u"MOVEMENT", u"W A S D"}, {u"ACTION", u"F"}, {u"PUNCH", u"Q"},
        {u"KICK", u"E"}, {u"THROW", u"MIDDLE CLICK"}, {u"FIRE", u"LEFT CLICK"}, {u"JUMP", u"SPACE"}, {u"FOCUS", u"SHIFT"}};
    static const std::vector<Words> drive = {
        {u"EMERGENCY BRAKE", u"SPACE"}, {u"ACCELERATE", u"W"}, {u"BRAKE", u"S"}, {u"STEER", u"A / D"}, {u"ASSIST", u"F"},
        {u"SWITCH VIEW", u"V"}, {u"CANNON", u"LEFT CLICK"}, {u"FIRE", u"LEFT CLICK"}, {u"PAUSE MENU", u"ESC"}};
    return vehicle ? drive : foot;
}

bool Upper(char16_t c) { return c >= u'A' && c <= u'Z'; }

// longest first in the list where one word begins another
template <class List>
std::u16string Replace(const std::u16string& in, const List& words) {
    std::u16string out;
    for (size_t i = 0; i < in.size();) {
        bool replaced = false;
        if (i == 0 || !Upper(in[i - 1])) {
            for (const auto& [word, button] : words) {
                const size_t len = std::char_traits<char16_t>::length(word);
                if (in.compare(i, len, word) || (i + len < in.size() && Upper(in[i + len]))) continue;
                out += button;
                i += len;
                replaced = true;
                break;
            }
        }
        if (!replaced) out += in[i++];
    }
    return out;
}

// The tutorial writes actions in capitals. Which button does each one, per Controller Config A, B, C (0x377008);
// read from the key table at 0x2093E0 and the action bits at 0x193190.
std::u16string Substitute(const std::u16string& in, const Names& n, uint32_t preset, bool r3_first_person) {
    const std::u16string focus = etm_ps2_controls ? n.white : preset == 0 ? n.lt : n.ls;
    const std::u16string fire = preset == 1 && !etm_ps2_controls ? n.rt : n.black;
    const std::u16string secondary = etm_ps2_controls ? std::u16string(n.y) : preset == 1 ? n.black : n.white;
    const std::u16string lock = etm_ps2_controls ? std::u16string(n.lt) + u"+" + n.rt : preset == 2 ? n.lt : n.rt;
    const std::u16string left = etm_ps2_controls ? n.lt : preset == 1 ? n.white : n.rt;
    const std::u16string right = preset == 1 && !etm_ps2_controls ? n.lt : n.rt;
    const std::u16string strafe = preset == 1 || etm_ps2_controls ? left + u"/" + right : lock;
    const std::u16string view = r3_first_person ? n.rs : u"RIGHT STICK";
    const std::u16string throw_both = std::u16string(n.y) + u"+" + n.b;
    // longest first where one begins another
    const std::pair<const char16_t*, std::u16string> words[] = {
        {u"ENTER/EXIT 1ST PERSON", view},  {u"ENTER/EXIT FIRST PERSON", view},
        {u"STRAFE LEFT/RIGHT", strafe},    {u"STRAFE LEFT", left},
        {u"STRAFE RIGHT", right},          {u"TARGET LOCK", lock},
        {u"SECONDARY WEAPON", secondary},  {u"PAUSE MENU", n.start},
        {u"MOVEMENT", u"LEFT STICK"},      {u"ACTION", n.x},
        {u"PUNCH", n.y},                   {u"KICK", n.b},
        {u"THROW", throw_both},            {u"FIRE", fire},
        {u"JUMP", n.a},                    {u"FOCUS", focus},
    };
    return Replace(in, words);
}

// page titles ("ACTION", "HAND-TO-HAND BASICS") are all capitals and stay as they are
bool Sentence(const std::u16string& s) {
    for (char16_t c : s)
        if (c >= u'a' && c <= u'z') return true;
    return false;
}

// One guest copy per distinct result, never freed: the game may keep the pointer, and there are only a few hundred.
uint32_t GuestCopy(const std::u16string& s) {
    static std::mutex lock;
    static std::map<std::u16string, uint32_t> made;
    std::lock_guard guard(lock);
    if (auto it = made.find(s); it != made.end()) return it->second;
    const uint32_t bytes = uint32_t((s.size() + 1) * 2);
    const uint32_t va = mem::AllocSystem(bytes);
    if (!va) return 0;
    std::memcpy(kernel::HostPtr(va), s.c_str(), bytes);
    made.emplace(s, va);
    LOGR("etm prompts: string %zu made", made.size());
    return va;
}

}  // namespace

X86_FUNC(sub_00148DE0) {
    const uint32_t table = ctx.ecx;
    __imp__sub_00148DE0(ctx, base);

    static const char* off = std::getenv("ETM_BUTTON_PROMPTS");
    if (off && !std::strcmp(off, "0")) return;
    if (!ctx.eax) return;
    // LOCAL (ETM) QA 2026-12-17: any table (pause/menu headers): "Press START" names the pad's start button
    // (pause screen said "Press START to continue" with a DualSense)
    {
        const int fam = Family();
        const bool keys = EtmKeyboardLast();
        if (keys || (fam >= 2 && fam <= 4)) {
            std::u16string s;
            for (uint32_t va = ctx.eax; s.size() < 512; va += 2) {
                const char16_t c = char16_t(kernel::R16(va));
                if (!c) break;
                s += c;
            }
            static const std::u16string key = u"Press START";
            if (const size_t at = s.find(key); at != std::u16string::npos &&
                (at + key.size() >= s.size() || !Upper(s[at + key.size()]))) {
                s.replace(at + 6, 5, keys ? u"ESC" : kNames[fam - 1].start);
                if (const uint32_t va = GuestCopy(s)) ctx.eax = va;
                return;
            }
        }
    }
    // only the tutorial table (Text\TX?IMT.bin), and only English has these words
    const uint32_t texts = kernel::R32(0x3746E0);
    if (!texts || table != texts + 0xFC) return;
    // the button layout differs in vehicles
    const uint32_t level = kernel::R32(0x376FD0);
    if (!level) return;
    const bool vehicle = kernel::R32(level + 0xF8) != 0, keys = EtmKeyboardLast();
    if (vehicle && !keys) return;
    const int family = Family();
    const uint32_t preset = kernel::R32(0x377008);
    if (!keys && (family < 1 || family > 4 || preset > 2)) return;  // no controller: the game's own words

    std::u16string in;
    for (uint32_t va = ctx.eax; in.size() < 4096; va += 2) {
        const char16_t c = char16_t(kernel::R16(va));
        if (!c) break;
        in += c;
    }
    if (!Sentence(in)) return;
    const std::u16string out = keys ? Replace(in, KeyWords(vehicle)) : Substitute(in, kNames[family - 1], preset, etm_free_camera);
    if (out == in) return;
    if (const uint32_t va = GuestCopy(out)) ctx.eax = va;
}
