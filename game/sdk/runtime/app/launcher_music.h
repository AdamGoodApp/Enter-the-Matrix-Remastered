// LOCAL (ETM): the launcher's music, see launcher_music.cpp
#pragma once

namespace app::launcher {
bool HaveMusic();          // launcher\music.mp3 is there
void StartMusic(bool on);  // on false: loaded, but silent until MusicOn(true)
void MusicOn(bool on);     // fades in or out
void StopMusic();          // fades out, then returns (under half a second)
}  // namespace app::launcher
