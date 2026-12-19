#pragma once
#include <windows.h>
#include <string>

// The player's loudness levelling: a track's loudness, from its ReplayGain / R128 tag when it
// has one, else estimated from a dozen 3-second excerpts (all of a short track), decoded
// apart from playback. Kept per file (path, size, last write) between sessions. Run on the
// player's pool. The result is posted to `notify` as `msg` with lParam a LoudnessNote* (the
// window deletes it).
struct LoudnessNote {
    std::wstring path;
    double lufs;                    // not finite: couldn't be measured (no audio it can decode, silence)
};

// `urgent`: ahead of those waiting (the track starting now); others: in order, a few kept
void loudness_request(HWND notify, UINT msg, const std::wstring& path, bool urgent);
// the requests not yet measured dropped (the player closes)
void loudness_cancel();
// the file the loudness kept between sessions is in (read at its first use, written off the UI thread)
void loudness_keep_in(const std::wstring& file);
