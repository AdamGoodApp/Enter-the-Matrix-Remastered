// LOCAL (ETM): see game_setup.h
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#if defined(_WIN32)
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#else
#include <CommonCrypto/CommonDigest.h>
#endif

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "app/app.h"
#include "app/game_setup.h"
#include "core/log.h"
#include "kernel/disc.h"
#include "platform/os.h"

namespace app::setup {

namespace {

namespace fs = std::filesystem;

std::mutex g_lock;
Snapshot g_state;
std::thread g_thread;
std::atomic<bool> g_cancel{false};

void Set(Line Snapshot::*line, Mark mark, std::string text, float fraction = 0) {
    std::lock_guard lock(g_lock);
    g_state.*line = {mark, fraction, std::move(text)};
}

std::string Count(uint64_t n) {  // 2,140
    std::string s = std::to_string(n);
    for (int i = int(s.size()) - 3; i > 0; i -= 3) s.insert(size_t(i), ",");
    return s;
}

#if !defined(_WIN32)
// one SHA-1 at a time, through CommonCrypto
class Sha {
public:
    bool Begin() { return CC_SHA1_Init(&ctx_) == 1; }
    bool Add(uint8_t* data, uint32_t size) { return CC_SHA1_Update(&ctx_, data, size) == 1; }
    uint64_t End() {
        uint8_t d[CC_SHA1_DIGEST_LENGTH] = {};
        CC_SHA1_Final(d, &ctx_);
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v = v << 8 | d[i];
        return v;
    }

private:
    CC_SHA1_CTX ctx_{};
};
#else
// one SHA-1 at a time, through Windows: it uses the processor's own instructions
class Sha {
public:
    Sha() { BCryptOpenAlgorithmProvider(&alg_, BCRYPT_SHA1_ALGORITHM, nullptr, 0); }
    ~Sha() {
        if (hash_) BCryptDestroyHash(hash_);
        if (alg_) BCryptCloseAlgorithmProvider(alg_, 0);
    }
    bool Begin() {
        if (hash_) BCryptDestroyHash(hash_);
        hash_ = nullptr;
        return alg_ && BCryptCreateHash(alg_, &hash_, nullptr, 0, nullptr, 0, 0) >= 0;
    }
    bool Add(uint8_t* data, uint32_t size) { return BCryptHashData(hash_, data, size, 0) >= 0; }
    uint64_t End() {
        uint8_t d[20] = {};
        BCryptFinishHash(hash_, d, sizeof d, 0);
        uint64_t v = 0;
        for (int i = 0; i < 8; i++) v = v << 8 | d[i];
        return v;
    }

private:
    BCRYPT_ALG_HANDLE alg_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};
#endif

// every file of the disc against its fingerprint; false when one is missing or damaged, or when cancelled
bool Integrity(const fs::path& path) {
    const bool folder = IsGameFolder(path);
    const fs::path dir = GameFolderOf(path);
    kernel::Disc disc;
    std::string error;
    if (!folder && !disc.Open(path, error)) {
        Set(&Snapshot::integrity, Mark::Failed, "The disc image can no longer be read: " + error + ".");
        return false;
    }
    uint64_t total = 0, done = 0;
    for (size_t i = 0; i < kDiscFileCount; i++) total += kDiscFiles[i].size;
    std::vector<uint8_t> buffer(4 << 20);
    Sha sha;
    size_t bad = 0;
    std::string first;
    for (size_t i = 0; i < kDiscFileCount; i++) {
        const DiscFile& want = kDiscFiles[i];
        const char* wrong = nullptr;
        const kernel::Disc::Entry* entry = folder ? nullptr : disc.Find(want.path);
        std::ifstream file;
        uint64_t size = 0;
        if (folder) {
            std::error_code ec;
            size = fs::file_size(dir / want.path, ec);
            if (ec) wrong = "missing";
            else file.open(dir / want.path, std::ios::binary);
        } else if (!entry || entry->dir) {
            wrong = "missing";
        } else {
            size = entry->size;
        }
        if (!wrong && size != want.size) wrong = "the wrong size";
        if (!wrong && !sha.Begin()) {
            Set(&Snapshot::integrity, Mark::Failed, "Windows could not start the check.");
            return false;
        }
        uint64_t at = 0;
        while (!wrong && at < want.size) {
            if (g_cancel) {
                Set(&Snapshot::integrity, Mark::Waiting, "Stopped.");
                return false;
            }
            const uint32_t len = uint32_t(std::min<uint64_t>(buffer.size(), want.size - at));
            uint32_t got = 0;
            if (folder) {
                file.read(reinterpret_cast<char*>(buffer.data()), len);
                got = uint32_t(file.gcount());
            } else {
                got = disc.Read(*entry, at, buffer.data(), len);
            }
            if (got != len || !sha.Add(buffer.data(), len)) {
                wrong = "unreadable";
                break;
            }
            at += len;
            Set(&Snapshot::integrity, Mark::Running,
                "Checking file " + Count(i + 1) + " of " + Count(kDiscFileCount) + (bad ? ", " + Count(bad) + " bad so far" : ""),
                float(double(done + at) / double(total)));
        }
        if (!wrong && sha.End() != want.sha) wrong = "damaged";
        done += want.size;
        if (wrong) {
            LOGW("game setup: %s is %s", want.path, wrong);
            if (!bad++) first = std::string(want.path) + " is " + wrong;
        }
    }
    if (bad) {
        Set(&Snapshot::integrity, Mark::Failed,
            Count(bad) + " of " + Count(kDiscFileCount) + " files are bad (" + first + (bad > 1 ? ", and others" : "") +
                "). Copy your disc again. The full list is in the logs folder.", 1);
        return false;
    }
    LOGR("game setup: all %zu files are right", kDiscFileCount);
    Set(&Snapshot::integrity, Mark::Done, "All " + Count(kDiscFileCount) + " files match the original disc.", 1);
    return true;
}

bool Code(const fs::path& path) {
    GameFiles game;
    if (!ReadGame(path, game)) {
        Set(&Snapshot::prepare, Mark::Failed, "The game file can no longer be read.");
        return false;
    }
    if (GameCodeCurrent(game)) {
#if defined(XBE_APPLE)
        Set(&Snapshot::prepare, Mark::Done, "Built into this app.", 1);
#else
        Set(&Snapshot::prepare, Mark::Done, "Already prepared for this PC.", 1);
#endif
        return true;
    }
    Set(&Snapshot::prepare, Mark::Running, "Starting...");
    std::string error;
    const bool ok = BuildGameCode(game, error);
    if (ok) Set(&Snapshot::prepare, Mark::Done, "The game is prepared for this PC.", 1);
    else if (g_cancel) Set(&Snapshot::prepare, Mark::Waiting, "Stopped. What is done so far is kept.");
    else Set(&Snapshot::prepare, Mark::Failed, error);
    return ok;
}

bool Run(const fs::path& path, bool integrity, bool remember) {
    Set(&Snapshot::file, Mark::Running, "Looking at " + PathText(path.filename()) + "...");
    const GameProbe probe = CheckGamePath(path);
    Set(&Snapshot::file, probe.state == 1 ? Mark::Done : Mark::Failed, probe.state == 1 ? probe.name : probe.detail, 1);
    if (probe.state != 1) return false;
    if (integrity && !Integrity(path)) return false;
    if (g_cancel) return false;
    if (remember && !RememberGamePath(path)) {
        Set(&Snapshot::file, Mark::Failed, "The choice could not be saved. Move the port to a folder you can write to, such as Documents.");
        return false;
    }
    return Code(path);
}

void Begin(const fs::path& path, bool integrity, bool remember) {
    Stop();
    {
        std::lock_guard lock(g_lock);
        g_state = {};
        g_state.busy = true;
        if (!integrity) g_state.integrity.text = "Not needed now.";
    }
    g_cancel = false;
    CancelGameCode(false);
    g_thread = std::thread([=] {
        os::KeepAwake(true);  // no sleep while it works
        const bool ok = Run(path, integrity, remember);
        os::KeepAwake(false);
        LOGR("game setup: %s", ok ? "ready" : g_cancel ? "stopped" : "not ready");
        std::lock_guard lock(g_lock);
        g_state.busy = false;
        g_state.ready = ok;
    });
}

}  // namespace

void Choose(const fs::path& path) { Begin(path, true, true); }
void Check(const fs::path& path) { Begin(path, true, false); }
void Prepare(const fs::path& path) { Begin(path, false, false); }

void Cancel() {
    g_cancel = true;
    CancelGameCode();
}

void Stop() {
    if (!g_thread.joinable()) return;
    Cancel();
    g_thread.join();
}

void Reset() {
    Stop();
    std::lock_guard lock(g_lock);
    g_state = {};
}

Snapshot Get() {
    std::lock_guard lock(g_lock);
    Snapshot s = g_state;
    std::string text;
    float fraction = 0;
    if (s.busy && s.prepare.mark == Mark::Running && GameCodeProgress(text, fraction)) s.prepare = {Mark::Running, fraction, text};
    return s;
}

}  // namespace app::setup

#if defined(_WIN32)
// LOCAL (ETM): RecompLauncher's Easy Setup step: "EnterTheMatrix.exe --prepare --game <disc>", no window. Prints
// "progress <0..1> <text>" lines (UTF-8) and exits 0 when ready. A wrong disc: "wrong-input game <reason>", exit 1.
namespace app::setup {
namespace {
void Say(const std::string& line) {
    HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!out || out == INVALID_HANDLE_VALUE) return;
    std::string s = line + "\n";
    DWORD written = 0;
    WriteFile(out, s.data(), DWORD(s.size()), &written, nullptr);
}
std::wstring GameArgument() {
    const wchar_t* at = std::wcsstr(GetCommandLineW(), L"--game");
    if (!at) return {};
    at += 6;
    if (*at == L'=') at++;
    while (*at == L' ') at++;
    const wchar_t end = *at == L'"' ? (at++, L'"') : L' ';
    std::wstring path;
    while (*at && *at != end) path += *at++;
    return path;
}
}  // namespace

int RunPrepare() {
    const std::wstring game = GameArgument();
    if (game.empty()) {
        Say("The setup step was not given the game file.");
        return 1;
    }
    Choose(fs::path(game));
    Snapshot s;
    float shown = -1;
    std::string last;
    for (int i = 0, started = 0;; i++) {
        Sleep(200);
        s = Get();
        if (s.busy) started = 1;
        else if (started || i > 25) break;
        const Line& run = s.integrity.mark == Mark::Running ? s.integrity : s.prepare.mark == Mark::Running ? s.prepare : s.file;
        const float f = 0.05f + 0.55f * s.integrity.fraction + 0.40f * s.prepare.fraction;
        if (f - shown >= 0.01f || run.text != last) {
            shown = f;
            last = run.text;
            char buf[32];
            std::snprintf(buf, sizeof(buf), "progress %.2f ", std::min(f, 0.99f));
            Say(buf + (run.text.empty() ? std::string("Working") : run.text));
        }
    }
    Stop();  // the worker has finished; join it before the program ends
    if (s.ready) {
        Say("progress 1 Ready");
        return 0;
    }
    if (s.file.mark == Mark::Failed) Say("wrong-input game " + s.file.text);
    else Say(s.integrity.mark == Mark::Failed ? s.integrity.text : s.prepare.text);
    return 1;
}
}  // namespace app::setup
#endif
