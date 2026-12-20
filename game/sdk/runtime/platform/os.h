#pragma once
// The few operating system calls the shared runtime makes. Windows: each is an inline call of exactly the API the code
// called before. Apple: platform/apple/os_apple.mm.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstdlib>
#include <cwchar>
#endif

namespace os {

#if defined(_WIN32)

inline std::wstring WideAscii(const char* s) { return std::wstring(s, s + std::strlen(s)); }

inline void SleepMs(uint32_t ms) { ::Sleep(ms); }
inline FILE* Open(const std::filesystem::path& path, const char* mode) {
    return _wfopen(path.c_str(), WideAscii(mode).c_str());
}
inline int Seek64(FILE* f, int64_t offset, int whence) { return _fseeki64(f, offset, whence); }
inline bool Replace(const std::filesystem::path& tmp, const std::filesystem::path& dst) {
    return MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
}
inline void NameThread(const char* name) {
    using Fn = HRESULT(WINAPI*)(HANDLE, PCWSTR);
    static Fn set = reinterpret_cast<Fn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription")));
    if (set) set(GetCurrentThread(), WideAscii(name).c_str());
}
inline void SetEnv(const char* name, const char* value) { _putenv_s(name, value); }
inline std::filesystem::path EnvPath(const char* name) {
    const wchar_t* v = _wgetenv(WideAscii(name).c_str());
    return v ? std::filesystem::path(v) : std::filesystem::path();
}
inline void KeepAwake(bool on) { SetThreadExecutionState(on ? ES_CONTINUOUS | ES_SYSTEM_REQUIRED : ES_CONTINUOUS); }
inline bool ExtIs(const std::filesystem::path& path, const char* ext) {
    return _wcsicmp(path.extension().c_str(), WideAscii(ext).c_str()) == 0;
}
inline bool HasArg(const char* arg) { return std::wcsstr(GetCommandLineW(), WideAscii(arg).c_str()) != nullptr; }
inline void DebugBreak() { __debugbreak(); }

#else

void SetArgs(int argc, char** argv);  // main, first
void SleepMs(uint32_t ms);
FILE* Open(const std::filesystem::path& path, const char* mode);
int Seek64(FILE* f, int64_t offset, int whence);
bool Replace(const std::filesystem::path& tmp, const std::filesystem::path& dst);  // tmp flushed to disk first
void NameThread(const char* name);
void SetEnv(const char* name, const char* value);
std::filesystem::path EnvPath(const char* name);  // empty when unset
void KeepAwake(bool on);
bool ExtIs(const std::filesystem::path& path, const char* ext);  // ".png", any case
bool HasArg(const char* arg);
std::string ArgValue(const char* arg);  // the argument after arg, empty without
void DebugBreak();
std::string Narrow(const wchar_t* text);  // UTF-8
// message boxes over the app, from any thread (the main thread shows them)
void Alert(const std::string& text);
bool Confirm(const std::string& text);  // true: the player chose Yes

#endif

}  // namespace os
