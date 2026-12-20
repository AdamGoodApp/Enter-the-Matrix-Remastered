#pragma once
// iOS: the game file chosen in Files outside the app's folder, kept through a security-scoped bookmark
#include <filesystem>
#include <string>

namespace platform {

// the bookmarked file or folder (game_bookmark.bin in the app's folder) with access started; empty when it cannot be
// resolved
std::filesystem::path ResolveGameBookmark();
// path inside the bookmarked item: rest is its part below it, empty for the item itself; false outside it
bool InGameBookmark(const std::filesystem::path& path, std::string& rest);

}  // namespace platform
