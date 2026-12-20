#include "gpu/texturedumper.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if defined(_WIN32)
#include <wincodec.h>
#include <wrl/client.h>
#else
#include <fcntl.h>
#include <stb_image.h>
#include <stb_image_write.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "app/app.h"
#include "core/log.h"
#include "gpu/shaders.h"
#include "platform/os.h"

#if defined(_WIN32)
using Microsoft::WRL::ComPtr;
#endif

namespace gpu::texturedumper {

namespace {

namespace fs = std::filesystem;

constexpr size_t kKeyDigits = 16;
constexpr uint32_t kMaxSide = 16384;  // D3D12's 2D texture limit
constexpr uint32_t kDumpDds = 1;      // texture_dump_format
constexpr size_t kPaletteBytes = 256 * 4;
constexpr auto kSettle = std::chrono::milliseconds(500);  // files still being copied in
constexpr uint32_t kWatchRetry = 120;  // presents between tries while the pack folder is missing
#if defined(_WIN32)
constexpr DWORD kPackChanges = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                               FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;
#endif

using Clock = std::chrono::steady_clock;

// the settings as Update latched them, the render thread's
struct Latched {
    bool replacing = false;
    bool dumping = false;
    uint32_t format = 0;
    bool operator==(const Latched&) const = default;
};

struct Pack {
    Latched set;
    uint32_t generation = 1;
    fs::path pack_dir;
    fs::path dump_dir;
    std::unordered_map<uint64_t, fs::path> files;  // by the key in their names; written by Update alone
    std::unordered_map<uint64_t, uint64_t> aliases;  // LOCAL (ETM): tail key to the key in files; by Update alone
#if defined(_WIN32)
    HANDLE watch = INVALID_HANDLE_VALUE;           // changes under pack_dir
#else
    // what the pack folder held at the last look: Apple has no change notice for it, the folder is looked at now and then
    bool looked = false;
    size_t seen_count = 0;
    fs::file_time_type seen_time{};
#endif
    uint32_t watch_tries = 0;
    std::optional<Clock::time_point> changed;      // the last change seen, not listed yet
    std::once_flag worker;
    std::mutex lock;                               // everything below
    uint32_t revision = 0;                         // a load started before the pack was listed again is dropped
    std::condition_variable wake;
    std::deque<std::function<void()>> jobs;
    std::unordered_set<uint64_t> asked;
    std::unordered_map<uint64_t, std::optional<Image>> loaded;  // empty: the file did not load
    std::unordered_set<uint64_t> dumped;
};

Pack g;

// LOCAL (ETM): index.csv beside the dumps: hash,w,h,format,mips,first_seen_s,scene. Worker thread only.
std::mutex g_scene_lock;
std::string g_scene = "unknown";
const Clock::time_point g_start = Clock::now();

void AppendIndex(const fs::path& dir, uint64_t key, const TextureDesc& d, const std::string& scene, double seen) {
    fs::path csv = dir / "index.csv";
    std::error_code ec;
    bool fresh = !fs::exists(csv, ec);
    std::ofstream out(csv, std::ios::app);
    if (fresh) out << "hash,w,h,format,mips,first_seen_s,scene\n";
    char line[256];
    std::snprintf(line, sizeof(line), "%016llx,%u,%u,%s,%u,%.1f,%s\n", static_cast<unsigned long long>(key), d.width,
                  d.height, Format(d.format).name, d.levels, seen, scene.c_str());
    out << line;
}

// Worker

void Work() {
#if defined(_WIN32)
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock l(g.lock);
            g.wake.wait(l, [] { return !g.jobs.empty(); });
            job = std::move(g.jobs.front());
            g.jobs.pop_front();
        }
        job();
    }
}

void Post(std::function<void()> job) {
    std::call_once(g.worker, [] { std::thread(Work).detach(); });
    {
        std::lock_guard l(g.lock);
        g.jobs.push_back(std::move(job));
    }
    g.wake.notify_one();
}

// Formats

DXGI_FORMAT UploadFormat(Host h) {
    switch (h) {
        case Host::BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case Host::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Host::BC2: return DXGI_FORMAT_BC2_UNORM;
        case Host::BC3: return DXGI_FORMAT_BC3_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool Uncompressed(DXGI_FORMAT f) { return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM; }

struct LevelShape {
    uint32_t pitch;
    uint32_t rows;
};

// pitch 0: a format packs cannot use
LevelShape Shape(DXGI_FORMAT f, uint32_t w, uint32_t h) {
#if defined(XBE_APPLE)
    // LOCAL (ETM): ASTC LDR, 16 bytes a block (the built-in pack, ASTC .dds files)
    if (f == kFormatAstc4x4 || f == kFormatAstc6x6) {
        const uint32_t b = f == kFormatAstc4x4 ? 4 : 6;
        return {std::max(1u, (w + b - 1) / b) * 16, std::max(1u, (h + b - 1) / b)};
    }
#endif
    uint32_t blocks_x = std::max(1u, (w + 3) / 4);
    uint32_t blocks_y = std::max(1u, (h + 3) / 4);
    switch (f) {
        case DXGI_FORMAT_BC1_UNORM: return {blocks_x * 8, blocks_y};
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC7_UNORM: return {blocks_x * 16, blocks_y};
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM: return {w * 4, h};
        default: return {0, 0};
    }
}

uint32_t FullChain(uint32_t w, uint32_t h) {
    uint32_t n = 1;
    while ((std::max(w, h) >> n) > 0) n++;
    return n;
}

// Names

// the 16 hex digit part of a name such as 256x256_0123456789abcdef_DXT1, 0 without one
uint64_t KeyInName(const std::wstring& stem) {
    size_t start = 0;
    while (start < stem.size()) {
        size_t end = std::min(stem.find(L'_', start), stem.size());
        std::wstring part = stem.substr(start, end - start);
        if (part.size() == kKeyDigits && part.find_first_not_of(L"0123456789abcdefABCDEF") == std::wstring::npos) {
            return std::wcstoull(part.c_str(), nullptr, 16);
        }
        start = end + 1;
    }
    return 0;
}

std::string DumpName(uint64_t key, const TextureDesc& d, const char* extension) {
    char name[96];
    std::snprintf(name, sizeof(name), "%ux%u_%016llx_%s.%s", d.width, d.height, static_cast<unsigned long long>(key),
                  Format(d.format).name, extension);
    return name;
}

std::string Utf8(const fs::path& p) {
    std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

// LOCAL (ETM): aliases.txt, "tailkey key" in hex a line, written by scripts/extract_textures.py. The running game
// overwrites the first bytes of some textures, so their full key is a new one every time
constexpr size_t kTailSkip = 16;
constexpr size_t kTailMin = 128;

void ListAliases(const fs::path& dir) {
    g.aliases.clear();
    std::ifstream in(dir / "aliases.txt");
    std::string tail, key;
    while (in >> tail >> key) {
        uint64_t k = std::strtoull(key.c_str(), nullptr, 16);
        if (g.files.count(k)) g.aliases.emplace(std::strtoull(tail.c_str(), nullptr, 16), k);
    }
    if (!g.aliases.empty()) LOGR("texture pack: %zu tail keys", g.aliases.size());
}

void ListPack(const fs::path& dir) {
    g.files.clear();
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const fs::path& p = it->path();
        bool image = os::ExtIs(p, ".dds") || os::ExtIs(p, ".png");
        uint64_t key = image ? KeyInName(p.stem().wstring()) : 0;
        if (key) g.files.emplace(key, p);
    }
    ListAliases(dir);
    LOGR("texture pack: %zu images in %s", g.files.size(), Utf8(dir).c_str());
}

// DDS files

constexpr uint32_t FourCC(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0])) | uint32_t(uint8_t(s[1])) << 8 | uint32_t(uint8_t(s[2])) << 16 |
           uint32_t(uint8_t(s[3])) << 24;
}

// "DDS " then DDS_HEADER, byte offsets from the file start; DDS_HEADER_DXT10 follows when the FourCC is DX10
constexpr uint32_t kDdsMagic = FourCC("DDS ");
constexpr size_t kDdsSize = 4;
constexpr size_t kDdsFlags = 8;
constexpr size_t kDdsHeight = 12;
constexpr size_t kDdsWidth = 16;
constexpr size_t kDdsPitch = 20;
constexpr size_t kDdsMipCount = 28;
constexpr size_t kDdsPixelSize = 76;
constexpr size_t kDdsPixelFlags = 80;
constexpr size_t kDdsFourCC = 84;
constexpr size_t kDdsBitCount = 88;
constexpr size_t kDdsRedMask = 92;
constexpr size_t kDdsGreenMask = 96;
constexpr size_t kDdsBlueMask = 100;
constexpr size_t kDdsAlphaMask = 104;
constexpr size_t kDdsCaps = 108;
constexpr size_t kDdsHeaderBytes = 128;
constexpr size_t kDx10Format = 128;
constexpr size_t kDx10HeaderBytes = 148;

// DDS_HEADER field values
constexpr uint32_t kDdsHeaderSize = 124;
constexpr uint32_t kDdsPixelFormatSize = 32;
constexpr uint32_t kDdsdRequired = 0x1007;  // caps, height, width, pixel format
constexpr uint32_t kDdsdPitch = 0x8;
constexpr uint32_t kDdsdMipCount = 0x20000;
constexpr uint32_t kDdsdLinearSize = 0x80000;
constexpr uint32_t kDdpfAlphaPixels = 0x1;
constexpr uint32_t kDdpfFourCC = 0x4;
constexpr uint32_t kDdpfRgb = 0x40;
constexpr uint32_t kCapsComplex = 0x8;
constexpr uint32_t kCapsTexture = 0x1000;
constexpr uint32_t kCapsMipmap = 0x400000;
constexpr uint32_t kRedOfBgra = 0x00FF0000;
constexpr uint32_t kGreenMask = 0x0000FF00;
constexpr uint32_t kBlueOfBgra = 0x000000FF;
constexpr uint32_t kRedOfRgba = 0x000000FF;
constexpr uint32_t kAlphaMask = 0xFF000000;

uint32_t Read32(const std::vector<uint8_t>& b, size_t at) {
    uint32_t v;
    std::memcpy(&v, &b[at], 4);
    return v;
}

void Write32(std::vector<uint8_t>& b, size_t at, uint32_t v) { std::memcpy(&b[at], &v, 4); }

// data: where level 0 starts
DXGI_FORMAT DdsFormat(const std::vector<uint8_t>& f, size_t& data) {
    data = kDdsHeaderBytes;
    uint32_t flags = Read32(f, kDdsPixelFlags);
    uint32_t cc = Read32(f, kDdsFourCC);
    if (flags & kDdpfFourCC) {
        if (cc == FourCC("DXT1")) return DXGI_FORMAT_BC1_UNORM;
        if (cc == FourCC("DXT3")) return DXGI_FORMAT_BC2_UNORM;
        if (cc == FourCC("DXT5")) return DXGI_FORMAT_BC3_UNORM;
        if (cc != FourCC("DX10") || f.size() < kDx10HeaderBytes) return DXGI_FORMAT_UNKNOWN;
        data = kDx10HeaderBytes;
        auto dx10 = DXGI_FORMAT(Read32(f, kDx10Format));
        return Shape(dx10, 1, 1).pitch ? dx10 : DXGI_FORMAT_UNKNOWN;
    }
    if (!(flags & kDdpfRgb) || Read32(f, kDdsBitCount) != 32) return DXGI_FORMAT_UNKNOWN;
    uint32_t red = Read32(f, kDdsRedMask);
    if (red == kRedOfBgra) return DXGI_FORMAT_B8G8R8A8_UNORM;
    return red == kRedOfRgba ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_UNKNOWN;
}

// X8R8G8B8 and the like: alpha bytes left undefined
void MakeOpaque(Image& img) {
    for (Level& l : img.levels) {
        for (size_t i = 3; i < l.px.size(); i += 4) l.px[i] = 0xFF;
    }
}

bool ReadDds(const fs::path& path, Image& img) {
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> f{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (f.size() < kDdsHeaderBytes || Read32(f, 0) != kDdsMagic) return false;
    size_t at = 0;
    img.format = DdsFormat(f, at);
    img.width = Read32(f, kDdsWidth);
    img.height = Read32(f, kDdsHeight);
    if (img.format == DXGI_FORMAT_UNKNOWN || !img.width || !img.height) return false;
    if (img.width > kMaxSide || img.height > kMaxSide) return false;
    uint32_t mips = Read32(f, kDdsFlags) & kDdsdMipCount ? Read32(f, kDdsMipCount) : 1;
    uint32_t levels = std::clamp(mips, 1u, FullChain(img.width, img.height));
    for (uint32_t l = 0; l < levels; l++) {
        LevelShape s = Shape(img.format, std::max(img.width >> l, 1u), std::max(img.height >> l, 1u));
        size_t bytes = size_t(s.pitch) * s.rows;
        if (at + bytes > f.size()) break;  // short file: the levels it holds
        img.levels.push_back({std::vector<uint8_t>(f.begin() + at, f.begin() + at + bytes), s.pitch});
        at += bytes;
    }
    uint32_t flags = Read32(f, kDdsPixelFlags);
    if (!(flags & kDdpfFourCC) && !(flags & kDdpfAlphaPixels)) MakeOpaque(img);
    return !img.levels.empty();
}

std::vector<uint8_t> DdsHeader(const Image& img) {
    std::vector<uint8_t> h(kDdsHeaderBytes);
    bool bc = !Uncompressed(img.format);
    uint32_t levels = uint32_t(img.levels.size());
    const Level& top = img.levels[0];
    Write32(h, 0, kDdsMagic);
    Write32(h, kDdsSize, kDdsHeaderSize);
    Write32(h, kDdsFlags, kDdsdRequired | kDdsdMipCount | (bc ? kDdsdLinearSize : kDdsdPitch));
    Write32(h, kDdsHeight, img.height);
    Write32(h, kDdsWidth, img.width);
    Write32(h, kDdsPitch, bc ? uint32_t(top.px.size()) : top.pitch);
    Write32(h, kDdsMipCount, levels);
    Write32(h, kDdsPixelSize, kDdsPixelFormatSize);
    Write32(h, kDdsCaps, kCapsTexture | (levels > 1 ? kCapsComplex | kCapsMipmap : 0));
    if (bc) {
        uint32_t cc = FourCC("DXT1");
        if (img.format == DXGI_FORMAT_BC2_UNORM) cc = FourCC("DXT3");
        if (img.format == DXGI_FORMAT_BC3_UNORM) cc = FourCC("DXT5");
        Write32(h, kDdsPixelFlags, kDdpfFourCC);
        Write32(h, kDdsFourCC, cc);
        return h;
    }
    Write32(h, kDdsPixelFlags, kDdpfRgb | kDdpfAlphaPixels);
    Write32(h, kDdsBitCount, 32);
    Write32(h, kDdsRedMask, kRedOfBgra);
    Write32(h, kDdsGreenMask, kGreenMask);
    Write32(h, kDdsBlueMask, kBlueOfBgra);
    Write32(h, kDdsAlphaMask, kAlphaMask);
    return h;
}

void WriteDds(const fs::path& path, const Image& img) {
    std::error_code ec;
    if (fs::exists(path, ec)) return;
    std::ofstream out(path, std::ios::binary);
    std::vector<uint8_t> header = DdsHeader(img);
    out.write(reinterpret_cast<const char*>(header.data()), std::streamsize(header.size()));
    for (const Level& l : img.levels) {
        out.write(reinterpret_cast<const char*>(l.px.data()), std::streamsize(l.px.size()));
    }
    if (!out) LOGE("texture dump: %s not written", Utf8(path).c_str());
}

#if !defined(_WIN32)
// PNG files through stb

// level 0 as BGRA rows, packed
bool LevelZeroBgra(const Image& img, std::vector<uint8_t>& out) {
    const Level& top = img.levels[0];
    if (img.format == DXGI_FORMAT_B8G8R8A8_UNORM) {
        out.resize(size_t(img.width) * img.height * 4);
        for (uint32_t y = 0; y < img.height; y++)
            std::memcpy(&out[size_t(y) * img.width * 4], &top.px[size_t(y) * top.pitch], size_t(img.width) * 4);
        return true;
    }
    Bc bc;
    switch (img.format) {
        case DXGI_FORMAT_BC1_UNORM: bc = Bc::Bc1; break;
        case DXGI_FORMAT_BC2_UNORM: bc = Bc::Bc2; break;
        case DXGI_FORMAT_BC3_UNORM: bc = Bc::Bc3; break;
        default: return false;
    }
    DecodeBc(bc, top.px.data(), img.width, img.height, out);
    return true;
}

void WritePng(const fs::path& path, const Image& img) {
    std::error_code ec;
    if (fs::exists(path, ec)) return;
    std::vector<uint8_t> px;
    bool ok = LevelZeroBgra(img, px);
    if (ok) {
        for (size_t i = 0; i < px.size(); i += 4) std::swap(px[i], px[i + 2]);  // BGRA to RGBA
        ok = stbi_write_png(path.c_str(), int(img.width), int(img.height), 4, px.data(), int(img.width * 4)) != 0;
    }
    if (!ok) LOGE("texture dump: %s not written", Utf8(path).c_str());
}

bool ReadPng(const fs::path& path, Image& img) {
    int w = 0, h = 0, n = 0;
    stbi_uc* rgba = stbi_load(path.c_str(), &w, &h, &n, 4);
    if (!rgba) return false;
    if (w <= 0 || h <= 0 || uint32_t(w) > kMaxSide || uint32_t(h) > kMaxSide) {
        stbi_image_free(rgba);
        return false;
    }
    Level top{std::vector<uint8_t>(rgba, rgba + size_t(w) * h * 4), uint32_t(w) * 4};
    stbi_image_free(rgba);
    for (size_t i = 0; i < top.px.size(); i += 4) std::swap(top.px[i], top.px[i + 2]);  // RGBA to BGRA
    img.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    img.width = uint32_t(w);
    img.height = uint32_t(h);
    img.levels.push_back(std::move(top));
    return true;
}
#else
// PNG and other WIC files

IWICImagingFactory* Wic() {
    static ComPtr<IWICImagingFactory> wic;  // the worker's
    if (!wic) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    return wic.Get();
}

// level 0 as BGRA: WIC's DDS decoder unpacks the BC formats
HRESULT LevelZeroBitmap(IWICImagingFactory* wic, const Image& img, std::vector<uint8_t>& dds,
                        ComPtr<IWICBitmapSource>& out) {
    const Level& top = img.levels[0];
    if (Uncompressed(img.format)) {
        ComPtr<IWICBitmap> bitmap;
        HRESULT hr = wic->CreateBitmapFromMemory(img.width, img.height, GUID_WICPixelFormat32bppBGRA, top.pitch,
                                                 UINT(top.px.size()), const_cast<BYTE*>(top.px.data()), &bitmap);
        out = bitmap;
        return hr;
    }
    Image first{img.format, img.width, img.height, {top}};
    dds = DdsHeader(first);
    dds.insert(dds.end(), top.px.begin(), top.px.end());
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    HRESULT hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(dds.data(), DWORD(dds.size()));
    if (SUCCEEDED(hr)) {
        hr = wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    }
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &out);
    return hr;
}

void WritePng(const fs::path& path, const Image& img) {
    std::error_code ec;
    if (fs::exists(path, ec)) return;
    IWICImagingFactory* wic = Wic();
    std::vector<uint8_t> dds;  // the source reads it until the frame is written
    ComPtr<IWICBitmapSource> bgra;
    ComPtr<IWICStream> file;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    HRESULT hr = wic ? LevelZeroBitmap(wic, img, dds, bgra) : E_FAIL;
    if (SUCCEEDED(hr)) hr = wic->CreateStream(&file);
    if (SUCCEEDED(hr)) hr = file->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(file.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(img.width, img.height);
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
    if (SUCCEEDED(hr)) hr = frame->WriteSource(bgra.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    if (FAILED(hr)) LOGE("texture dump: %s not written (0x%08lx)", Utf8(path).c_str(), static_cast<unsigned long>(hr));
}

bool ReadPng(const fs::path& path, Image& img) {
    IWICImagingFactory* wic = Wic();
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> bgra;
    HRESULT hr = wic ? S_OK : E_FAIL;
    if (SUCCEEDED(hr)) {
        hr = wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                            &decoder);
    }
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &bgra);
    UINT w = 0;
    UINT h = 0;
    if (SUCCEEDED(hr)) hr = bgra->GetSize(&w, &h);
    if (FAILED(hr) || !w || !h || w > kMaxSide || h > kMaxSide) return false;
    Level top{std::vector<uint8_t>(size_t(w) * h * 4), w * 4};
    if (FAILED(bgra->CopyPixels(nullptr, top.pitch, UINT(top.px.size()), top.px.data()))) return false;
    img.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    img.width = w;
    img.height = h;
    img.levels.push_back(std::move(top));
    return true;
}
#endif

// Mipmaps

// one 2x2 box of src, its far row and column clamped to the level's edge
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

// a level with only level 0 gets a box filtered chain, so a bigger image does not shimmer at a distance
void AddMipmaps(Image& img) {
    if (img.levels.size() > 1 || !Uncompressed(img.format)) return;
    uint32_t w = img.width;
    uint32_t h = img.height;
    while (w > 1 || h > 1) {
        uint32_t half_w = std::max(w / 2, 1u);
        uint32_t half_h = std::max(h / 2, 1u);
        Level next{std::vector<uint8_t>(size_t(half_w) * half_h * 4), half_w * 4};
        for (uint32_t y = 0; y < half_h; y++) {
            uint8_t* row = &next.px[size_t(y) * next.pitch];
            for (uint32_t x = 0; x < half_w; x++) AverageBox(img.levels.back(), w, h, x, y, row + x * 4);
        }
        img.levels.push_back(std::move(next));
        w = half_w;
        h = half_h;
    }
}

// Loading

void Load(uint64_t key, const fs::path& path, uint32_t revision) {
    Image img;
    bool dds = os::ExtIs(path, ".dds");
    bool ok = dds ? ReadDds(path, img) : ReadPng(path, img);
    // a BC texture's top level is whole blocks
    if (ok && !Uncompressed(img.format) && ((img.width | img.height) & 3)) ok = false;
    if (ok) {
        AddMipmaps(img);
    } else {
        LOGE("texture pack: %s did not load", Utf8(path).c_str());
    }
    std::lock_guard l(g.lock);
    if (revision != g.revision) return;
    if (ok) {
        g.loaded[key] = std::move(img);
    } else {
        g.loaded[key] = std::nullopt;
    }
}

#if defined(XBE_APPLE)
// LOCAL (ETM): the HD pack built into the app (hd.pack, scripts/apple/bake_hd_pack.sh): ASTC images with their whole mip
// chains, mapped read-only. Loose files in textures/replacement win over it: a player's own images come first.
struct PackHeader {
    char magic[8];
    uint32_t count, alias_count;
    uint64_t index_offset, alias_offset;
};
struct PackEntry {  // sorted by key
    uint64_t key, offset;
    uint32_t size;
    uint16_t width, height;
    uint8_t block, levels;
    uint16_t pad;
    uint32_t pad2;
};
struct PackAlias {  // sorted by tail_key
    uint64_t tail_key, key;
};
static_assert(sizeof(PackHeader) == 32 && sizeof(PackEntry) == 32 && sizeof(PackAlias) == 16);

struct BuiltIn {
    const uint8_t* base = nullptr;
    size_t size = 0;
    std::span<const PackEntry> entries;
    std::span<const PackAlias> aliases;
};
BuiltIn g_builtin;
std::once_flag g_builtin_once;

void OpenBuiltIn() {
    const fs::path path = app::ResourceDir() / "hd.pack";
    const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    struct stat st{};
    void* p = MAP_FAILED;
    if (fd >= 0) {
        if (fstat(fd, &st) == 0 && size_t(st.st_size) >= sizeof(PackHeader))
            p = mmap(nullptr, size_t(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
    }
    if (p == MAP_FAILED) {
        LOGR("texture pack: no built-in pack");
        return;
    }
    const size_t size = size_t(st.st_size);
    const auto* base = static_cast<const uint8_t*>(p);
    PackHeader h;
    std::memcpy(&h, base, sizeof(h));
    const bool ok = std::memcmp(h.magic, "ETMHDPK1", 8) == 0 && h.index_offset % alignof(PackEntry) == 0 &&
                    h.alias_offset % alignof(PackAlias) == 0 && h.index_offset <= size &&
                    uint64_t(h.count) * sizeof(PackEntry) <= size - h.index_offset && h.alias_offset <= size &&
                    uint64_t(h.alias_count) * sizeof(PackAlias) <= size - h.alias_offset;
    if (!ok) {
        munmap(p, size);
        LOGR("texture pack: no built-in pack (%s is damaged)", Utf8(path).c_str());
        return;
    }
    madvise(p, size, MADV_RANDOM);  // one image at a time, no read-ahead past it
    g_builtin.base = base;
    g_builtin.size = size;
    g_builtin.entries = {reinterpret_cast<const PackEntry*>(base + h.index_offset), h.count};
    g_builtin.aliases = {reinterpret_cast<const PackAlias*>(base + h.alias_offset), h.alias_count};
    LOGR("texture pack: built-in, %u images, %u tail keys", h.count, h.alias_count);
}

const PackEntry* BuiltInEntry(uint64_t key) {
    auto it = std::lower_bound(g_builtin.entries.begin(), g_builtin.entries.end(), key,
                               [](const PackEntry& e, uint64_t k) { return e.key < k; });
    return it != g_builtin.entries.end() && it->key == key ? &*it : nullptr;
}

// the key of an image the game overwrote the first bytes of, 0 for none
uint64_t BuiltInAlias(uint64_t tail) {
    auto it = std::lower_bound(g_builtin.aliases.begin(), g_builtin.aliases.end(), tail,
                               [](const PackAlias& a, uint64_t t) { return a.tail_key < t; });
    return it != g_builtin.aliases.end() && it->tail_key == tail ? it->key : 0;
}

// off the render thread: reading the mapping pages the image in from storage
void LoadBuiltIn(uint64_t key, const PackEntry* e, uint32_t revision) {
    Image img;
    img.format = e->block == 4 ? kFormatAstc4x4 : kFormatAstc6x6;
    img.width = e->width;
    img.height = e->height;
    bool ok = (e->block == 4 || e->block == 6) && e->levels && e->offset <= g_builtin.size &&
              e->size <= g_builtin.size - e->offset;
    size_t at = 0;
    for (uint32_t l = 0; ok && l < e->levels; l++) {
        const LevelShape s = Shape(img.format, std::max(img.width >> l, 1u), std::max(img.height >> l, 1u));
        const size_t bytes = size_t(s.pitch) * s.rows;
        if (at + bytes > e->size) {
            ok = false;
            break;
        }
        const uint8_t* src = g_builtin.base + e->offset + at;
        img.levels.push_back({std::vector<uint8_t>(src, src + bytes), s.pitch});
        at += bytes;
    }
    if (!ok) LOGE("texture pack: built-in image %016llx is damaged", static_cast<unsigned long long>(key));
    std::lock_guard l(g.lock);
    if (revision != g.revision) return;
    if (ok) {
        g.loaded[key] = std::move(img);
    } else {
        g.loaded[key] = std::nullopt;
    }
}
#endif

Image Decode(const TextureDesc& d, const uint8_t* guest, const uint32_t* palette) {
    Image img;
    img.format = UploadFormat(Format(d.format).host);
    img.width = d.width;
    img.height = d.height;
    img.levels.resize(d.levels);
    for (uint32_t l = 0; l < d.levels; l++) {
        Level& level = img.levels[l];
        DecodeLevel(d, l, 0, guest, palette, level.px, level.pitch);
    }
    return img;
}

// the settings into g.set; false when none changed
bool LatchSettings() {
    const app::Settings& s = app::Get();
    Latched now{s.custom_textures, s.dump_textures, s.texture_dump_format};
    // LOCAL (ETM): env overrides, ETM_TEXTURE_DUMP=1 dumps, ETM_TEXTURE_REPLACE=0 turns the pack off
    if (const char* v = std::getenv("ETM_TEXTURE_DUMP")) now.dumping = std::strcmp(v, "0") != 0;
    if (const char* v = std::getenv("ETM_TEXTURE_REPLACE")) now.replacing = std::strcmp(v, "0") != 0;
    if (now == g.set) return false;
    g.set = now;
    fs::path root = app::ExeDir() / "textures";
    g.pack_dir = root / "replacement";
    if (now.dumping) {
        g.dump_dir = root / "dumps";
        std::error_code ec;
        fs::create_directories(g.dump_dir, ec);
        fs::create_directories(g.pack_dir, ec);  // ready for the edited images
        LOGR("texture dump: %s into %s", now.format == kDumpDds ? "DDS" : "PNG", Utf8(g.dump_dir).c_str());
    }
    // a texture dumped in the other format is dumped again
    std::lock_guard l(g.lock);
    g.dumped.clear();
    return true;
}

#if !defined(_WIN32)
void EnsureWatch() {}

// every kWatchRetry presents: the folder's files counted and their latest time; a difference is a change, the first
// look lists the pack at once
void NoteFolderChange(Clock::time_point now) {
    if (g.watch_tries++ % kWatchRetry) return;
    size_t count = 0;
    fs::file_time_type latest{};
    std::error_code ec;
    if (fs::is_directory(g.pack_dir, ec)) {
        latest = fs::last_write_time(g.pack_dir, ec);
        fs::recursive_directory_iterator it(g.pack_dir, ec);
        for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            count++;
            std::error_code tec;
            latest = std::max(latest, it->last_write_time(tec));
        }
    }
    if (!g.looked) {
        g.looked = true;
        g.seen_count = count;
        g.seen_time = latest;
        g.changed = Clock::time_point{};
        return;
    }
    if (count == g.seen_count && latest == g.seen_time) return;
    g.seen_count = count;
    g.seen_time = latest;
    g.changed = now;
}
#else
// the pack folder's change handle, tried again now and then while the folder is missing; once made the pack is
// listed at once
void EnsureWatch() {
    if (g.watch != INVALID_HANDLE_VALUE || g.watch_tries++ % kWatchRetry) return;
    g.watch = FindFirstChangeNotificationW(g.pack_dir.c_str(), TRUE, kPackChanges);
    if (g.watch != INVALID_HANDLE_VALUE) g.changed = Clock::time_point{};
}

void NoteFolderChange(Clock::time_point now) {
    if (g.watch == INVALID_HANDLE_VALUE || WaitForSingleObject(g.watch, 0) != WAIT_OBJECT_0) return;
    g.changed = now;
    if (FindNextChangeNotification(g.watch)) return;
    FindCloseChangeNotification(g.watch);  // the folder went away
    g.watch = INVALID_HANDLE_VALUE;
}
#endif

// lists the pack once its folder is watched, then again once its files changed and settled; true when listed
bool UpdatePackFiles() {
    Clock::time_point now = Clock::now();
    EnsureWatch();
    NoteFolderChange(now);
    if (!g.changed || now - *g.changed < kSettle) return false;
    g.changed.reset();
    ListPack(g.pack_dir);
    std::lock_guard l(g.lock);
    g.revision++;
    g.asked.clear();
    g.loaded.clear();
    return true;
}

}  // namespace

// LOCAL (ETM) QA 2026-12-17: replace hit counter, so a run can prove pack images are really bound
namespace {
std::atomic<uint32_t> g_hits{0};
std::atomic<uint32_t> g_tail_hits{0};  // found by tail key, the first bytes having been overwritten
std::unordered_set<uint64_t> g_hit_keys;  // under g.lock
uint32_t g_hits_logged = 0;
Clock::time_point g_hits_at{};
}  // namespace

bool Update() {
#if defined(XBE_APPLE)
    std::call_once(g_builtin_once, OpenBuiltIn);
#endif
    bool changed = LatchSettings();
    bool reloaded = g.set.replacing && UpdatePackFiles();
    if (changed || reloaded) g.generation++;
    Clock::time_point now = Clock::now();
    uint32_t hits = g_hits.load();
    if (hits != g_hits_logged && now - g_hits_at > std::chrono::seconds(5)) {
        size_t distinct = 0;
        {
            std::lock_guard l(g.lock);
            distinct = g_hit_keys.size();
        }
#if defined(XBE_APPLE)
        LOGR("texture pack: %u replacements bound so far (%zu distinct of %zu pack images), %u by tail key",
             hits, distinct, g.files.size() + g_builtin.entries.size(), g_tail_hits.load());
#else
        LOGR("texture pack: %u replacements bound so far (%zu distinct of %zu pack images), %u by tail key",
             hits, distinct, g.files.size(), g_tail_hits.load());
#endif
        g_hits_logged = hits;
        g_hits_at = now;
    }
    return reloaded;
}

uint32_t Generation() { return g.generation; }

#if defined(XBE_APPLE)
bool Replacing() { return g.set.replacing && (!g.files.empty() || !g_builtin.entries.empty()); }
#else
bool Replacing() { return g.set.replacing && !g.files.empty(); }
#endif

uint64_t Key(const TextureDesc& d, const FormatInfo& fi, const uint8_t* guest, const uint32_t* palette) {
    if (!Replacing() && !g.set.dumping) return 0;
    // cube maps, volumes and depth stay the console's; linear ones are movie frames and the game's own copies
    if (d.cube || d.depth > 1 || d.linear || UploadFormat(fi.host) == DXGI_FORMAT_UNKNOWN) return 0;
    uint32_t shape[] = {d.format, d.width, d.height};
    uint64_t key = Hash(guest, LevelSize(d, 0), Hash(shape, sizeof(shape)));
    if (palette) key = Hash(palette, kPaletteBytes, key);
    size_t bytes = LevelSize(d, 0);
#if defined(XBE_APPLE)
    // LOCAL (ETM): the loose files' aliases first, then the built-in pack's
    if (Replacing() && !palette && bytes >= kTailMin && (!g.aliases.empty() || !g_builtin.aliases.empty()) &&
        !g.files.count(key) && !BuiltInEntry(key)) {
        const uint64_t tail = Hash(guest + kTailSkip, bytes - kTailSkip, Hash(shape, sizeof(shape)));
        auto it = g.aliases.find(tail);
        const uint64_t k = it != g.aliases.end() ? it->second : BuiltInAlias(tail);
        if (k) {
            g_tail_hits++;
            return k;
        }
    }
#else
    if (Replacing() && !palette && bytes >= kTailMin && !g.aliases.empty() && !g.files.count(key)) {
        auto it = g.aliases.find(Hash(guest + kTailSkip, bytes - kTailSkip, Hash(shape, sizeof(shape))));
        if (it != g.aliases.end()) {
            g_tail_hits++;
            return it->second;
        }
    }
#endif
    return key ? key : 1;
}

void Dump(uint64_t key, const TextureDesc& d, const uint8_t* guest, const uint32_t* palette) {
    if (!key || !g.set.dumping || g.files.count(key)) return;
    {
        std::lock_guard l(g.lock);
        if (!g.dumped.insert(key).second) return;
    }
    bool dds = g.set.format == kDumpDds;
    fs::path path = g.dump_dir / DumpName(key, d, dds ? "dds" : "png");
    std::string scene;
    {
        std::lock_guard l(g_scene_lock);
        scene = g_scene;
    }
    double seen = std::chrono::duration<double>(Clock::now() - g_start).count();
    fs::path dir = g.dump_dir;
    Post([path, dds, dir, key, d, scene, seen, img = Decode(d, guest, palette)] {
        std::error_code ec;
        // across runs: a file already there is left alone and not listed twice
        if (!fs::exists(path, ec)) AppendIndex(dir, key, d, scene, seen);
        if (dds) {
            WriteDds(path, img);
        } else {
            WritePng(path, img);
        }
    });
}

void SetScene(const char* name) {
    std::lock_guard l(g_scene_lock);
    g_scene = name && *name ? name : "unknown";
}

Lookup Take(uint64_t key, Image& out) {
    auto file = g.files.find(key);
#if defined(XBE_APPLE)
    const PackEntry* builtin = file == g.files.end() ? BuiltInEntry(key) : nullptr;
    if (!g.set.replacing || (file == g.files.end() && !builtin)) return Lookup::None;
#else
    if (!g.set.replacing || file == g.files.end()) return Lookup::None;
#endif
    uint32_t revision = 0;
    {
        std::lock_guard l(g.lock);
        auto it = g.loaded.find(key);
        if (it != g.loaded.end()) {
            if (!it->second) return Lookup::None;
            out = std::move(*it->second);
            g.loaded.erase(it);
            // the next ask loads it again: a swapped in renderer or a texture made anew
            g.asked.erase(key);
            g_hit_keys.insert(key);  // LOCAL (ETM) QA: hit counter
            g_hits++;
            return Lookup::Ready;
        }
        if (!g.asked.insert(key).second) return Lookup::Loading;
        revision = g.revision;
    }
#if defined(XBE_APPLE)
    if (builtin) {
        Post([key, builtin, revision] { LoadBuiltIn(key, builtin, revision); });
        return Lookup::Loading;
    }
#endif
    Post([key, path = file->second, revision] { Load(key, path, revision); });
    return Lookup::Loading;
}

}  // namespace gpu::texturedumper
