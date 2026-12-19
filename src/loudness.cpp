#include "loudness.h"
#include "media.h"
#include "mediadata.h"
#include "mediainfo.h"
#include "ini.h"
#include "playlist.h"
#include <algorithm>
#include <cmath>
#include <deque>
#include <mutex>

namespace {

// (the cancel flag is looked at between the reads: a shutdown doesn't wait for a whole track)
double measure(const std::wstring& path, const std::atomic<bool>& cancelled) {
    // (Media Foundation loaded first: before that, a decoder opens nothing)
    if (!media_available(nullptr)) return NAN;
    AudioDecoder dec;
    if (!dec.open(path, 0)) return NAN;
    const unsigned ch = dec.channels(), rate = dec.rate();
    LoudnessMeter meter(rate, ch);
    std::vector<float> buf;
    LONGLONG ts = 0;
    auto take = [&](size_t frames) {          // the next `frames` frames into the meter
        size_t got = 0;
        while (got < frames) {
            if (cancelled) return false;
            buf.clear();
            if (!dec.read(buf, &ts)) return false;
            size_t n = buf.size() / ch;
            meter.add(buf.data(), n);
            got += n;
        }
        return true;
    };
    const int kExcerpts = 12;
    const LONGLONG kExcerpt = 30000000, dur = dec.duration();     // 3 s
    if (dur <= 0) {
        take((size_t)rate * 120);               // of unknown length (a stream...): its first two minutes
    } else if (dur <= kExcerpt * kExcerpts * 2) {
        take((size_t)rate * 600);               // short: all of it (10 min at most)
    } else {
        // spread over the track, its first and last 5 % left out (intro, fade-out)
        for (int k = 0; k < kExcerpts; ++k) {
            LONGLONG at = dur / 20 + (dur * 9 / 10 - kExcerpt) * k / (kExcerpts - 1);
            if (cancelled || !dec.seek(at)) break;
            meter.cut();
            if (!take((size_t)rate * 3)) break;
        }
    }
    return cancelled ? NAN : meter.lufs();      // (cancelled: not a measure to keep)
}

// the file's stamp (size, last write) and the LUFS kept for it: the cache (its file read at the
// first use; a new one written by the writer, off the UI thread)
const size_t kCacheMax = 5000;
std::mutex s_cacheMx;
std::wstring s_cacheFile;                   // empty: not kept
std::vector<FileMemo> s_cache;              // value: LUFS in thousandths
bool s_cacheRead = false;

// (under s_cacheMx)
void cache_read_locked() {
    if (s_cacheRead) return;
    s_cacheRead = true;
    std::string raw;
    if (!s_cacheFile.empty() && media_read_file(s_cacheFile, raw, (size_t)8 << 20))
        s_cache = memo_parse(ini_decode(raw), L"loudness");
}

void cache_put(const std::wstring& path, unsigned long long size, long long written, double lufs) {
    std::wstring file, text;
    {
        std::lock_guard<std::mutex> lk(s_cacheMx);
        cache_read_locked();
        memo_put(s_cache, FileMemo{ path, size, written, std::llround(lufs * 1000), media_now_stamp() }, kCacheMax);
        file = s_cacheFile;
        if (file.empty()) return;
        text = memo_serialize(s_cache, L"loudness");
    }
    media_write_later(file, std::move(text), false);
}

// the LUFS of `path` as it is known: kept from before, from its tag, else measured (NaN: none)
double loudness_known(const std::wstring& path, const std::atomic<bool>& cancelled) {
    unsigned long long size = 0;
    long long written = 0;
    bool stamped = media_file_stamp(path, size, written);
    if (stamped) {
        std::lock_guard<std::mutex> lk(s_cacheMx);
        cache_read_locked();
        if (const FileMemo* m = memo_find(s_cache, path, size, written)) return (double)m->value / 1000.0;
    }
    double lufs = NAN;
    if (!media_loudness_tag(path, lufs)) lufs = measure(path, cancelled);
    if (stamped && std::isfinite(lufs)) cache_put(path, size, written, lufs);
    return lufs;
}

// two lanes: the track about to play (urgent) isn't held up behind the next one's measuring
// (a long file, one on a slow share). One pool job per request, which takes the lane's
// first entry: a cancelled one drops its result
struct Job { HWND notify; UINT msg; std::wstring path; };
std::mutex s_mx;
std::deque<Job> s_lanes[2];                 // [0] urgent, [1] the next tracks

void measure_next(int lane, const std::atomic<bool>& cancelled) {
    Job job;
    {
        std::lock_guard<std::mutex> lk(s_mx);
        if (s_lanes[lane].empty()) return;
        job = std::move(s_lanes[lane].front());
        s_lanes[lane].pop_front();
    }
    if (cancelled) return;
    double lufs = loudness_known(job.path, cancelled);
    // (not measured: nothing posted, so the player doesn't keep a NaN for the track for good)
    if (cancelled || std::isnan(lufs)) return;
    auto* note = new LoudnessNote{ job.path, lufs };
    if (!PostMessageW(job.notify, job.msg, 0, (LPARAM)note)) delete note;
}

} // namespace

void loudness_request(HWND notify, UINT msg, const std::wstring& path, bool urgent) {
    const int lane = urgent ? 0 : 1;
    {
        std::lock_guard<std::mutex> lk(s_mx);
        for (auto& l : s_lanes)
            l.erase(std::remove_if(l.begin(), l.end(), [&](const Job& j) { return j.path == path; }), l.end());
        if (urgent) s_lanes[0].push_front({ notify, msg, path });
        else s_lanes[1].push_back({ notify, msg, path });
        // (skipping through tracks: the first and the latest matter, those between go)
        while (s_lanes[lane].size() > 4) s_lanes[lane].erase(s_lanes[lane].begin() + 1);
    }
    // (the next tracks: one at a time, so they can't crowd the share; the current one never waits)
    media_pool().submit([lane](const std::atomic<bool>& cancelled) { measure_next(lane, cancelled); },
                        urgent ? PoolLane::Urgent : PoolLane::Normal);
}

void loudness_cancel() {
    std::lock_guard<std::mutex> lk(s_mx);
    s_lanes[0].clear();
    s_lanes[1].clear();
}

void loudness_keep_in(const std::wstring& file) {
    std::lock_guard<std::mutex> lk(s_cacheMx);
    if (file == s_cacheFile) return;
    s_cacheFile = file;
    s_cacheRead = false;
    s_cache.clear();
}
