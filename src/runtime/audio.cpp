// Sound output: winmm waveOut (the game's sound library mixes itself and hands finished PCM blocks to waveOut,
// without a callback: it looks at the WHDR_DONE flag and the position) and the multimedia timers.
// The blocks go to the platform's audio device (SetAudioOutput, SDL on iOS) in the order they were written.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>

#include "runtime.h"

namespace rt {
namespace {

AudioOpenFn g_audio_open = nullptr;
AudioCloseFn g_audio_close = nullptr;

constexpr uint32_t kWaveOut = 0x00020001u;
constexpr uint32_t WHDR_DONE = 1, WHDR_PREPARED = 2, WHDR_INQUEUE = 0x10;

struct WaveOut {
    std::mutex m;
    std::deque<uint32_t> queue;  // WAVEHDRs being played, oldest first
    uint32_t offset = 0;         // bytes of the first one already played
    uint64_t played = 0;         // bytes since open / reset
    uint32_t block = 4;          // bytes per frame
    bool open = false;
    uint8_t silence = 0;
};
WaveOut g_wo;

void Pull(uint8_t* out, int len) {
    std::lock_guard<std::mutex> l(g_wo.m);
    int done = 0;
    while (done < len && !g_wo.queue.empty()) {
        const uint32_t h = g_wo.queue.front();
        const uint32_t data = R32(h), size = R32(h + 4);
        const uint32_t n = std::min<uint32_t>(size - std::min(size, g_wo.offset), uint32_t(len - done));
        if (n) memcpy(out + done, Ptr(data + g_wo.offset), n);
        done += int(n);
        g_wo.offset += n;
        if (g_wo.offset >= size) {
            W32(h + 16, (R32(h + 16) & ~WHDR_INQUEUE) | WHDR_DONE);
            g_wo.queue.pop_front();
            g_wo.offset = 0;
        }
    }
    g_wo.played += uint64_t(done);
    if (done < len) memset(out + done, g_wo.silence, size_t(len - done));
}

void FinishAll() {  // (lock held)
    for (uint32_t h : g_wo.queue) W32(h + 16, (R32(h + 16) & ~WHDR_INQUEUE) | WHDR_DONE);
    g_wo.queue.clear();
    g_wo.offset = 0;
}

// ---- multimedia timers: a guest thread per timer that calls the callback or sets the event ----
struct Timer {
    uint32_t id, delay, proc, user, flags;
    std::atomic<bool> dead{false};
};
std::mutex g_timer_mutex;
std::map<uint32_t, std::shared_ptr<Timer>> g_timers;
uint32_t g_next_timer = 1;

uint32_t TimerThread(Ctx* c) {
    std::shared_ptr<Timer> t;
    {
        std::lock_guard<std::mutex> l(g_timer_mutex);
        auto it = g_timers.find(Arg(c, 0));
        if (it == g_timers.end()) return 0;
        t = it->second;
    }
    auto next = std::chrono::steady_clock::now();
    do {
        next += std::chrono::milliseconds(std::max<uint32_t>(1, t->delay));
        std::this_thread::sleep_until(next);
        if (t->dead) break;
        if (t->flags & 0x30) {  // TIME_CALLBACK_EVENT_SET / _PULSE: the "proc" is an event handle
            SetEventHandle(t->proc);
        } else {
            CallGuest(t->proc, {t->id, 0, t->user, 0, 0}, kStdcall);
        }
        if (std::chrono::steady_clock::now() > next + std::chrono::milliseconds(200)) next = std::chrono::steady_clock::now();
    } while ((t->flags & 1) && !t->dead);  // TIME_PERIODIC
    std::lock_guard<std::mutex> l(g_timer_mutex);
    g_timers.erase(t->id);
    return 0;
}

}  // namespace

AudioOpenFn AudioOutputOpen() { return g_audio_open; }
AudioCloseFn AudioOutputClose() { return g_audio_close; }

void SetAudioOutput(AudioOpenFn open, AudioCloseFn close) {
    g_audio_open = open;
    g_audio_close = close;
}

}  // namespace rt

using namespace rt;

RT_IMPORT(winmm, waveOutGetNumDevs) { return g_audio_open ? 1 : 0; }
RT_IMPORT(winmm, waveInGetNumDevs) { return 0; }

// WAVEOUTCAPSA: wMid, wPid, vDriverVersion, szPname[32], dwFormats, wChannels, wReserved1, dwSupport
RT_IMPORT(winmm, waveOutGetDevCapsA) {
    if (!g_audio_open || (Arg(c, 0) != 0 && Arg(c, 0) != 0xffffffffu)) return 2;  // MMSYSERR_BADDEVICEID
    const uint32_t p = Arg(c, 1), size = Arg(c, 2);
    uint8_t caps[52] = {};
    caps[0] = 1;
    caps[2] = 1;
    caps[4] = 0;
    caps[5] = 1;
    strcpy(reinterpret_cast<char*>(caps + 8), "iPhone");
    const uint32_t formats = 0xfffff;
    memcpy(caps + 40, &formats, 4);
    caps[44] = 2;
    const uint32_t support = 0x4 | 0x8 | 0x20;  // volume, L/R volume, sample accurate
    memcpy(caps + 48, &support, 4);
    memcpy(Ptr(p), caps, std::min<uint32_t>(size, sizeof caps));
    return 0;
}

// waveOutOpen(phwo, device, format, callback, instance, flags)
RT_IMPORT(winmm, waveOutOpen) {
    const uint32_t fmt = Arg(c, 2), flags = Arg(c, 5);
    if (!g_audio_open) return 2;
    uint16_t tag = R16(fmt), channels = R16(fmt + 2), bits = R16(fmt + 14);
    const uint32_t rate = R32(fmt + 4);
    if (tag == 0xfffe && R16(fmt + 16) >= 22) tag = uint16_t(R32(fmt + 24));  // WAVE_FORMAT_EXTENSIBLE: the sub format
    const bool ok = (channels == 1 || channels == 2) && rate >= 8000 && rate <= 96000 &&
                    ((tag == 1 && (bits == 8 || bits == 16)) || (tag == 3 && bits == 32));
    if (!ok) {
        Log("waveOutOpen: format %04x %u ch %u Hz %u bit refused", tag, channels, rate, bits);
        return 32;  // WAVERR_BADFORMAT
    }
    if (flags & 1) return 0;  // WAVE_FORMAT_QUERY
    std::lock_guard<std::mutex> l(g_wo.m);
    if (g_wo.open) return 4;  // MMSYSERR_ALLOCATED
    g_wo.block = uint32_t(channels) * bits / 8;
    g_wo.silence = bits == 8 ? 0x80 : 0;
    g_wo.played = 0;
    g_wo.offset = 0;
    g_wo.queue.clear();
    const AudioFormat f = tag == 3 ? kAudioF32 : bits == 8 ? kAudioU8 : kAudioS16;
    if (!g_audio_open(0, int(rate), channels, f, Pull)) {
        Log("waveOutOpen: the audio device did not open");
        return 1;  // MMSYSERR_ERROR
    }
    g_wo.open = true;
    if (Arg(c, 0)) W32(Arg(c, 0), kWaveOut);
    Log("waveOutOpen: %u ch %u Hz %s", channels, rate, tag == 3 ? "float" : bits == 8 ? "8 bit" : "16 bit");
    return 0;
}

RT_IMPORT(winmm, waveOutClose) {
    {
        std::lock_guard<std::mutex> l(g_wo.m);
        if (!g_wo.open) return 5;  // MMSYSERR_INVALHANDLE
        FinishAll();
        g_wo.open = false;
    }
    if (g_audio_close) g_audio_close(0);
    return 0;
}

RT_IMPORT(winmm, waveOutPrepareHeader) {
    W32(Arg(c, 1) + 16, R32(Arg(c, 1) + 16) | WHDR_PREPARED);
    return 0;
}
RT_IMPORT(winmm, waveOutUnprepareHeader) {
    const uint32_t h = Arg(c, 1);
    if (R32(h + 16) & WHDR_INQUEUE) return 33;  // WAVERR_STILLPLAYING
    W32(h + 16, R32(h + 16) & ~WHDR_PREPARED);
    return 0;
}

RT_IMPORT(winmm, waveOutWrite) {
    const uint32_t h = Arg(c, 1);
    std::lock_guard<std::mutex> l(g_wo.m);
    if (!g_wo.open) return 5;
    W32(h + 16, (R32(h + 16) & ~WHDR_DONE) | WHDR_INQUEUE);
    g_wo.queue.push_back(h);
    return 0;
}

RT_IMPORT(winmm, waveOutReset) {
    std::lock_guard<std::mutex> l(g_wo.m);
    FinishAll();
    g_wo.played = 0;
    return 0;
}
RT_IMPORT(winmm, waveOutPause) { return 0; }
RT_IMPORT(winmm, waveOutRestart) { return 0; }
RT_IMPORT(winmm, waveOutSetVolume) { return 0; }

// MMTIME: wType, then the value (TIME_BYTES 4, TIME_SAMPLES 2; anything else is answered in bytes)
RT_IMPORT(winmm, waveOutGetPosition) {
    const uint32_t mt = Arg(c, 1);
    uint64_t bytes;
    uint32_t block;
    {
        std::lock_guard<std::mutex> l(g_wo.m);
        bytes = g_wo.played;
        block = g_wo.block;
    }
    if (R32(mt) == 2) {
        W32(mt + 4, uint32_t(bytes / std::max(1u, block)));
    } else {
        W32(mt, 4);
        W32(mt + 4, uint32_t(bytes));
    }
    return 0;
}

// timeSetEvent(delay, resolution, proc, user, flags) -> timer id
RT_IMPORT(winmm, timeSetEvent) {
    auto t = std::make_shared<Timer>();
    t->delay = Arg(c, 0);
    t->proc = Arg(c, 2);
    t->user = Arg(c, 3);
    t->flags = Arg(c, 4);
    {
        std::lock_guard<std::mutex> l(g_timer_mutex);
        t->id = g_next_timer++;
        g_timers[t->id] = t;
    }
    static const uint32_t entry = HostThunk("winmm timer thread", TimerThread, kStdcall, 4);
    if (!StartGuestThread(entry, t->id, 0x10000, NewThreadId())) {
        std::lock_guard<std::mutex> l(g_timer_mutex);
        g_timers.erase(t->id);
        return 0;
    }
    return t->id;
}
RT_IMPORT(winmm, timeKillEvent) {
    std::lock_guard<std::mutex> l(g_timer_mutex);
    auto it = g_timers.find(Arg(c, 0));
    if (it == g_timers.end()) return 97;  // MMSYSERR_INVALPARAM
    it->second->dead = true;
    return 0;
}
RT_IMPORT(winmm, timeBeginPeriod) { return 0; }
RT_IMPORT(winmm, timeEndPeriod) { return 0; }
