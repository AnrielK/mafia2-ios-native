// binkw32.dll for the game's movies, on FFmpeg's Bink decoder (libavformat's bink demuxer, libavcodec's bink and
// binkaudio decoders, built into the app by tools/ios/build-deps.sh).
//
// How the game uses Bink (its wrapper at 0x18de370): it opens a movie from memory (BINKFROMMEMORY) or through its
// own file reading (BinkSetIO: BINKIO.ReadHeader reads the archive's file), asks for the frame buffer sizes
// (BinkGetFrameBuffersInfo), allocates the Y, cR, cB and A planes itself and registers them
// (BinkRegisterFrameBuffers); each frame BinkDoFrame decodes into Frames[FrameNum] and the game uploads those planes
// to textures and converts YUV to RGB in a shader. The movie's sound goes to the second audio device.
#include <algorithm>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "runtime.h"

#if __has_include(<libavformat/avformat.h>)
#define HAVE_FFMPEG 1
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}
#endif

namespace rt {
namespace {

uint32_t g_io_open = 0;           // BinkSetIO: the game's BINKIO open function
std::vector<uint32_t> g_tracks;  // BinkSetSoundTrack: the track ids the next BinkOpen plays

// HBINK as the game reads it: Width, Height, Frames, FrameNum, LastFrameNum, FrameRate, FrameRateDiv, ...
constexpr uint32_t kBinkSize = 0x200;
constexpr uint32_t BINKFROMMEMORY = 0x04000000u, BINKIOPROCESSOR = 0x02000000u;

#ifdef HAVE_FFMPEG
using Clock = std::chrono::steady_clock;

struct Track {
    int stream = -1, id = 0;
    AVCodecContext* dec = nullptr;
    float gain = 1.f;
    std::deque<float> pcm;  // stereo, interleaved
};

struct Movie {
    uint32_t obj = 0;
    std::vector<uint8_t> data;  // the whole file
    int64_t pos = 0;
    AVFormatContext* fmt = nullptr;
    AVIOContext* avio = nullptr;
    AVCodecContext* vdec = nullptr;
    int vstream = -1;
    std::vector<Track> tracks;
    AVFrame* frame = nullptr;
    AVPacket* pkt = nullptr;
    uint32_t fb = 0;       // the registered BINKFRAMEBUFFERS
    int buf = 0;           // the frame buffer written last
    uint32_t decoded = 0;  // frames decoded since the start (1-based number of the last one)
    uint32_t frames = 0, rate = 30, rate_div = 1;
    bool alpha = false, paused = false, eof = false;
    Clock::time_point start, pause_at;
    int audio_rate = 0;
};

std::mutex g_mutex;  // the movies and their sound (the audio thread pulls)
std::map<uint32_t, std::unique_ptr<Movie>> g_movies;

int ReadMem(void* o, uint8_t* buf, int n) {
    Movie* m = static_cast<Movie*>(o);
    const int64_t left = int64_t(m->data.size()) - m->pos;
    if (left <= 0) return AVERROR_EOF;
    n = int(std::min<int64_t>(n, left));
    memcpy(buf, m->data.data() + m->pos, size_t(n));
    m->pos += n;
    return n;
}
int64_t SeekMem(void* o, int64_t off, int whence) {
    Movie* m = static_cast<Movie*>(o);
    const int64_t size = int64_t(m->data.size());
    if (whence & AVSEEK_SIZE) return size;
    whence &= ~AVSEEK_FORCE;
    int64_t p = whence == SEEK_SET ? off : whence == SEEK_CUR ? m->pos + off : whence == SEEK_END ? size + off : -1;
    if (p < 0 || p > size) return -1;
    m->pos = p;
    return p;
}

void CloseDemux(Movie& m) {
    if (m.fmt) avformat_close_input(&m.fmt);
    if (m.avio) {
        av_freep(&m.avio->buffer);
        avio_context_free(&m.avio);
    }
}

bool OpenDemux(Movie& m) {
    CloseDemux(m);
    m.pos = 0;
    const int kBuf = 64 * 1024;
    m.avio = avio_alloc_context(static_cast<uint8_t*>(av_malloc(kBuf)), kBuf, 0, &m, ReadMem, nullptr, SeekMem);
    m.fmt = avformat_alloc_context();
    m.fmt->pb = m.avio;
    const AVInputFormat* bink = av_find_input_format("bink");
    if (avformat_open_input(&m.fmt, nullptr, bink, nullptr) < 0) {
        Log("Bink: not a Bink file");
        return false;
    }
    m.eof = false;
    return true;
}

AVCodecContext* OpenDecoder(AVStream* st) {
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) return nullptr;
    AVCodecContext* c = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(c, st->codecpar);
    if (avcodec_open2(c, codec, nullptr) < 0) {
        avcodec_free_context(&c);
        return nullptr;
    }
    return c;
}

void Free(Movie& m) {
    CloseDemux(m);
    if (m.vdec) avcodec_free_context(&m.vdec);
    for (Track& t : m.tracks)
        if (t.dec) avcodec_free_context(&t.dec);
    if (m.frame) av_frame_free(&m.frame);
    if (m.pkt) av_packet_free(&m.pkt);
    if (m.obj) HeapRelease(m.obj);
}

// The movie sound: the tracks mixed, from the audio thread.
void PullAudio(uint8_t* out, int len) {
    float* o = reinterpret_cast<float*>(out);
    const int n = len / 4;
    std::fill(o, o + n, 0.f);
    std::lock_guard<std::mutex> l(g_mutex);
    for (auto& [id, m] : g_movies) {
        if (m->paused) continue;
        for (Track& t : m->tracks) {
            const int k = int(std::min<size_t>(size_t(n), t.pcm.size()));
            for (int i = 0; i < k; ++i) o[i] += t.pcm[size_t(i)] * t.gain;
            t.pcm.erase(t.pcm.begin(), t.pcm.begin() + k);
        }
    }
    for (int i = 0; i < n; ++i) o[i] = std::max(-1.f, std::min(1.f, o[i]));
}

void QueueAudio(Track& t, const AVFrame* f) {
    const int ch = f->ch_layout.nb_channels;
    if (ch < 1) return;
    auto sample = [&](int c, int i) -> float {
        switch (f->format) {
            case AV_SAMPLE_FMT_FLTP: return reinterpret_cast<const float*>(f->data[c])[i];
            case AV_SAMPLE_FMT_FLT: return reinterpret_cast<const float*>(f->data[0])[i * ch + c];
            case AV_SAMPLE_FMT_S16P: return reinterpret_cast<const int16_t*>(f->data[c])[i] / 32768.f;
            case AV_SAMPLE_FMT_S16: return reinterpret_cast<const int16_t*>(f->data[0])[i * ch + c] / 32768.f;
            default: return 0.f;
        }
    };
    for (int i = 0; i < f->nb_samples; ++i) {
        t.pcm.push_back(sample(0, i));
        t.pcm.push_back(sample(ch > 1 ? 1 : 0, i));
    }
    const size_t cap = 2u * 48000u * 3u;  // 3 s: more means nobody is listening (a paused device)
    if (t.pcm.size() > cap) t.pcm.erase(t.pcm.begin(), t.pcm.begin() + long(t.pcm.size() - cap));
}

// Reads packets until one video frame is decoded (the movie's sound on the way); false at the end.
bool DecodeVideoFrame(Movie& m) {
    for (;;) {
        if (avcodec_receive_frame(m.vdec, m.frame) == 0) return true;
        if (m.eof) return false;
        if (av_read_frame(m.fmt, m.pkt) < 0) {
            m.eof = true;
            avcodec_send_packet(m.vdec, nullptr);
            continue;
        }
        if (m.pkt->stream_index == m.vstream) {
            avcodec_send_packet(m.vdec, m.pkt);
        } else {
            for (Track& t : m.tracks) {
                if (t.stream != m.pkt->stream_index) continue;
                if (avcodec_send_packet(t.dec, m.pkt) == 0) {
                    AVFrame* af = av_frame_alloc();
                    std::lock_guard<std::mutex> l(g_mutex);
                    while (avcodec_receive_frame(t.dec, af) == 0) QueueAudio(t, af);
                    av_frame_free(&af);
                }
            }
        }
        av_packet_unref(m.pkt);
    }
}

void CopyPlane(uint32_t dst, uint32_t pitch, uint32_t w, uint32_t h, const uint8_t* src, int linesize, uint8_t fill) {
    if (!dst || !pitch) return;
    for (uint32_t y = 0; y < h; ++y) {
        uint8_t* d = Ptr<uint8_t>(dst + y * pitch);
        if (src) memcpy(d, src + int64_t(y) * linesize, std::min<size_t>(w, size_t(std::abs(linesize))));
        else memset(d, fill, w);
    }
}

void ToFrameBuffers(Movie& m) {
    if (!m.fb) return;
    const uint32_t total = std::max<uint32_t>(1, R32(m.fb));
    m.buf = int((uint32_t(m.buf) + 1) % total);
    const uint32_t yw = R32(m.fb + 4), yh = R32(m.fb + 8), cw = R32(m.fb + 12), ch = R32(m.fb + 16);
    const uint32_t f = m.fb + 0x18 + 0x30 * uint32_t(m.buf);  // Y, cR, cB, A: {Allocate, Buffer, Pitch}
    const AVFrame* fr = m.frame;
    const uint32_t w = std::min<uint32_t>(yw, uint32_t(fr->width)), h = std::min<uint32_t>(yh, uint32_t(fr->height));
    const uint32_t w2 = std::min<uint32_t>(cw, uint32_t(fr->width + 1) / 2), h2 = std::min<uint32_t>(ch, uint32_t(fr->height + 1) / 2);
    CopyPlane(R32(f + 4), R32(f + 8), w, h, fr->data[0], fr->linesize[0], 0);
    CopyPlane(R32(f + 0x10), R32(f + 0x14), w2, h2, fr->data[2], fr->linesize[2], 128);  // cR = V
    CopyPlane(R32(f + 0x1c), R32(f + 0x20), w2, h2, fr->data[1], fr->linesize[1], 128);  // cB = U
    CopyPlane(R32(f + 0x28), R32(f + 0x2c), w, h, m.alpha ? fr->data[3] : nullptr, fr->linesize[3], 255);
    W32(m.fb + 0x14, uint32_t(m.buf));
}

Movie* Find(uint32_t h) {
    auto it = g_movies.find(h);
    return it == g_movies.end() ? nullptr : it->second.get();
}

// The whole file: from memory, from the game folder, or through the game's own reading (BINKIO.ReadHeader)
bool LoadFile(Movie& m, uint32_t name, uint32_t flags) {
    if (flags & BINKFROMMEMORY) {
        if ((R32(name) & 0xffffff) != 0x4b4942) {  // "BIK" (Bink 2 is "KB2": not this decoder)
            Log("Bink: memory movie without a Bink header");
            return false;
        }
        const uint32_t size = R32(name + 4) + 8;
        m.data.assign(Ptr<uint8_t>(name), Ptr<uint8_t>(name) + size);
        return true;
    }
    const std::string path = GuestStr(name);
    if (FILE* f = fopen(HostPath(path).c_str(), "rb")) {
        fseek(f, 0, SEEK_END);
        m.data.resize(size_t(ftell(f)));
        fseek(f, 0, SEEK_SET);
        const size_t got = fread(m.data.data(), 1, m.data.size(), f);
        fclose(f);
        m.data.resize(got);
        return got > 8;
    }
    if (!(flags & BINKIOPROCESSOR) || !g_io_open) {
        Log("Bink: %s not found", path.c_str());
        return false;
    }
    const uint32_t bio = HeapAllocate(0x200, true);
    if (!CallGuest(g_io_open, {bio, name, flags}, kStdcall)) {
        Log("Bink: the game could not open %s", path.c_str());
        HeapRelease(bio);
        return false;
    }
    const uint32_t read = R32(bio), close = R32(bio + 0x14);
    const uint32_t chunk = 1u << 20, buf = HeapAllocate(chunk, false);
    uint32_t got = CallGuest(read, {bio, 0, buf, 8}, kStdcall);
    bool ok = got == 8 && (R32(buf) & 0xffffff) == 0x4b4942;
    if (ok) {
        const uint32_t size = R32(buf + 4) + 8;
        m.data.assign(Ptr<uint8_t>(buf), Ptr<uint8_t>(buf) + 8);
        while (m.data.size() < size) {
            const uint32_t want = std::min<uint32_t>(chunk, uint32_t(size - m.data.size()));
            got = CallGuest(read, {bio, uint32_t(m.data.size()), buf, want}, kStdcall);
            if (!got) break;
            m.data.insert(m.data.end(), Ptr<uint8_t>(buf), Ptr<uint8_t>(buf) + got);
        }
        ok = m.data.size() == size;
        if (!ok) Log("Bink: %s read %zu of %u bytes", path.c_str(), m.data.size(), size);
    } else {
        Log("Bink: %s has no Bink header", path.c_str());
    }
    if (close) CallGuest(close, {bio}, kStdcall);
    HeapRelease(buf);
    HeapRelease(bio);
    return ok;
}

void WriteHeader(Movie& m) {
    const uint32_t b = m.obj;
    W32(b + 0, uint32_t(m.vdec->width));
    W32(b + 4, uint32_t(m.vdec->height));
    W32(b + 8, m.frames);
    W32(b + 12, std::max<uint32_t>(1, m.decoded));
    W32(b + 16, m.decoded > 1 ? m.decoded - 1 : 0);
    W32(b + 20, m.rate);
    W32(b + 24, m.rate_div);
}

bool Due(const Movie& m, uint32_t frame) {  // is it the time to show the frame after `frame`?
    const double t = double(frame) * double(m.rate_div) / double(std::max<uint32_t>(1, m.rate));
    return Clock::now() >= m.start + std::chrono::microseconds(int64_t(t * 1e6));
}
#endif

void Reg(const char* name, ImportFn fn) { new ImportReg("binkw32", name, fn); }

uint32_t BinkOpen(Ctx* c) {
#ifdef HAVE_FFMPEG
    const uint32_t name = Arg(c, 0), flags = Arg(c, 1);
    auto m = std::make_unique<Movie>();
    if (!LoadFile(*m, name, flags) || !OpenDemux(*m)) return 0;
    for (unsigned i = 0; i < m->fmt->nb_streams; ++i) {
        AVStream* st = m->fmt->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && m->vstream < 0) {
            m->vstream = int(i);
            m->vdec = OpenDecoder(st);
            m->rate = uint32_t(st->avg_frame_rate.num > 0 ? st->avg_frame_rate.num : st->time_base.den);
            m->rate_div = uint32_t(st->avg_frame_rate.num > 0 ? st->avg_frame_rate.den : st->time_base.num);
            m->frames = uint32_t(st->nb_frames > 0 ? st->nb_frames : st->duration > 0 ? st->duration : 0);
        }
    }
    if (!m->vdec) {
        Log("Bink: no video decoder");
        Free(*m);
        return 0;
    }
    // the sound: the tracks the game asked for (BinkSetSoundTrack), by the track id in the file
    int audio_index = 0;
    for (unsigned i = 0; i < m->fmt->nb_streams; ++i) {
        AVStream* st = m->fmt->streams[i];
        if (st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) continue;
        const int id = st->id ? st->id : audio_index;
        ++audio_index;
        const bool wanted = g_tracks.empty() ? audio_index == 1
                                             : std::find(g_tracks.begin(), g_tracks.end(), uint32_t(id)) != g_tracks.end();
        if (!wanted) continue;
        Track t;
        t.stream = int(i);
        t.id = id;
        t.dec = OpenDecoder(st);
        if (!t.dec) continue;
        if (!m->audio_rate) m->audio_rate = t.dec->sample_rate;
        m->tracks.push_back(std::move(t));
    }
    m->alpha = m->vdec->pix_fmt == AV_PIX_FMT_YUVA420P;
    m->frame = av_frame_alloc();
    m->pkt = av_packet_alloc();
    m->obj = HeapAllocate(kBinkSize, true);
    m->start = Clock::now();
    WriteHeader(*m);
    W32(m->obj + 32, flags);
    W32(m->obj + 40, uint32_t(m->data.size()));
    Log("Bink: %s %dx%d, %u frames at %.2f fps, %zu of %d audio tracks%s", flags & BINKFROMMEMORY ? "(memory)" : GuestStr(name).c_str(),
        m->vdec->width, m->vdec->height, m->frames, double(m->rate) / double(m->rate_div), m->tracks.size(), audio_index,
        m->alpha ? ", alpha" : "");
    if (!m->tracks.empty()) {
        if (AudioOpenFn open = AudioOutputOpen()) open(1, m->audio_rate, 2, kAudioF32, PullAudio);
    }
    const uint32_t h = m->obj;
    std::lock_guard<std::mutex> l(g_mutex);
    g_movies[h] = std::move(m);
    return h;
#else
    Log("Bink: no decoder in this build");
    return 0;
#endif
}

#ifdef HAVE_FFMPEG
// BINKFRAMEBUFFERS: TotalFrames, YABufferWidth, YABufferHeight, cRcBBufferWidth, cRcBBufferHeight, FrameNum,
// Frames[2] of {Y, cR, cB, A} planes {Allocate, Buffer, BufferPitch}
uint32_t BinkGetFrameBuffersInfo(Ctx* c) {
    Movie* m = Find(Arg(c, 0));
    const uint32_t fb = Arg(c, 1);
    if (!m || !fb) return 0;
    memset(Ptr(fb), 0, 0x18 + 2 * 0x30);
    W32(fb, 2);
    W32(fb + 4, uint32_t(m->vdec->width));
    W32(fb + 8, uint32_t(m->vdec->height));
    W32(fb + 12, uint32_t(m->vdec->width + 1) / 2);
    W32(fb + 16, uint32_t(m->vdec->height + 1) / 2);
    for (uint32_t i = 0; i < 2; ++i) {
        const uint32_t f = fb + 0x18 + 0x30 * i;
        W32(f, 1);
        W32(f + 0xc, 1);
        W32(f + 0x18, 1);
        W32(f + 0x24, m->alpha ? 1 : 0);
    }
    return 0;
}
uint32_t BinkRegisterFrameBuffers(Ctx* c) {
    if (Movie* m = Find(Arg(c, 0))) {
        m->fb = Arg(c, 1);
        m->buf = int(std::max<uint32_t>(1, R32(m->fb))) - 1;
    }
    return 0;
}
uint32_t BinkDoFrame(Ctx* c) {
    Movie* m = Find(Arg(c, 0));
    if (!m) return 0;
    uint32_t want = R32(m->obj + 12);  // FrameNum (1-based)
    if (want == 0) want = 1;
    if (want <= m->decoded && want != m->decoded) {  // back to the start (a loop)
        if (!OpenDemux(*m)) return 0;
        avcodec_flush_buffers(m->vdec);
        for (Track& t : m->tracks) avcodec_flush_buffers(t.dec);
        m->decoded = 0;
    }
    if (want == m->decoded) return 0;
    while (m->decoded < want) {
        if (!DecodeVideoFrame(*m)) break;
        ++m->decoded;
    }
    ToFrameBuffers(*m);
    W32(m->obj + 16, m->decoded > 1 ? m->decoded - 1 : 0);
    return 0;
}
uint32_t BinkNextFrame(Ctx* c) {
    Movie* m = Find(Arg(c, 0));
    if (!m) return 0;
    uint32_t n = R32(m->obj + 12);
    if (m->frames && n >= m->frames) {
        n = 1;  // after the last frame: the first (the game stops at the last frame itself)
        m->start = Clock::now();
    } else {
        ++n;
    }
    W32(m->obj + 12, n);
    return 0;
}
uint32_t BinkWait(Ctx* c) {  // 1: too early for the next frame
    Movie* m = Find(Arg(c, 0));
    if (!m) return 0;
    if (m->paused) return 1;
    return Due(*m, R32(m->obj + 12)) ? 0 : 1;
}
uint32_t BinkShouldSkip(Ctx* c) {  // behind by more than two frames: skip
    Movie* m = Find(Arg(c, 0));
    if (!m || m->paused) return 0;
    const uint32_t n = R32(m->obj + 12);
    return m->frames && n + 2 < m->frames && Due(*m, n + 2) ? 1 : 0;
}
uint32_t BinkPause(Ctx* c) {
    Movie* m = Find(Arg(c, 0));
    if (!m) return 0;
    const bool p = Arg(c, 1) != 0;
    std::lock_guard<std::mutex> l(g_mutex);
    if (p && !m->paused) m->pause_at = Clock::now();
    if (!p && m->paused) m->start += Clock::now() - m->pause_at;
    m->paused = p;
    return p;
}
uint32_t BinkClose(Ctx* c) {
    std::unique_ptr<Movie> m;
    bool none;
    {
        std::lock_guard<std::mutex> l(g_mutex);
        auto it = g_movies.find(Arg(c, 0));
        if (it == g_movies.end()) return 0;
        m = std::move(it->second);
        g_movies.erase(it);
        none = g_movies.empty();
    }
    if (none) {
        if (AudioCloseFn close = AudioOutputClose()) close(1);
    }
    Free(*m);
    return 0;
}
uint32_t BinkSetVolume(Ctx* c) {  // (bink, track id, volume: 32768 = full)
    Movie* m = Find(Arg(c, 0));
    if (!m) return 0;
    std::lock_guard<std::mutex> l(g_mutex);
    for (Track& t : m->tracks)
        if (uint32_t(t.id) == Arg(c, 1)) t.gain = float(Arg(c, 2)) / 32768.f;
    return 0;
}
#endif

uint32_t BinkGetTrackID(Ctx* c) { return Arg(c, 1); }
uint32_t BinkSetSoundTrack(Ctx* c) {
    g_tracks.clear();
    for (uint32_t i = 0; i < Arg(c, 0) && i < 16; ++i) g_tracks.push_back(R32(Arg(c, 1) + 4 * i));
    return 0;
}
uint32_t BinkSetIO(Ctx* c) {
    g_io_open = Arg(c, 0);
    return 0;
}
uint32_t BinkOpenDirectSound(Ctx*) { return 1; }  // the "sound system" handle the game passes on: we play ourselves
uint32_t Zero(Ctx*) { return 0; }

struct Registrar {
    Registrar() {
        Reg("_BinkOpen@8", BinkOpen);
        Reg("_BinkGetTrackID@8", BinkGetTrackID);
        Reg("_BinkSetSoundTrack@8", BinkSetSoundTrack);
        Reg("_BinkSetIO@4", BinkSetIO);
        Reg("_BinkOpenDirectSound@4", BinkOpenDirectSound);
        Reg("_BinkSetSoundSystem@8", BinkOpenDirectSound);
        Reg("_BinkSetMemory@8", Zero);
        Reg("_BinkSetIOSize@4", Zero);
#ifdef HAVE_FFMPEG
        Reg("_BinkGetFrameBuffersInfo@8", BinkGetFrameBuffersInfo);
        Reg("_BinkRegisterFrameBuffers@8", BinkRegisterFrameBuffers);
        Reg("_BinkDoFrame@4", BinkDoFrame);
        Reg("_BinkNextFrame@4", BinkNextFrame);
        Reg("_BinkWait@4", BinkWait);
        Reg("_BinkShouldSkip@4", BinkShouldSkip);
        Reg("_BinkPause@8", BinkPause);
        Reg("_BinkClose@4", BinkClose);
        Reg("_BinkSetVolume@12", BinkSetVolume);
#endif
    }
} g_registrar;

}  // namespace
}  // namespace rt
