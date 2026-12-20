// hdpack_bake <replacement dir> <aliases.txt> <out hd.pack>
//
// Bakes the HD texture pack (PNG files named WxH_<16 hex key>_<FMT>.png) into one ASTC file the Apple runtime maps
// into memory. Little endian, no padding beyond what is listed:
//   Header { char magic[8] = "ETMHDPK1"; uint32 count, alias_count; uint64 index_offset, alias_offset; }   32 bytes
//   Entry  { uint64 key, offset; uint32 size; uint16 width, height; uint8 block, levels; uint16 pad; }       32 bytes, sorted by key
//   Alias  { uint64 tail_key, key; }                                                                         16 bytes, sorted by tail_key
// A texture's data starts 16 byte aligned: its mip levels largest first down to 1x1, each ceil(w/b)*ceil(h/b)*16 bytes.

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "astcenc.h"

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"

namespace fs = std::filesystem;

namespace {

constexpr size_t kKeyDigits = 16;
constexpr uint32_t kBigSide = 512;  // a texture whose longer side reaches this uses 6x6 blocks
constexpr size_t kBlockBytes = 16;
constexpr uint64_t kAlign = 16;
constexpr uint32_t kMaxSide = 65535;

// natural alignment: Entry has 4 bytes of tail padding, written as zeros through pad2
struct Header {
    char magic[8];
    uint32_t count, alias_count;
    uint64_t index_offset, alias_offset;
};
struct Entry {
    uint64_t key, offset;
    uint32_t size;
    uint16_t width, height;
    uint8_t block, levels;
    uint16_t pad;
    uint32_t pad2;
};
struct Alias {
    uint64_t tail_key, key;
};
static_assert(sizeof(Header) == 32 && sizeof(Entry) == 32 && sizeof(Alias) == 16);

[[noreturn]] void Fail(const char* what, const std::string& name) {
    std::fprintf(stderr, "hdpack_bake: %s: %s\n", what, name.c_str());
    std::exit(1);
}

// the 16 hex digit part of a name such as 256x256_0123456789abcdef_DXT1, 0 without one (texturedumper.cpp KeyInName)
uint64_t KeyInName(const std::string& stem) {
    size_t start = 0;
    while (start < stem.size()) {
        size_t end = std::min(stem.find('_', start), stem.size());
        std::string part = stem.substr(start, end - start);
        if (part.size() == kKeyDigits && part.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos) {
            return std::strtoull(part.c_str(), nullptr, 16);
        }
        start = end + 1;
    }
    return 0;
}

bool IsPng(const fs::path& p) {
    std::string e = p.extension().string();
    std::transform(e.begin(), e.end(), e.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return e == ".png";
}

struct Level {
    std::vector<uint8_t> px;
    uint32_t pitch;
};

// one 2x2 box of src, its far row and column clamped to the level's edge (texturedumper.cpp AverageBox)
void AverageBox(const Level& src, uint32_t w, uint32_t h, uint32_t x, uint32_t y, uint8_t* out) {
    const uint8_t* row0 = &src.px[size_t(y * 2) * src.pitch];
    const uint8_t* row1 = &src.px[size_t(std::min(y * 2 + 1, h - 1)) * src.pitch];
    uint32_t x0 = x * 2 * 4;
    uint32_t x1 = std::min(x * 2 + 1, w - 1) * 4;
    for (uint32_t c = 0; c < 4; c++) {
        uint32_t sum = row0[x0 + c] + row0[x1 + c] + row1[x0 + c] + row1[x1 + c];
        out[c] = uint8_t((sum + 2) / 4);
    }
}

struct Source {
    uint64_t key;
    fs::path path;
};

// one output file shared by the workers
struct Output {
    int fd = -1;
    std::mutex lock;
    uint64_t end = sizeof(Header);
    std::vector<Entry> entries;

    uint64_t Reserve(uint64_t bytes) {
        std::lock_guard<std::mutex> g(lock);
        uint64_t at = (end + kAlign - 1) & ~(kAlign - 1);
        end = at + bytes;
        return at;
    }
    void WriteAt(const void* data, size_t bytes, uint64_t at) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        while (bytes) {
            ssize_t n = ::pwrite(fd, p, bytes, off_t(at));
            if (n <= 0) Fail("write failed", "output");
            p += n;
            at += uint64_t(n);
            bytes -= size_t(n);
        }
    }
};

struct Encoder {
    astcenc_context* ctx[2] = {nullptr, nullptr};  // 4x4, 6x6
    astcenc_config cfg[2];
    ~Encoder() {
        for (auto* c : ctx) {
            if (c) astcenc_context_free(c);
        }
    }
    astcenc_context* Get(uint32_t block) {
        int i = block == 6 ? 1 : 0;
        if (!ctx[i]) {
            astcenc_error e = astcenc_config_init(ASTCENC_PRF_LDR, block, block, 1, ASTCENC_PRE_MEDIUM, 0, &cfg[i]);
            if (e == ASTCENC_SUCCESS) e = astcenc_context_alloc(&cfg[i], 1, &ctx[i], nullptr);
            if (e != ASTCENC_SUCCESS) Fail("astcenc", astcenc_get_error_string(e));
        }
        return ctx[i];
    }
};

void Bake(Encoder& enc, const Source& src, Output& out) {
    std::string name = src.path.filename().string();
    int w = 0, h = 0, n = 0;
    uint8_t* pixels = stbi_load(src.path.string().c_str(), &w, &h, &n, 4);
    if (!pixels) Fail("cannot decode", name);
    if (w <= 0 || h <= 0 || uint32_t(w) > kMaxSide || uint32_t(h) > kMaxSide) Fail("bad size", name);

    std::vector<Level> levels;
    levels.push_back({std::vector<uint8_t>(pixels, pixels + size_t(w) * h * 4), uint32_t(w) * 4});
    stbi_image_free(pixels);
    uint32_t lw = uint32_t(w), lh = uint32_t(h);
    while (lw > 1 || lh > 1) {
        uint32_t half_w = std::max(lw / 2, 1u);
        uint32_t half_h = std::max(lh / 2, 1u);
        Level next{std::vector<uint8_t>(size_t(half_w) * half_h * 4), half_w * 4};
        for (uint32_t y = 0; y < half_h; y++) {
            uint8_t* row = &next.px[size_t(y) * next.pitch];
            for (uint32_t x = 0; x < half_w; x++) AverageBox(levels.back(), lw, lh, x, y, row + x * 4);
        }
        levels.push_back(std::move(next));
        lw = half_w;
        lh = half_h;
    }

    uint32_t block = std::max(w, h) >= int(kBigSide) ? 6 : 4;
    astcenc_context* ctx = enc.Get(block);
    static const astcenc_swizzle swizzle{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};

    std::vector<uint8_t> data;
    lw = uint32_t(w);
    lh = uint32_t(h);
    for (Level& level : levels) {
        size_t bytes = size_t((lw + block - 1) / block) * ((lh + block - 1) / block) * kBlockBytes;
        size_t at = data.size();
        data.resize(at + bytes);
        void* slice = level.px.data();
        astcenc_image image{};
        image.dim_x = lw;
        image.dim_y = lh;
        image.dim_z = 1;
        image.data_type = ASTCENC_TYPE_U8;
        image.data = &slice;
        astcenc_error e = astcenc_compress_image(ctx, &image, &swizzle, data.data() + at, bytes, 0);
        if (e != ASTCENC_SUCCESS) Fail(astcenc_get_error_string(e), name);
        astcenc_compress_reset(ctx);
        lw = std::max(lw / 2, 1u);
        lh = std::max(lh / 2, 1u);
    }
    if (data.size() > UINT32_MAX) Fail("texture too large", name);

    uint64_t at = out.Reserve(data.size());
    out.WriteAt(data.data(), data.size(), at);
    Entry entry{};
    entry.key = src.key;
    entry.offset = at;
    entry.size = uint32_t(data.size());
    entry.width = uint16_t(w);
    entry.height = uint16_t(h);
    entry.block = uint8_t(block);
    entry.levels = uint8_t(levels.size());
    std::lock_guard<std::mutex> g(out.lock);
    out.entries.push_back(entry);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: hdpack_bake <replacement dir> <aliases.txt> <out hd.pack>\n");
        return 2;
    }
    fs::path dir = argv[1], aliases_path = argv[2], out_path = argv[3];
    auto start = std::chrono::steady_clock::now();

    // the images in name order; the first of a key wins
    std::vector<fs::path> files;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec); !ec && it != fs::directory_iterator(); it.increment(ec)) {
        if (it->is_regular_file() && IsPng(it->path())) files.push_back(it->path());
    }
    if (ec) Fail("cannot list", dir.string());
    std::sort(files.begin(), files.end(), [](const fs::path& a, const fs::path& b) { return a.filename() < b.filename(); });

    std::vector<Source> sources;
    std::set<uint64_t> keys;
    size_t duplicates = 0;
    for (const fs::path& p : files) {
        uint64_t key = KeyInName(p.stem().string());
        if (!key) continue;
        if (!keys.insert(key).second) {
            std::fprintf(stderr, "duplicate key %016llx: %s ignored\n", static_cast<unsigned long long>(key),
                         p.filename().string().c_str());
            duplicates++;
            continue;
        }
        sources.push_back({key, p});
    }

    fs::create_directories(out_path.parent_path(), ec);
    Output out;
    out.fd = ::open(out_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out.fd < 0) Fail("cannot create", out_path.string());
    Header placeholder{};
    out.WriteAt(&placeholder, sizeof(placeholder), 0);

    unsigned workers = std::max(1u, std::thread::hardware_concurrency());
    std::atomic<size_t> next{0};
    std::atomic<size_t> done{0};
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < workers; i++) {
        pool.emplace_back([&] {
            Encoder enc;
            for (size_t j; (j = next.fetch_add(1)) < sources.size();) {
                Bake(enc, sources[j], out);
                size_t d = ++done;
                if (d % 200 == 0 || d == sources.size()) {
                    double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
                    std::fprintf(stderr, "%zu / %zu textures, %.0f s\n", d, sources.size(), s);
                }
            }
        });
    }
    for (auto& t : pool) t.join();

    std::sort(out.entries.begin(), out.entries.end(), [](const Entry& a, const Entry& b) { return a.key < b.key; });

    // aliases.txt: "tailkey key" in hex a line; kept when the key has an image, the first of a tail key wins
    std::map<uint64_t, uint64_t> alias_map;
    {
        std::ifstream in(aliases_path);
        if (!in) Fail("cannot open", aliases_path.string());
        std::string tail, key;
        while (in >> tail >> key) {
            uint64_t k = std::strtoull(key.c_str(), nullptr, 16);
            if (keys.count(k)) alias_map.emplace(std::strtoull(tail.c_str(), nullptr, 16), k);
        }
    }
    std::vector<Alias> aliases;
    for (auto& [tail, key] : alias_map) aliases.push_back({tail, key});  // std::map is sorted by tail key

    Header header{};
    std::memcpy(header.magic, "ETMHDPK1", 8);
    header.count = uint32_t(out.entries.size());
    header.alias_count = uint32_t(aliases.size());
    header.index_offset = (out.end + kAlign - 1) & ~(kAlign - 1);
    header.alias_offset = header.index_offset + out.entries.size() * sizeof(Entry);
    out.WriteAt(out.entries.data(), out.entries.size() * sizeof(Entry), header.index_offset);
    out.WriteAt(aliases.data(), aliases.size() * sizeof(Alias), header.alias_offset);
    uint64_t total = header.alias_offset + aliases.size() * sizeof(Alias);
    out.WriteAt(&header, sizeof(header), 0);
    if (::ftruncate(out.fd, off_t(total)) != 0) Fail("cannot size", out_path.string());
    if (::close(out.fd) != 0) Fail("cannot close", out_path.string());

    std::fprintf(stderr, "%zu duplicate keys ignored\n", duplicates);
    std::printf("%zu textures, %zu aliases, %llu bytes\n", out.entries.size(), aliases.size(),
                static_cast<unsigned long long>(total));
    return 0;
}
