#pragma once
// LOCAL (ETM): what the launcher's Load the game file window does: look at the chosen file, compare every file on it with
// the fingerprints of the right disc, then build the game code. On its own thread; the launcher draws Get()'s snapshot.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace app {

struct DiscFile {
    const char* path;
    uint32_t size;
    uint64_t sha;  // the first 8 bytes of its SHA-1
};
extern const DiscFile kDiscFiles[];  // in disc order, src/common/game_manifest.cpp
extern const size_t kDiscFileCount;

namespace setup {

enum class Mark { Waiting, Running, Done, Failed };
struct Line {
    Mark mark = Mark::Waiting;
    float fraction = 0;
    std::string text;
};
struct Snapshot {
    bool busy = false;
    bool ready = false;  // every step went through
    Line file, integrity, prepare;
};

void Choose(const std::filesystem::path& path);  // all three steps; the choice is kept once its files are checked
void Check(const std::filesystem::path& path);   // the same for the game already in use
void Prepare(const std::filesystem::path& path); // only the game code, after an update
void Cancel();                                   // asks; busy goes false when it has stopped
void Stop();                                     // cancels and waits
void Reset();                                    // forgets the last run's result
Snapshot Get();
int RunPrepare();  // RecompLauncher Easy Setup: --prepare --game <disc>, no window; 0 = ready

}  // namespace setup
}  // namespace app
