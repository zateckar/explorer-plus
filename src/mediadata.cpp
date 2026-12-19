#include "mediadata.h"
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <map>
#include <thread>

static std::wstring lower(std::wstring s) {
    for (auto& c : s) c = (wchar_t)towlower(c);
    return s;
}

// ------------------------------------------------------------------
// album cover
// ------------------------------------------------------------------
bool is_image_name(const std::wstring& name) {
    size_t dot = name.rfind(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = lower(name.substr(dot + 1));
    for (const wchar_t* e : { L"jpg", L"jpeg", L"jfif", L"png", L"bmp", L"gif", L"webp", L"tif", L"tiff" })
        if (ext == e) return true;
    return false;
}

static int cover_rank(const std::wstring& name) {
    std::wstring s = lower(name);
    size_t dot = s.rfind(L'.');
    std::wstring stem = dot == std::wstring::npos ? s : s.substr(0, dot);
    if (stem == L"cover") return 0;
    if (stem == L"folder") return 1;
    if (stem == L"front") return 2;
    if (stem == L"album") return 3;
    if (stem.rfind(L"albumart", 0) == 0) return stem.find(L"large") != std::wstring::npos ? 4 : 5;
    return 6;                                   // any picture: the biggest
}

int pick_cover(const std::vector<ImageFile>& files) {
    int best = -1, bestRank = 99;
    unsigned long long bestSize = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        if (!is_image_name(files[i].name)) continue;
        int r = cover_rank(files[i].name);
        if (r < bestRank || (r == bestRank && files[i].size > bestSize)) {
            best = (int)i;
            bestRank = r;
            bestSize = files[i].size;
        }
    }
    return best;
}

// ------------------------------------------------------------------
// spectrogram
// ------------------------------------------------------------------
SpectrumMath::SpectrumMath(int fftSize, int sampleRate, int bands, double fmin, double fmax)
    : m_n(fftSize), m_rate(sampleRate > 0 ? sampleRate : 44100) {
    const double pi = 3.14159265358979323846;
    m_window.resize(m_n);
    for (int i = 0; i < m_n; ++i) m_window[i] = (float)(0.5 - 0.5 * std::cos(2 * pi * i / (m_n - 1)));
    m_buf.resize(m_n);
    m_mag.resize(m_n / 2 + 1);
    m_twiddle.resize(m_n / 2);
    for (int i = 0; i < m_n / 2; ++i) m_twiddle[i] = std::polar(1.0f, (float)(-2 * pi * i / m_n));
    int bits = 0;
    while ((1 << bits) < m_n) ++bits;
    m_rev.resize(m_n);
    for (int i = 0; i < m_n; ++i) {
        int r = 0;
        for (int b = 0; b < bits; ++b) if (i & (1 << b)) r |= 1 << (bits - 1 - b);
        m_rev[i] = r;
    }
    fmax = std::min(fmax, m_rate * 0.48);
    if (fmin >= fmax) fmin = fmax / 100;
    double hzPerBin = (double)m_rate / m_n;
    m_lo.resize(bands);
    m_hi.resize(bands);
    for (int b = 0; b < bands; ++b) {
        m_lo[b] = fmin * std::pow(fmax / fmin, (double)b / bands) / hzPerBin;
        m_hi[b] = fmin * std::pow(fmax / fmin, (double)(b + 1) / bands) / hzPerBin;
    }
}

double SpectrumMath::band_freq(int band) const {
    return std::sqrt(m_lo[band] * m_hi[band]) * m_rate / m_n;
}

void SpectrumMath::column(const float* samples, uint8_t* out) {
    for (int i = 0; i < m_n; ++i) m_buf[m_rev[i]] = { samples[i] * m_window[i], 0.0f };
    for (int len = 2; len <= m_n; len <<= 1) {
        int step = m_n / len;
        for (int i = 0; i < m_n; i += len)
            for (int k = 0; k < len / 2; ++k) {
                std::complex<float> t = m_twiddle[k * step] * m_buf[i + k + len / 2];
                m_buf[i + k + len / 2] = m_buf[i + k] - t;
                m_buf[i + k] += t;
            }
    }
    // a full-scale sine reads 0 dB: the Hann window halves the amplitude, the FFT sums n/2
    const float scale = 4.0f / m_n;
    for (int i = 0; i <= m_n / 2; ++i) m_mag[i] = std::abs(m_buf[i]) * scale;
    int last = m_n / 2;
    for (size_t b = 0; b < m_lo.size(); ++b) {
        double lo = m_lo[b], hi = m_hi[b];
        float v = 0;
        if (hi - lo < 1.0) {            // narrower than a bin: the spectrum at its centre
            double c = (lo + hi) / 2;
            int i = std::min((int)c, last - 1);
            double f = c - i;
            v = (float)(m_mag[i] * (1 - f) + m_mag[i + 1] * f);
        } else {
            for (int i = std::max(0, (int)std::ceil(lo)); i <= std::min(last, (int)hi); ++i) v = std::max(v, m_mag[i]);
        }
        double db = 20 * std::log10(std::max(v, 1e-9f));
        double t = (db + 80) / 80;
        out[b] = (uint8_t)std::lround(std::clamp(t, 0.0, 1.0) * 255);
    }
}

// ------------------------------------------------------------------
// visualizations
// ------------------------------------------------------------------
void SampleRing::reset(size_t capacity) {
    m_buf.assign(capacity, 0.0f);
    m_end = 0;
    m_held = 0;
}

void SampleRing::put(long long first, const float* s, size_t n) {
    const size_t cap = m_buf.size();
    if (!cap || !n) return;
    long long last = first + (long long)n;
    if (first < 0) {                                        // (before the start: not kept)
        if (last <= 0) return;
        s += -first;
        n = (size_t)last;
        first = 0;
    }
    if (last <= m_end - (long long)m_held) return;          // (older than all held)
    if (first < m_end - (long long)m_held || first > m_end + (long long)cap) {
        m_end = first;                                      // (a jump: from here on)
        m_held = 0;
    }
    while (m_end < first) {                                 // a gap: silence
        m_buf[(size_t)(m_end % (long long)cap)] = 0.0f;
        ++m_end;
        m_held = std::min(cap, m_held + 1);
    }
    for (long long i = std::max(first, m_end - (long long)m_held); i < last; ++i)
        m_buf[(size_t)(i % (long long)cap)] = s[i - first];
    if (last > m_end) {
        m_held = std::min(cap, m_held + (size_t)(last - m_end));
        m_end = last;
    }
}

size_t SampleRing::get(long long end, float* out, size_t n) const {
    const long long cap = (long long)m_buf.size(), oldest = m_end - (long long)m_held;
    size_t got = 0;
    for (size_t k = 0; k < n; ++k) {
        long long i = end - (long long)n + (long long)k;
        if (i >= oldest && i < m_end && i >= 0) { out[k] = m_buf[(size_t)(i % cap)]; ++got; }
        else out[k] = 0.0f;
    }
    return got;
}

float vis_level(float v255) {
    double db = v255 / 255.0 * 80 - 80;
    return (float)std::clamp((db + 62) / 50, 0.0, 1.0);
}

void vis_bars(const float* bands, int from, int to, float* bars, int n) {
    if (n <= 0) return;
    double span = (double)(to - from) / n;
    for (int k = 0; k < n; ++k) {
        double lo = from + span * k, hi = lo + span;
        float v = 0;
        if (span < 1.0) {                                   // (narrower than a band: between two)
            double c = (lo + hi) / 2 - 0.5;
            int i = std::clamp((int)std::floor(c), from, to - 1);
            int j = std::min(i + 1, to - 1);
            double f = std::clamp(c - i, 0.0, 1.0);
            v = (float)(bands[i] * (1 - f) + bands[j] * f);
        } else {
            for (int i = (int)lo; i < std::min(to, (int)std::ceil(hi)); ++i) v = std::max(v, bands[i]);
        }
        bars[k] = v;
    }
}

float band_db(const float* s, size_t n, size_t tail, unsigned rate, float hz, bool high) {
    if (!n || !rate) return -120;
    tail = std::clamp<size_t>(tail, 1, n);
    // (RBJ's cookbook: Butterworth, Q 0.707)
    const double pi = 3.14159265358979323846, w = 2 * pi * std::min<double>(hz, rate * 0.45) / rate;
    const double cw = std::cos(w), al = std::sin(w) / (2 * 0.70710678), a0 = 1 + al;
    const double b0 = (high ? (1 + cw) / 2 : (1 - cw) / 2) / a0, b1 = (high ? -(1 + cw) : 1 - cw) / a0, b2 = b0;
    const double a1 = -2 * cw / a0, a2 = (1 - al) / a0;
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0, sum = 0;
    for (size_t i = 0; i < n; ++i) {
        double x = s[i], y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1; x1 = x;
        y2 = y1; y1 = y;
        if (i >= n - tail) sum += y * y;
    }
    double ms = sum / (double)tail;
    return ms > 1e-12 ? (float)(10 * std::log10(ms)) : -120.f;
}

bool BeatDetector::update(float db, float dt) {
    dt = std::clamp(dt, 0.001f, 0.1f);
    // the level: the loudness under the peak of late (a quiet track as lively as a loud one)
    m_peak = std::max(db, m_peak - dt * 4);
    m_level = std::clamp((db - m_peak + 36) / 36, 0.f, 1.f);
    float lvl = m_level;
    if (!m_started) { m_started = true; m_avg = m_floor = lvl; }
    float thr = std::max(0.06f, 1.5f * m_dev);
    float rise = lvl - m_floor;                     // (over the lowest of the last ~50 ms)
    m_cool -= dt;
    m_since += dt;
    if (lvl < m_avg + thr * 0.5f || m_since > 0.4f) m_armed = true;
    bool beat = m_armed && m_cool <= 0 && lvl > m_avg + thr && rise > thr * 0.6f;
    if (beat) {
        m_armed = false;
        m_cool = 0.12f;
        m_since = 0;
    }
    m_punch = std::clamp((lvl - m_avg) / (thr * 2.5f), 0.f, 1.f);
    m_avg += (lvl - m_avg) * (1 - std::exp(-dt / 0.6f));
    m_dev += (std::fabs(lvl - m_avg) - m_dev) * (1 - std::exp(-dt / 1.5f));
    m_floor = std::min(lvl, m_floor + dt * 3);      // (follows down at once, up slowly: a slow swell isn't a beat)
    return beat;
}

// ------------------------------------------------------------------
// loudness
// ------------------------------------------------------------------
LoudnessMeter::LoudnessMeter(unsigned rate, unsigned channels) : m_channels(channels ? channels : 1) {
    const double pi = 3.14159265358979323846;
    double fs = rate ? rate : 48000;
    // BS.1770's two filters, designed for this rate (the standard lists 48 kHz only)
    {   // the head's high shelf, +4 dB above ~1.7 kHz
        double f0 = 1681.974450955533, G = 3.999843853973347, Q = 0.7071752369554196;
        double K = std::tan(pi * f0 / fs), Vh = std::pow(10.0, G / 20), Vb = std::pow(Vh, 0.4996667741545416);
        double a0 = 1 + K / Q + K * K;
        m_shelf = { (Vh + Vb * K / Q + K * K) / a0, 2 * (K * K - Vh) / a0, (Vh - Vb * K / Q + K * K) / a0,
                    2 * (K * K - 1) / a0, (1 - K / Q + K * K) / a0 };
    }
    {   // the RLB high pass at ~38 Hz
        double f0 = 38.13547087602444, Q = 0.5003270373238773;
        double K = std::tan(pi * f0 / fs), a0 = 1 + K / Q + K * K;
        m_highpass = { 1, -2, 1, 2 * (K * K - 1) / a0, (1 - K / Q + K * K) / a0 };
    }
    m_state.assign((size_t)m_channels * 4, 0.0);
    m_subLen = std::max<size_t>(1, (size_t)(fs / 10));
}

void LoudnessMeter::cut() {
    std::fill(m_state.begin(), m_state.end(), 0.0);
    m_subFill = 0;
    m_subSum = 0;
    m_recent.clear();
}

void LoudnessMeter::add(const float* x, size_t frames) {
    for (size_t f = 0; f < frames; ++f) {
        double sum = 0;
        for (unsigned c = 0; c < m_channels; ++c) {
            double* s = &m_state[(size_t)c * 4];
            double in = x[f * m_channels + c];
            // (transposed direct form II, one filter after the other)
            double y = m_shelf.b0 * in + s[0];
            s[0] = m_shelf.b1 * in - m_shelf.a1 * y + s[1];
            s[1] = m_shelf.b2 * in - m_shelf.a2 * y;
            double z = m_highpass.b0 * y + s[2];
            s[2] = m_highpass.b1 * y - m_highpass.a1 * z + s[3];
            s[3] = m_highpass.b2 * y - m_highpass.a2 * z;
            sum += z * z;
        }
        m_subSum += sum;
        if (++m_subFill < m_subLen) continue;
        double sub = m_subSum / (double)m_subLen;
        m_subFill = 0;
        m_subSum = 0;
        if (m_recent.size() == 3) {            // a full 400 ms: these three and this one
            m_blocks.push_back((m_recent[0] + m_recent[1] + m_recent[2] + sub) / 4);
            m_recent.erase(m_recent.begin());
        }
        m_recent.push_back(sub);
    }
}

double LoudnessMeter::lufs() const {
    auto level = [](double ms) { return -0.691 + 10 * std::log10(ms); };
    double sum = 0;
    size_t n = 0;
    for (double b : m_blocks)
        if (b > 0 && level(b) > -70) { sum += b; ++n; }
    if (!n) return -HUGE_VAL;
    double gate = level(sum / (double)n) - 10;
    sum = 0;
    n = 0;
    for (double b : m_blocks)
        if (b > 0 && level(b) > -70 && level(b) > gate) { sum += b; ++n; }
    return n ? level(sum / (double)n) : -HUGE_VAL;
}

double loudness_gain_db(double lufs, double target) {
    if (!std::isfinite(lufs)) return 0;
    return std::clamp(target - lufs, -20.0, 12.0);
}

// ------------------------------------------------------------------
// formats
// ------------------------------------------------------------------
std::wstring audio_format_name(unsigned long subtype) {
    switch (subtype) {
        case 0x0001: return L"PCM";
        case 0x0003: return L"PCM (float)";
        case 0x0050: return L"MPEG Audio";
        case 0x0055: return L"MP3";
        case 0x00FF: case 0x1600: case 0x1610: return L"AAC";
        case 0x0160: case 0x0161: return L"WMA";
        case 0x0162: return L"WMA Pro";
        case 0x0163: return L"WMA Lossless";
        case 0x2000: return L"Dolby Digital";
        case 0x2001: return L"DTS";
        case 0xA7FB87AF: return L"Dolby Digital Plus";
        case 0x704F: case 0x4F707573: return L"Opus";
        case 0xF1AC: return L"FLAC";
        case 0x6C61: case 0x63616C61: return L"ALAC";
        case 0x8D2FD10B: return L"Vorbis";
        case 0x7361: case 0x73616D72: return L"AMR";
        case 0x4D494449: return L"MIDI";                // (media.cpp's own labels, MCI's devices)
        case 0x43444441: return L"CD audio";
    }
    return {};
}

std::wstring fmt_sample_rate(unsigned hz) {
    if (!hz) return {};
    wchar_t b[32];
    if (hz % 1000 == 0) swprintf(b, 32, L"%u kHz", hz / 1000);
    else swprintf(b, 32, L"%.1f kHz", hz / 1000.0);
    return b;
}

std::wstring fmt_channels(unsigned n) {
    switch (n) {
        case 0: return {};
        case 1: return L"Mono";
        case 2: return L"Stereo";
        case 6: return L"5.1";
        case 8: return L"7.1";
    }
    return std::to_wstring(n) + L" channels";
}

std::wstring fmt_bitrate(unsigned bps) {
    if (!bps) return {};
    return std::to_wstring((bps + 500) / 1000) + L" kbps";
}

std::wstring fmt_file_size(unsigned long long b) {
    wchar_t s[32];
    if (b < 1024) swprintf(s, 32, L"%llu bytes", b);
    else if (b < 1024 * 1024) swprintf(s, 32, L"%.0f KB", b / 1024.0);
    else if (b < 1024ull * 1024 * 1024) swprintf(s, 32, L"%.1f MB", b / (1024.0 * 1024));
    else swprintf(s, 32, L"%.2f GB", b / (1024.0 * 1024 * 1024));
    return s;
}

// ------------------------------------------------------------------
// subtitles
// ------------------------------------------------------------------
static std::wstring trim(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n\xFEFF");
    if (a == std::wstring::npos) return {};
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::vector<std::wstring> split_lines(const std::wstring& text) {
    std::vector<std::wstring> lines;
    size_t i = 0;
    while (i <= text.size()) {
        size_t e = text.find(L'\n', i);
        if (e == std::wstring::npos) e = text.size();
        std::wstring l = text.substr(i, e - i);
        if (!l.empty() && l.back() == L'\r') l.pop_back();
        lines.push_back(std::move(l));
        i = e + 1;
    }
    return lines;
}

// "01:02:03,456", "02:03.456", "1:02:03.45" (hundredths) -> 100-ns units; -1: not a time
static long long sub_time(const std::wstring& s) {
    std::wstring t = trim(s);
    long long parts[3] = {}, frac = 0;
    int n = 0, fracDigits = 0, digits = 0;
    bool inFrac = false;
    for (wchar_t c : t) {
        if (c >= L'0' && c <= L'9') {
            if (inFrac) {
                if (fracDigits < 7) { frac = frac * 10 + (c - L'0'); ++fracDigits; }
            } else {
                if (digits >= 9) return -1;         // (no time has more: and no overflow)
                parts[n] = parts[n] * 10 + (c - L'0');
                ++digits;
            }
        } else if (c == L':' && !inFrac && digits && n < 2) {
            ++n;
            digits = 0;
        } else if ((c == L',' || c == L'.') && !inFrac && digits) {
            inFrac = true;
        } else {
            return -1;
        }
    }
    if (!digits || n < 1) return -1;
    long long sec = n == 2 ? parts[0] * 3600 + parts[1] * 60 + parts[2] : parts[0] * 60 + parts[1];
    for (int i = fracDigits; i < 7; ++i) frac *= 10;
    return sec * 10000000 + frac;
}

static void put_entity(std::wstring& out, const std::wstring& name) {
    if (name == L"amp") out += L'&';
    else if (name == L"lt") out += L'<';
    else if (name == L"gt") out += L'>';
    else if (name == L"quot") out += L'"';
    else if (name == L"apos") out += L'\'';
    else if (name == L"nbsp") out += L' ';
    else if (name.size() > 1 && name[0] == L'#') {
        unsigned long v = name[1] == L'x' || name[1] == L'X' ? wcstoul(name.c_str() + 2, nullptr, 16)
                                                            : wcstoul(name.c_str() + 1, nullptr, 10);
        if (v && v < 0x10000) out += (wchar_t)v;
    } else {
        out += L'&' + name + L';';
    }
}

// a SubRip / WebVTT cue's line: <i>, <font ...>, <c.yellow>, {\an8} taken out, entities read
static std::wstring srt_clean(const std::wstring& s) {
    std::wstring out;
    // (once a closing '>' or '}' isn't found, none is further on: not looked for again)
    bool noGt = false, noBrace = false;
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (c == L'<' && !noGt) {
            size_t e = s.find(L'>', i);
            if (e != std::wstring::npos) { i = e; continue; }
            noGt = true;
        } else if (c == L'{' && !noBrace && i + 1 < s.size() && s[i + 1] == L'\\') {
            size_t e = s.find(L'}', i);
            if (e != std::wstring::npos) { i = e; continue; }
            noBrace = true;
        } else if (c == L'&') {
            size_t e = s.substr(i, 9).find(L';');               // (looked for close by only)
            if (e != std::wstring::npos) e += i;
            if (e != std::wstring::npos) {
                put_entity(out, s.substr(i + 1, e - i - 1));
                i = e;
                continue;
            }
        }
        out += c;
    }
    return out;
}

// a SubStation line's text: {override blocks} and drawings ({\p1} .. {\p0}) taken out, \N
// and \n line breaks, \h a space
static std::wstring ass_clean(const std::wstring& s) {
    std::wstring out;
    bool drawing = false, noBrace = false;
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (c == L'{' && !noBrace) {
            size_t e = s.find(L'}', i);
            if (e == std::wstring::npos) noBrace = true;      // (none further on either)
            else {
                std::wstring block = s.substr(i, e - i);
                for (size_t p = block.find(L"\\p"); p != std::wstring::npos; p = block.find(L"\\p", p + 2))
                    if (p + 2 < block.size() && iswdigit(block[p + 2])) drawing = block[p + 2] != L'0';
                i = e;
                continue;
            }
        }
        if (drawing) continue;
        if (c == L'\\' && i + 1 < s.size()) {
            wchar_t d = s[i + 1];
            if (d == L'N' || d == L'n') { out += L'\n'; ++i; continue; }
            if (d == L'h') { out += L' '; ++i; continue; }
        }
        out += c;
    }
    return out;
}

static void add_cue(std::vector<SubtitleCue>& cues, long long start, long long end, std::wstring text) {
    // no empty lines, no blanks around them
    std::wstring joined;
    for (auto& l : split_lines(text)) {
        std::wstring t = trim(l);
        if (t.empty()) continue;
        if (!joined.empty()) joined += L'\n';
        joined += t;
    }
    if (joined.empty() || end <= start) return;
    cues.push_back({ start, end, std::move(joined) });
}

static void parse_ass(const std::vector<std::wstring>& lines, std::vector<SubtitleCue>& cues) {
    int fStart = 1, fEnd = 2, fields = 10;                 // the usual ASS Format
    bool events = false;
    for (auto& raw : lines) {
        std::wstring l = trim(raw);
        if (!l.empty() && l[0] == L'[') { events = lower(l) == L"[events]"; continue; }
        size_t colon = l.find(L':');
        if (colon == std::wstring::npos) continue;
        std::wstring key = lower(trim(l.substr(0, colon)));
        std::wstring rest = l.substr(colon + 1);
        if (key == L"format" && events) {
            int i = 0;
            fStart = fEnd = -1;
            size_t a = 0;
            while (true) {
                size_t e = rest.find(L',', a);
                std::wstring f = lower(trim(rest.substr(a, e == std::wstring::npos ? e : e - a)));
                if (f == L"start") fStart = i;
                else if (f == L"end") fEnd = i;
                ++i;
                if (e == std::wstring::npos) break;
                a = e + 1;
            }
            fields = i;
            if (fStart < 0 || fEnd < 0) { fStart = 1; fEnd = 2; fields = 10; }
        } else if (key == L"dialogue") {
            // the text is the last field and may hold commas itself
            std::vector<std::wstring> f;
            size_t a = 0;
            while ((int)f.size() < fields - 1) {
                size_t e = rest.find(L',', a);
                if (e == std::wstring::npos) break;
                f.push_back(rest.substr(a, e - a));
                a = e + 1;
            }
            if ((int)f.size() < fields - 1 || fStart >= (int)f.size() || fEnd >= (int)f.size()) continue;
            long long s = sub_time(f[fStart]), e = sub_time(f[fEnd]);
            if (s < 0 || e < 0) continue;
            add_cue(cues, s, e, ass_clean(rest.substr(a)));
        }
    }
}

static void parse_srt(const std::vector<std::wstring>& lines, std::vector<SubtitleCue>& cues) {
    for (size_t i = 0; i < lines.size(); ++i) {
        size_t arrow = lines[i].find(L"-->");
        if (arrow == std::wstring::npos) continue;
        long long s = sub_time(lines[i].substr(0, arrow));
        // WebVTT puts the cue's settings after the end time
        std::wstring after = trim(lines[i].substr(arrow + 3));
        size_t sp = after.find_first_of(L" \t");
        long long e = sub_time(sp == std::wstring::npos ? after : after.substr(0, sp));
        std::wstring text;
        size_t j = i + 1;
        for (; j < lines.size() && !trim(lines[j]).empty(); ++j) {
            if (lines[j].find(L"-->") != std::wstring::npos) break;    // a cue with no text
            text += srt_clean(lines[j]) + L'\n';
        }
        if (s >= 0 && e >= 0) add_cue(cues, s, e, text);
        i = j - 1;
    }
}

std::vector<SubtitleCue> subtitles_parse(const std::wstring& text) {
    std::vector<SubtitleCue> cues;
    std::vector<std::wstring> lines = split_lines(text);
    bool ass = false;
    for (auto& l : lines) {
        std::wstring t = lower(trim(l));
        if (t == L"[script info]" || t == L"[events]" || t.rfind(L"dialogue:", 0) == 0) { ass = true; break; }
        if (t.find(L"-->") != std::wstring::npos) break;
    }
    if (ass) parse_ass(lines, cues);
    else parse_srt(lines, cues);
    std::stable_sort(cues.begin(), cues.end(), [](const SubtitleCue& a, const SubtitleCue& b) { return a.start < b.start; });
    return cues;
}

std::wstring subtitle_at(const std::vector<SubtitleCue>& cues, long long t) {
    std::wstring out;
    for (auto& c : cues) {
        if (c.start > t) break;
        if (t >= c.end) continue;
        if (!out.empty()) out += L'\n';
        out += c.text;
    }
    return out;
}

static std::wstring sub_ext(const std::wstring& name) {
    size_t dot = name.rfind(L'.');
    return dot == std::wstring::npos ? std::wstring() : lower(name.substr(dot + 1));
}

bool subtitle_file(const std::wstring& name) {
    std::wstring ext = sub_ext(name);
    return ext == L"srt" || ext == L"vtt" || ext == L"ass" || ext == L"ssa";
}

bool subtitle_for(const std::wstring& video, const std::wstring& candidate, std::wstring* label) {
    if (!subtitle_file(candidate)) return false;
    size_t vd = video.rfind(L'.'), cd = candidate.rfind(L'.');
    std::wstring stem = lower(vd == std::wstring::npos ? video : video.substr(0, vd));
    std::wstring cstem = candidate.substr(0, cd);
    std::wstring cl = lower(cstem);
    std::wstring rest;
    if (cl == stem || cl == lower(video)) {
        rest.clear();                                       // Film.srt, Film.mkv.srt
    } else if (cl.size() > stem.size() + 1 && cl.compare(0, stem.size(), stem) == 0 && cl[stem.size()] == L'.') {
        rest = cstem.substr(stem.size() + 1);               // Film.en.srt
        if (vd != std::wstring::npos) {                     // Film.mkv.en.srt
            std::wstring vext = lower(video.substr(vd + 1)) + L'.';
            if (lower(rest).rfind(vext, 0) == 0) rest = rest.substr(vext.size());
        }
    } else {
        return false;
    }
    if (label) *label = rest;
    return true;
}

bool opus_head_from_dops(const uint8_t* desc, size_t size, uint8_t head[19]) {
    for (size_t i = 4; i + 4 + 11 <= size; ++i) {
        if (std::memcmp(desc + i, "dOps", 4) != 0) continue;
        const uint8_t* d = desc + i + 4;
        if (d[0] != 0 || d[10] != 0 || d[1] < 1 || d[1] > 2) return false;
        const uint8_t h[19] = { 'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, d[1],
                                d[3], d[2],                 // pre-skip
                                d[7], d[6], d[5], d[4],     // input sample rate
                                d[9], d[8],                 // output gain
                                0 };                        // channel mapping family
        std::memcpy(head, h, sizeof(h));
        return true;
    }
    return false;
}

// ------------------------------------------------------------------
// tags' loudness
// ------------------------------------------------------------------
static std::wstring trim_ws(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t"), z = s.find_last_not_of(L" \t");
    return a == std::wstring::npos ? std::wstring() : s.substr(a, z - a + 1);
}

double lufs_from_replaygain(double gainDb) { return -18.0 - gainDb; }
double lufs_from_r128(long long q78) { return -23.0 - (double)q78 / 256.0; }

bool parse_gain_db(const std::wstring& in, double& db) {
    std::wstring s = trim_ws(in);
    if (s.size() >= 2 && lower(s.substr(s.size() - 2)) == L"db") s = trim_ws(s.substr(0, s.size() - 2));
    size_t i = 0;
    bool neg = false;
    if (i < s.size() && (s[i] == L'+' || s[i] == L'-')) { neg = s[i] == L'-'; ++i; }
    double v = 0, scale = 0.1;
    int digits = 0;
    bool dot = false;
    for (; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (c >= L'0' && c <= L'9') {
            ++digits;
            if (!dot) v = v * 10 + (c - L'0');
            else { v += (c - L'0') * scale; scale *= 0.1; }
        } else if (c == L'.' && !dot) {
            dot = true;
        } else {
            return false;
        }
    }
    if (!digits) return false;
    db = neg ? -v : v;
    return true;
}

using CommentList = std::vector<std::pair<std::wstring, std::wstring>>;   // (name, value)

static std::wstring utf8_wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n > 0 ? (size_t)n : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static size_t synchsafe(const uint8_t* p) {
    return (size_t)(p[0] & 0x7F) << 21 | (size_t)(p[1] & 0x7F) << 14 | (size_t)(p[2] & 0x7F) << 7 | (size_t)(p[3] & 0x7F);
}
static size_t be32(const uint8_t* p) { return (size_t)p[0] << 24 | (size_t)p[1] << 16 | (size_t)p[2] << 8 | p[3]; }
static size_t le32(const uint8_t* p) { return (size_t)p[0] | (size_t)p[1] << 8 | (size_t)p[2] << 16 | (size_t)p[3] << 24; }

// an ID3 text: encoding 0 Latin-1, 1 UTF-16 with its BOM, 2 UTF-16 big-endian, 3 UTF-8; cut at
// the first NUL, trailing blanks taken out
static std::wstring id3_text(uint8_t enc, const uint8_t* p, size_t n) {
    std::wstring out;
    if (enc == 1 || enc == 2) {
        bool be = enc == 2;
        if (enc == 1 && n >= 2 && p[0] == 0xFE && p[1] == 0xFF) { be = true; p += 2; n -= 2; }
        else if (enc == 1 && n >= 2 && p[0] == 0xFF && p[1] == 0xFE) { p += 2; n -= 2; }
        for (size_t i = 0; i + 1 < n; i += 2)
            out += (wchar_t)(be ? (p[i] << 8 | p[i + 1]) : (p[i + 1] << 8 | p[i]));
    } else if (enc == 3) {
        out = utf8_wide(std::string((const char*)p, n));
    } else {
        for (size_t i = 0; i < n; ++i) out += (wchar_t)p[i];
    }
    if (size_t z = out.find(L'\0'); z != std::wstring::npos) out.resize(z);
    while (!out.empty() && out.back() == L' ') out.pop_back();
    return out;
}

// a TXXX frame: its description (the name) and its value, each after a terminator (two NULs
// in the wide encodings, aligned)
static void id3_txxx(const uint8_t* p, size_t n, CommentList& out) {
    if (n < 2) return;
    const uint8_t enc = p[0];
    const bool wide = enc == 1 || enc == 2;
    size_t d = 1, v = 0;
    if (wide) {
        for (d = 1; d + 1 < n && !(p[d] == 0 && p[d + 1] == 0); d += 2) {}
        if (d + 1 >= n) return;
        v = d + 2;
    } else {
        for (d = 1; d < n && p[d] != 0; ++d) {}
        if (d >= n) return;
        v = d + 1;
    }
    std::wstring name = id3_text(enc, p + 1, d - 1);
    if (!name.empty()) out.push_back({ name, id3_text(enc, p + v, v < n ? n - v : 0) });
}

static void id3_comments(const uint8_t* d, size_t n, CommentList& out) {
    if (n < 10 || std::memcmp(d, "ID3", 3) != 0 || d[3] < 3 || d[3] > 4) return;    // (2.3 and 2.4 only)
    const unsigned ver = d[3];
    size_t p = 10;
    const size_t end = std::min(n, 10 + synchsafe(d + 6));
    if ((d[5] & 0x40) != 0 && p + 4 <= end)                 // an extended header to skip
        p += ver == 4 ? synchsafe(d + p) : 4 + be32(d + p);
    // (the header's unsynchronisation flag: every frame's data is unsynchronised)
    const bool tagUnsync = (d[5] & 0x80) != 0;
    while (p + 10 <= end) {
        if (d[p] == 0) break;                               // padding
        const bool txxx = std::memcmp(d + p, "TXXX", 4) == 0;
        const size_t len = ver == 4 ? synchsafe(d + p + 4) : be32(d + p + 4);
        // the format flags (the frame header's second flag byte): 2.4 has compression 0x08,
        // encryption 0x04, unsynchronisation 0x02, a data length indicator 0x01; 2.3 has
        // compression 0x80, encryption 0x40
        const uint8_t f = d[p + 9];
        const bool compressed = ver == 4 ? (f & 0x08) != 0 : (f & 0x80) != 0;
        const bool encrypted = ver == 4 ? (f & 0x04) != 0 : (f & 0x40) != 0;
        const bool dataLen = ver == 4 && (f & 0x01) != 0;
        const bool unsync = tagUnsync || (ver == 4 && (f & 0x02) != 0);
        p += 10;
        if (len > end - p) break;
        // (a compressed or encrypted frame can't be read here: left out)
        if (txxx && !compressed && !encrypted) {
            const uint8_t* body = d + p;
            size_t blen = len;
            if (dataLen && blen >= 4) { body += 4; blen -= 4; }     // (the length it had decoded: not needed)
            std::vector<uint8_t> plain;
            if (unsync) {                                             // (FF 00 back to FF)
                plain.reserve(blen);
                for (size_t i = 0; i < blen; ++i) {
                    plain.push_back(body[i]);
                    if (body[i] == 0xFF && i + 1 < blen && body[i + 1] == 0) ++i;
                }
                body = plain.data();
                blen = plain.size();
            }
            id3_txxx(body, blen, out);
        }
        p += len;
    }
}

// a Vorbis comment block (little-endian lengths): the vendor string, then "NAME=value" entries
static void vorbis_comments(const uint8_t* d, size_t n, CommentList& out) {
    size_t p = 0;
    auto read32 = [&](size_t& at) -> size_t {
        if (n - at < 4) return SIZE_MAX;
        size_t v = le32(d + at);
        at += 4;
        return v;
    };
    size_t vendor = read32(p);
    if (vendor == SIZE_MAX || vendor > n - p) return;
    p += vendor;
    size_t count = read32(p);
    for (size_t k = 0; k < count && k < 10000; ++k) {
        size_t len = read32(p);
        if (len == SIZE_MAX || len > n - p) break;
        std::string s((const char*)d + p, len);
        p += len;
        size_t eq = s.find('=');
        if (eq != std::string::npos) out.push_back({ utf8_wide(s.substr(0, eq)), utf8_wide(s.substr(eq + 1)) });
    }
}

// ReplayGain first, then R128 (the name's case aside)
static bool comment_loudness(const CommentList& c, double& lufs) {
    for (auto& [name, value] : c) {
        double db = 0;
        if (lower(name) == L"replaygain_track_gain" && parse_gain_db(value, db)) { lufs = lufs_from_replaygain(db); return true; }
    }
    for (auto& [name, value] : c) {
        if (lower(name) != L"r128_track_gain") continue;
        wchar_t* end = nullptr;
        long long q = wcstoll(value.c_str(), &end, 10);
        if (end != value.c_str()) { lufs = lufs_from_r128(q); return true; }
    }
    return false;
}

static bool flac_loudness(const uint8_t* d, size_t n, double& lufs) {
    CommentList c;
    size_t p = 4;                                           // after "fLaC": the metadata blocks
    while (p + 4 <= n) {
        const bool last = (d[p] & 0x80) != 0;
        const unsigned type = d[p] & 0x7F;
        const size_t len = (size_t)d[p + 1] << 16 | (size_t)d[p + 2] << 8 | d[p + 3];
        p += 4;
        if (len > n - p) break;
        if (type == 4) { vorbis_comments(d + p, len, c); break; }
        p += len;
        if (last) break;
    }
    return comment_loudness(c, lufs);
}

// the comment packet ("OpusTags", or Vorbis's \x03vorbis) among the first few packets of the
// pages
static bool ogg_loudness(const uint8_t* d, size_t n, double& lufs) {
    std::vector<uint8_t> packet;                            // (one being built across the segments)
    size_t p = 0;
    int packets = 0;
    while (packets < 8 && p + 27 <= n && std::memcmp(d + p, "OggS", 4) == 0) {
        const size_t segs = d[p + 26];
        if (p + 27 + segs > n) break;
        size_t at = p + 27 + segs;
        for (size_t k = 0; k < segs; ++k) {
            const size_t seg = d[p + 27 + k];
            if (n - at < seg) return false;                 // (a page cut short)
            packet.insert(packet.end(), d + at, d + at + seg);
            at += seg;
            if (seg == 255) continue;                       // (the packet goes on)
            const uint8_t* body = nullptr;
            size_t bodyLen = 0;
            if (packet.size() >= 8 && std::memcmp(packet.data(), "OpusTags", 8) == 0) { body = packet.data() + 8; bodyLen = packet.size() - 8; }
            else if (packet.size() >= 7 && packet[0] == 3 && std::memcmp(packet.data() + 1, "vorbis", 6) == 0) { body = packet.data() + 7; bodyLen = packet.size() - 7; }
            if (body) {
                CommentList c;
                vorbis_comments(body, bodyLen, c);
                return comment_loudness(c, lufs);
            }
            packet.clear();
            ++packets;
        }
        p = at;
    }
    return false;
}

bool tags_loudness(const uint8_t* d, size_t n, double& lufs) {
    if (!d || n < 4) return false;
    if (std::memcmp(d, "fLaC", 4) == 0) return flac_loudness(d, n, lufs);
    if (std::memcmp(d, "OggS", 4) == 0) return ogg_loudness(d, n, lufs);
    CommentList c;
    id3_comments(d, n, c);
    return comment_loudness(c, lufs);
}

// ------------------------------------------------------------------
// files the player keeps, and the background work
// ------------------------------------------------------------------
bool media_file_stamp(const std::wstring& path, unsigned long long& size, long long& written) {
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return false;
    size = ((unsigned long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    written = (long long)(((unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime);
    return true;
}

long long media_now_stamp() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    return (long long)(((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
}

bool media_read_file(const std::wstring& file, std::string& raw, size_t maxBytes) {
    raw.clear();
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(h, &size) && size.QuadPart >= 0;
    if (ok) {
        size_t want = (size_t)std::min<unsigned long long>((unsigned long long)size.QuadPart, (unsigned long long)maxBytes);
        raw.resize(want);
        DWORD got = 0;
        ok = want == 0 || (ReadFile(h, raw.data(), (DWORD)want, &got, nullptr) && got == want);
    }
    CloseHandle(h);
    return ok;
}

struct WorkPool::State {
    std::mutex mx;
    std::condition_variable cv, idle;
    std::deque<Job> urgent, normal, low;
    unsigned want = 0;                  // threads to run
    unsigned spawned = 0;               // threads started (and not yet ended)
    unsigned running = 0;               // jobs in progress
    unsigned runNormal = 0, runLow = 0; // (of those: per lane)
    bool stop = false;
    std::atomic<bool> cancelled{ false };

    // (under mx) a job can start now
    bool can_start() const {
        if (!urgent.empty()) return true;
        if (!normal.empty() && runNormal == 0) return true;
        unsigned lowCap = want > 2 ? want - 2 : 1;
        return !low.empty() && runLow < lowCap;
    }
};

WorkPool::WorkPool(unsigned threads, ThreadHook threadStart, ThreadHook threadEnd)
    : m_st(std::make_shared<State>()), m_threads(std::max(1u, threads)), m_start(threadStart), m_end(threadEnd) {
    m_st->want = m_threads;
}

WorkPool::~WorkPool() { shutdown(0); }

void WorkPool::run(std::shared_ptr<State> st, ThreadHook start, ThreadHook end) {
    if (start) start();
    for (;;) {
        Job job;
        int lane = 0;                                       // (0 urgent, 1 normal, 2 low: as taken)
        {
            std::unique_lock<std::mutex> lk(st->mx);
            st->cv.wait(lk, [&] { return st->stop || st->can_start(); });
            if (st->stop) break;
            if (!st->urgent.empty()) {
                job = std::move(st->urgent.front());
                st->urgent.pop_front();
            } else if (!st->normal.empty() && st->runNormal == 0) {
                job = std::move(st->normal.front());
                st->normal.pop_front();
                lane = 1;
                ++st->runNormal;
            } else {
                job = std::move(st->low.front());
                st->low.pop_front();
                lane = 2;
                ++st->runLow;
            }
            ++st->running;
        }
        try { job(st->cancelled); } catch (...) {}          // (a job that throws: dropped, the thread goes on)
        {
            std::lock_guard<std::mutex> lk(st->mx);
            --st->running;
            if (lane == 1) --st->runNormal;
            else if (lane == 2) --st->runLow;
        }
        st->cv.notify_all();                                // (a lane may have room now)
        st->idle.notify_all();
    }
    if (end) end();
}

void WorkPool::submit(Job job, PoolLane lane) {
    std::shared_ptr<State> st;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        st = m_st;
    }
    bool spawn = false;
    {
        std::lock_guard<std::mutex> lk(st->mx);
        (lane == PoolLane::Urgent ? st->urgent : lane == PoolLane::Normal ? st->normal : st->low).push_back(std::move(job));
        if (st->spawned < st->want) { ++st->spawned; spawn = true; }
    }
    st->cv.notify_all();                                    // (one whose lane is full may be the first woken)
    if (!spawn) return;
    try {
        std::thread([st, start = m_start, end = m_end] { run(st, start, end); }).detach();   // (the state kept alive by the thread)
    } catch (...) {
        std::lock_guard<std::mutex> lk(st->mx);
        --st->spawned;                                      // (the next submit tries again)
    }
}

void WorkPool::shutdown(unsigned waitMs) {
    std::shared_ptr<State> old;
    {
        std::lock_guard<std::mutex> lk(m_mx);
        old = m_st;
        m_st = std::make_shared<State>();                   // (later submits: a pool of its own)
        m_st->want = m_threads;
    }
    {
        std::lock_guard<std::mutex> lk(old->mx);
        old->stop = true;
        old->cancelled = true;
        old->urgent.clear();
        old->normal.clear();
        old->low.clear();
    }
    old->cv.notify_all();
    std::unique_lock<std::mutex> lk(old->mx);
    old->idle.wait_for(lk, std::chrono::milliseconds(waitMs), [&] { return old->running == 0; });
}

namespace {

// the writer: one thread, the files' texts queued by name; the latest of a file replaces the
// one queued. s_fileMx: one write of a file at a time (the writer's, or one made here); a
// writer takes its text under it, so a text made here after the one it took is the one written
std::mutex s_wMx;
std::condition_variable s_wCv, s_wDone;
std::map<std::wstring, std::pair<std::wstring, bool>> s_wPending;   // file -> (text, bak)
bool s_wBusy = false;                   // a text taken, not written yet
bool s_wStarted = false;
std::timed_mutex s_fileMx;
std::map<std::wstring, std::wstring> s_wWritten;                    // (under s_fileMx) each file's text as last written

// UTF-16 with its BOM, as the settings file: written beside, then moved over (a power cut
// leaves the old one); bak: the old one kept as .bak
bool write_text(const std::wstring& file, const std::wstring& text, bool bak) {
    std::wstring tmp = file + L".tmp";
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD put = 0, size = (DWORD)(text.size() * sizeof(wchar_t));
    bool ok = WriteFile(h, "\xFF\xFE", 2, &put, nullptr) && put == 2 && WriteFile(h, text.data(), size, &put, nullptr) && put == size;
    // (on the disk before it replaces the old one)
    if (ok) ok = FlushFileBuffers(h) != 0;
    CloseHandle(h);
    if (ok) {
        std::wstring b = file + L".bak";
        ok = (bak && ReplaceFileW(file.c_str(), tmp.c_str(), b.c_str(), REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr)) ||
             MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

// (under s_fileMx) the text written unless the file has it already
bool write_if_new(const std::wstring& file, const std::wstring& text, bool bak) {
    auto it = s_wWritten.find(file);
    if (it != s_wWritten.end() && it->second == text) return true;
    if (!write_text(file, text, bak)) return false;
    s_wWritten[file] = text;
    return true;
}

void writer_run() {
    for (;;) {
        {
            std::unique_lock<std::mutex> lk(s_wMx);
            s_wCv.wait(lk, [] { return !s_wPending.empty(); });
        }
        std::lock_guard<std::timed_mutex> fl(s_fileMx);
        std::wstring file, text;
        bool bak = false;
        {
            std::lock_guard<std::mutex> lk(s_wMx);
            if (s_wPending.empty()) continue;               // (taken by a write made here)
            auto it = s_wPending.begin();
            file = it->first;
            text = std::move(it->second.first);
            bak = it->second.second;
            s_wPending.erase(it);
            s_wBusy = true;
        }
        write_if_new(file, text, bak);
        {
            std::lock_guard<std::mutex> lk(s_wMx);
            s_wBusy = false;
        }
        s_wDone.notify_all();
    }
}

} // namespace

void media_write_later(const std::wstring& file, std::wstring text, bool bak) {
    bool start = false;
    {
        std::lock_guard<std::mutex> lk(s_wMx);
        s_wPending[file] = { std::move(text), bak };
        if (!s_wStarted) { s_wStarted = true; start = true; }
    }
    if (start) {
        try {
            std::thread(writer_run).detach();
        } catch (...) {
            std::lock_guard<std::mutex> lk(s_wMx);
            s_wStarted = false;                             // (the text waits for the next call)
        }
    }
    s_wCv.notify_one();
}

bool media_writes_wait(unsigned waitMs) {
    std::unique_lock<std::mutex> lk(s_wMx);
    return s_wDone.wait_for(lk, std::chrono::milliseconds(waitMs), [] { return s_wPending.empty() && !s_wBusy; });
}

bool media_write_now(const std::wstring& file, const std::wstring& text, bool bak, unsigned waitMs) {
    {
        std::lock_guard<std::mutex> lk(s_wMx);
        s_wPending[file] = { text, bak };                   // (the latest text: the writer's pending one is this)
    }
    std::unique_lock<std::timed_mutex> fl(s_fileMx, std::defer_lock);
    // (in use past waitMs: the writer has it and writes this text as the pending one)
    if (!fl.try_lock_for(std::chrono::milliseconds(waitMs))) return false;
    {
        std::lock_guard<std::mutex> lk(s_wMx);
        s_wPending.erase(file);
    }
    return write_if_new(file, text, bak);
}
