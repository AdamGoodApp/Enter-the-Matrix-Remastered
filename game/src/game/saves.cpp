// LOCAL (ETM) save file tools (research\savefile.md). Pure std C++, no game data.
// Format PROVEN from two real saves: [0..19] HMAC-SHA1(key = 16 zero bytes, bytes[24..end]) | [20..23] u32 payload size
// (0x10000) | payload. The zero key is the host's XboxSignatureKey (kernel data is zero-filled); a real Xbox key differs.
// 2026-12-16: unlocks are now made by the game's own debug-save code instead (unlock_all.cpp). EtmSavesFinished only applies
// a patch list supplied by the user in "etm_finished_patch.txt" (lines "hexoffset hexvalue32", payload-relative);
// without that file it refuses. Off switch: ETM_SAVES=0. Never overwrites: existing target is backed up first.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {
struct Sha1 {
    uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    uint8_t buf[64];
    uint64_t len = 0;
    size_t n = 0;
    static uint32_t rol(uint32_t v, int s) { return (v << s) | (v >> (32 - s)); }
    void block(const uint8_t* p) {
        uint32_t w[80];
        for (int i = 0; i < 16; i++) w[i] = (uint32_t)p[i * 4] << 24 | p[i * 4 + 1] << 16 | p[i * 4 + 2] << 8 | p[i * 4 + 3];
        for (int i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; i++) {
            uint32_t f, k;
            if (i < 20) { f = (b & c) | (~b & d); k = 0x5A827999; }
            else if (i < 40) { f = b ^ c ^ d; k = 0x6ED9EBA1; }
            else if (i < 60) { f = (b & c) | (b & d) | (c & d); k = 0x8F1BBCDC; }
            else { f = b ^ c ^ d; k = 0xCA62C1D6; }
            uint32_t t = rol(a, 5) + f + e + k + w[i];
            e = d; d = c; c = rol(b, 30); b = a; a = t;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e;
    }
    void update(const uint8_t* p, size_t l) {
        len += l;
        while (l) {
            size_t t = 64 - n < l ? 64 - n : l;
            std::memcpy(buf + n, p, t); n += t; p += t; l -= t;
            if (n == 64) { block(buf); n = 0; }
        }
    }
    void final(uint8_t out[20]) {
        uint64_t bits = len * 8;
        uint8_t pad = 0x80;
        update(&pad, 1);
        uint8_t z = 0;
        while (n != 56) update(&z, 1);
        uint8_t lb[8];
        for (int i = 0; i < 8; i++) lb[i] = (uint8_t)(bits >> (56 - 8 * i));
        update(lb, 8);
        for (int i = 0; i < 5; i++) for (int j = 0; j < 4; j++) out[i * 4 + j] = (uint8_t)(h[i] >> (24 - 8 * j));
    }
};

void HmacZeroKey(const uint8_t* d, size_t l, uint8_t out[20]) {
    uint8_t ip[64], op[64], in[20];
    std::memset(ip, 0x36, 64);
    std::memset(op, 0x5C, 64);
    Sha1 s;
    s.update(ip, 64); s.update(d, l); s.final(in);
    Sha1 t;
    t.update(op, 64); t.update(in, 20); t.final(out);
}

bool Enabled() {
    const char* v = std::getenv("ETM_SAVES");
    return !v || std::strcmp(v, "0") != 0;
}
bool ReadAll(const std::filesystem::path& p, std::vector<uint8_t>& b) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    b.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}
bool WriteAll(const std::filesystem::path& p, const std::vector<uint8_t>& b) {
    std::filesystem::path tmp = p; tmp += ".tmp";
    { std::ofstream f(tmp, std::ios::binary | std::ios::trunc); if (!f) return false; f.write((const char*)b.data(), (std::streamsize)b.size()); if (!f) return false; }
    std::error_code ec;
    std::filesystem::rename(tmp, p, ec);
    return !ec;
}
}  // namespace

// true if the file has the proven layout and a matching signature
bool EtmSaveVerify(const std::vector<uint8_t>& f) {
    if (f.size() < 24) return false;
    uint32_t sz; std::memcpy(&sz, &f[20], 4);
    if (sz != f.size() - 24) return false;
    uint8_t sig[20];
    HmacZeroKey(f.data() + 24, f.size() - 24, sig);
    return std::memcmp(sig, f.data(), 20) == 0;
}

void EtmSaveSign(std::vector<uint8_t>& f) {
    if (f.size() < 24) return;
    HmacZeroKey(f.data() + 24, f.size() - 24, f.data());
}

// LOCAL (ETM) the payload has its own check (0x1450C0, READ): word 0 = version 10, word 1 = 16-bit sum of all 0x8000
// payload words taken with word 1 = 0. Proven on both real saves. Must be redone after any payload edit.
void EtmSavePayloadChecksum(std::vector<uint8_t>& f) {
    if (f.size() < 24 + 0x10000) return;
    uint8_t* p = f.data() + 24;
    p[2] = p[3] = 0;
    uint32_t sum = 0;
    for (size_t i = 0; i < 0x10000; i += 2) sum += (uint32_t)p[i] | (uint32_t)p[i + 1] << 8;
    p[2] = (uint8_t)sum;
    p[3] = (uint8_t)(sum >> 8);
}

// Copies `src` (a valid save the player owns) to `dst`, applies the patch list, re-signs. Backs up an existing dst as
// dst.etmbak<N>. Returns an empty string on success, else the reason.
std::string EtmSavesFinished(const std::filesystem::path& src, const std::filesystem::path& dst, const std::filesystem::path& patch) {
    if (!Enabled()) return "disabled (ETM_SAVES=0)";
    std::vector<uint8_t> f;
    if (!ReadAll(src, f) || !EtmSaveVerify(f)) return "template save missing or its signature does not match";
    std::ifstream pf(patch);
    if (!pf) return "no unlock map: the payload fields that unlock the story are not identified yet (research\\savefile.md)";
    unsigned off, val; int applied = 0;
    while (pf >> std::hex >> off >> val) {
        if (off + 4 > f.size() - 24) return "patch offset outside the payload";
        std::memcpy(&f[24 + off], &val, 4);
        applied++;
    }
    if (!applied) return "patch list empty";
    EtmSavePayloadChecksum(f);
    EtmSaveSign(f);
    std::error_code ec;
    if (std::filesystem::exists(dst, ec)) {
        for (int i = 1; i < 1000; i++) {
            std::filesystem::path b = dst; b += ".etmbak" + std::to_string(i);
            if (!std::filesystem::exists(b, ec)) { std::filesystem::copy_file(dst, b, ec); if (ec) return "backup failed, nothing written"; break; }
        }
    }
    return WriteAll(dst, f) ? "" : "write failed";
}
