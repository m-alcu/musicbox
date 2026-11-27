#include "playback.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <thread>

#include "images.h"
#include "openmpt.h"
#include "pocketmod.h"
#include "probe.h"

#define DR_MP3_IMPLEMENTATION
#include "dr_mp3.h"

#define MINIMP4_IMPLEMENTATION
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wimplicit-fallthrough"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
#include "minimp4.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#ifndef _WIN32
#include <dlfcn.h>
#endif

namespace playback {
namespace {

constexpr size_t kModCapSeconds = 30 * 60;  // one pass of a module, at most

// ------------------------------------------------------------ decoded data

struct RowEvent {
    uint32_t frame;  // first PCM frame of this row
    int16_t order, pattern, row, speed, tempo;
};

struct Decoded {
    int freq = 0, channels = 0;
    std::vector<int16_t> pcm;            // interleaved S16
    // tracker data (modules via libopenmpt)
    void* infoMod = nullptr;             // separate module used for queries
    int tkChannels = 0;
    std::vector<RowEvent> timeline;
    std::vector<int> orderPat, patRows;
    std::vector<std::string> instruments;

    Decoded() = default;
    Decoded(const Decoded&) = delete;
    Decoded& operator=(const Decoded&) = delete;
    ~Decoded() {
        if (infoMod) openmpt::api().destroy(infoMod);
    }
};

struct Job {
    std::string path;
    int64_t token = 0;
    int deviceRate = 44100;
    std::atomic<bool> cancel{false}, done{false};
    bool ok = false;
    std::string err;
    std::unique_ptr<Decoded> result;
    std::thread th;
};

// ------------------------------------------------------------------- m4a

struct FaadFrameInfo {
    unsigned long bytesconsumed;
    unsigned long samples;
    unsigned char channels;
    unsigned char error;
    unsigned long samplerate;
    unsigned char sbr;
    unsigned char object_type;
    unsigned char header_type;
    unsigned char num_front_channels;
    unsigned char num_side_channels;
    unsigned char num_back_channels;
    unsigned char num_lfe_channels;
    unsigned char channel_position[64];
    unsigned char ps;
};

struct FaadApi {
    void* (*Open)();
    char  (*Init2)(void*, unsigned char* dsi, unsigned long dsiBytes,
                   unsigned long* sampleRate, unsigned char* channels);
    void* (*Decode)(void*, FaadFrameInfo*, unsigned char*, unsigned long);
    void  (*Close)(void*);
    bool ok;
};

const FaadApi& faad() {
    static FaadApi api = [] {
        FaadApi a{};
#ifndef _WIN32
        void* so = dlopen("libfaad.so.2", RTLD_NOW | RTLD_LOCAL);
        if (!so) so = dlopen("libfaad.so", RTLD_NOW | RTLD_LOCAL);
        if (!so) so = dlopen("libfaad.2.dylib", RTLD_NOW | RTLD_LOCAL);
        if (so) {
            a.Open   = (decltype(a.Open))dlsym(so, "NeAACDecOpen");
            a.Init2  = (decltype(a.Init2))dlsym(so, "NeAACDecInit2");
            a.Decode = (decltype(a.Decode))dlsym(so, "NeAACDecDecode");
            a.Close  = (decltype(a.Close))dlsym(so, "NeAACDecClose");
            a.ok = a.Open && a.Init2 && a.Decode && a.Close;
        }
#endif
        return a;
    }();
    return api;
}

int mp4ReadCb(int64_t offset, void* buffer, size_t size, void* token) {
    const std::vector<uint8_t>* file = (const std::vector<uint8_t>*)token;
    if (offset < 0 || (uint64_t)offset + size > file->size()) return 1;
    std::memcpy(buffer, file->data() + offset, size);
    return 0;
}

bool decodeM4a(Job& job, Decoded& d) {
    const FaadApi& fa = faad();
    if (!fa.ok) { job.err = "libfaad2 not available (needed for .m4a)"; return false; }
    std::vector<uint8_t> file = images::readFile(job.path, 1024u * 1024 * 1024);
    if (file.empty()) { job.err = "cannot read file"; return false; }

    MP4D_demux_t mp4{};
    if (!MP4D_open(&mp4, mp4ReadCb, &file, (int64_t)file.size())) {
        job.err = "not a valid MP4";
        return false;
    }
    int nt = -1;
    for (unsigned t = 0; t < mp4.track_count; ++t) {
        unsigned oti = mp4.track[t].object_type_indication;
        if (mp4.track[t].handler_type == MP4D_HANDLER_TYPE_SOUN &&
            (oti == MP4_OBJECT_TYPE_AUDIO_ISO_IEC_14496_3 ||
             (oti >= MP4_OBJECT_TYPE_AUDIO_ISO_IEC_13818_7_MAIN_PROFILE &&
              oti <= MP4_OBJECT_TYPE_AUDIO_ISO_IEC_13818_7_SSR_PROFILE))) {
            nt = (int)t;
            break;
        }
    }
    if (nt < 0) {
        job.err = "no AAC track (ALAC is not supported)";
        MP4D_close(&mp4);
        return false;
    }
    MP4D_track_t* tr = mp4.track + nt;
    void* h = fa.Open();
    unsigned long initRate = 0;
    unsigned char initCh = 0;
    if (!h || fa.Init2(h, tr->dsi, tr->dsi_bytes, &initRate, &initCh) < 0) {
        if (h) fa.Close(h);
        MP4D_close(&mp4);
        job.err = "AAC decoder init failed";
        return false;
    }
    for (unsigned i = 0; i < tr->sample_count && !job.cancel; ++i) {
        unsigned frameBytes = 0, ts = 0, dur = 0;
        MP4D_file_offset_t ofs =
            MP4D_frame_offset(&mp4, (unsigned)nt, i, &frameBytes, &ts, &dur);
        if (!frameBytes || ofs + frameBytes > file.size()) break;
        FaadFrameInfo fi{};
        void* out = fa.Decode(h, &fi, file.data() + ofs, frameBytes);
        if (fi.error || !out || !fi.samples) continue;
        // decoded info is authoritative: HE-AAC (SBR) doubles the rate
        if (!d.freq) { d.freq = (int)fi.samplerate; d.channels = fi.channels; }
        const int16_t* s = (const int16_t*)out;
        d.pcm.insert(d.pcm.end(), s, s + fi.samples);
    }
    fa.Close(h);
    MP4D_close(&mp4);
    if (d.pcm.empty() || !d.freq || !d.channels) {
        job.err = "no decodable AAC frames";
        return false;
    }
    return true;
}

// ------------------------------------------------------------- mp3 / wav

bool decodeMp3(Job& job, Decoded& d) {
    drmp3_config cfg{};
    drmp3_uint64 frames = 0;
    drmp3_int16* pcm = drmp3_open_file_and_read_pcm_frames_s16(
        job.path.c_str(), &cfg, &frames, nullptr);
    if (!pcm) { job.err = "not a decodable MP3"; return false; }
    d.freq = (int)cfg.sampleRate;
    d.channels = (int)cfg.channels;
    d.pcm.assign(pcm, pcm + frames * cfg.channels);
    drmp3_free(pcm, nullptr);
    return !d.pcm.empty();
}

bool decodeWav(Job& job, Decoded& d) {
    SDL_AudioSpec spec{};
    Uint8* buf = nullptr;
    Uint32 len = 0;
    if (!SDL_LoadWAV(job.path.c_str(), &spec, &buf, &len)) {
        job.err = SDL_GetError();
        return false;
    }
    // normalise to S16 at the file's own rate/channels
    SDL_AudioSpec dst = spec;
    dst.format = SDL_AUDIO_S16;
    Uint8* out = nullptr;
    int outLen = 0;
    bool ok = SDL_ConvertAudioSamples(&spec, buf, (int)len, &dst, &out, &outLen);
    SDL_free(buf);
    if (!ok) { job.err = SDL_GetError(); return false; }
    d.freq = spec.freq;
    d.channels = spec.channels;
    d.pcm.assign((const int16_t*)out, (const int16_t*)out + outLen / 2);
    SDL_free(out);
    return !d.pcm.empty();
}

// --------------------------------------------------------------- modules

int16_t toS16(float v) {
    return (int16_t)std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f);
}

void captureModuleInfo(void* mod, Decoded& d) {
    const openmpt::Api& api = openmpt::api();
    if (!api.okInfo) return;
    d.tkChannels = std::max(0, api.numChannels(mod));
    for (int o = 0, n = api.numOrders(mod); o < n; ++o)
        d.orderPat.push_back(api.orderPattern(mod, o));
    for (int p = 0, n = api.numPatterns(mod); p < n; ++p)
        d.patRows.push_back(api.patternRows(mod, p));
    int ni = api.numInstruments(mod);
    int count = ni > 0 ? ni : api.numSamples(mod);
    for (int i = 0; i < count; ++i)
        d.instruments.push_back(openmpt::take(
            ni > 0 ? api.instrumentName(mod, i) : api.sampleName(mod, i)));
}

bool renderOpenmpt(Job& job, const std::vector<uint8_t>& file, int rate,
                   Decoded& d) {
    const openmpt::Api& api = openmpt::api();
    if (!api.ok) return false;
    void* mod = api.create(file.data(), file.size(), nullptr, nullptr, nullptr,
                           nullptr, nullptr, nullptr, nullptr);
    if (!mod) return false;
    api.setRepeat(mod, 0);  // one pass: a 0-frame read marks the end
    captureModuleInfo(mod, d);

    float buf[512 * 2];
    size_t frames = 0;
    const size_t cap = (size_t)rate * kModCapSeconds;
    while (frames < cap && !job.cancel) {
        if (api.okInfo && d.tkChannels) {
            int order = api.curOrder(mod), row = api.curRow(mod);
            if (d.timeline.empty() || d.timeline.back().order != order ||
                d.timeline.back().row != row) {
                int pat = order >= 0 && order < (int)d.orderPat.size()
                              ? d.orderPat[order] : -1;
                d.timeline.push_back({(uint32_t)frames, (int16_t)order,
                                      (int16_t)pat, (int16_t)row,
                                      (int16_t)api.curSpeed(mod),
                                      (int16_t)api.curTempo(mod)});
            }
        }
        size_t n = api.readF32(mod, rate, 512, buf);
        if (n == 0) break;
        for (size_t i = 0; i < n * 2; ++i) d.pcm.push_back(toS16(buf[i]));
        frames += n;
    }
    api.destroy(mod);
    if (d.pcm.empty()) return false;
    d.freq = rate;
    d.channels = 2;
    // a second instance answers pattern-cell queries from the UI thread
    if (api.okInfo && d.tkChannels)
        d.infoMod = api.create(file.data(), file.size(), nullptr, nullptr,
                               nullptr, nullptr, nullptr, nullptr, nullptr);
    return true;
}

bool renderPocketmod(Job& job, const std::vector<uint8_t>& file, int rate,
                     Decoded& d) {
    pocketmod_context ctx;
    if (!pocketmod_init(&ctx, file.data(), (int)file.size(), rate)) return false;
    const size_t cap = (size_t)rate * 2 * kModCapSeconds;
    float buf[2048];
    while (pocketmod_loop_count(&ctx) == 0 && d.pcm.size() < cap && !job.cancel) {
        int bytes = pocketmod_render(&ctx, buf, sizeof buf);
        if (bytes <= 0) break;
        for (int i = 0; i < bytes / (int)sizeof(float); ++i)
            d.pcm.push_back(toS16(buf[i]));
    }
    d.freq = rate;
    d.channels = 2;
    return !d.pcm.empty();
}

bool decodeModule(Job& job, Decoded& d) {
    std::vector<uint8_t> file = images::readFile(job.path, 256u * 1024 * 1024);
    if (file.empty()) { job.err = "cannot read file"; return false; }
    if (renderOpenmpt(job, file, job.deviceRate, d)) return true;
    d.pcm.clear();                      // drop a partial openmpt capture
    d.timeline.clear();
    d.orderPat.clear();
    d.patRows.clear();
    d.instruments.clear();
    d.tkChannels = 0;
    if (renderPocketmod(job, file, job.deviceRate, d)) return true;
    job.err = openmpt::api().ok
                  ? "not a playable module"
                  : "not a ProTracker MOD (other formats need libopenmpt)";
    return false;
}

void runJob(Job* job) {
    auto d = std::make_unique<Decoded>();
    std::string lowerPath = job->path;
    for (char& c : lowerPath) c = (char)std::tolower((unsigned char)c);
    auto ends = [&](const char* s) {
        size_t n = std::strlen(s);
        return lowerPath.size() >= n &&
               lowerPath.compare(lowerPath.size() - n, n, s) == 0;
    };
    bool ok;
    if (probe::kindOf(job->path) == probe::Kind::Module) ok = decodeModule(*job, *d);
    else if (ends(".m4a")) ok = decodeM4a(*job, *d);
    else if (ends(".wav")) ok = decodeWav(*job, *d);
    else ok = decodeMp3(*job, *d);
    if (job->cancel) ok = false;
    job->ok = ok;
    if (ok) job->result = std::move(d);
    job->done = true;
}

// ----------------------------------------------------------------- state

bool              g_ok = false;
SDL_AudioDeviceID g_dev = 0;
SDL_AudioSpec     g_devSpec{};
SDL_AudioStream*  g_stream = nullptr;

std::unique_ptr<Decoded> g_cur;
int64_t g_curToken = 0;
size_t  g_cursor = 0;          // samples (not frames) already fed
bool    g_paused = false;
float   g_volume = 0.8f;

std::list<std::unique_ptr<Job>> g_jobs;  // newest last
int64_t g_errToken = 0;
std::string g_err;
bool g_hasErr = false;

size_t samplesPerSec() { return g_cur ? (size_t)g_cur->freq * g_cur->channels : 0; }

void topUp() {
    if (!g_stream || !g_cur || g_paused) return;
    const size_t total = g_cur->pcm.size();
    if (g_cursor >= total) return;
    const int ahead = (int)samplesPerSec();  // bytes of S16 ≈ 0.5 s
    // chunks of ~1/8 s, a whole number of frames (SDL rejects partial frames)
    const size_t ch = (size_t)g_cur->channels;
    const size_t step = std::max<size_t>(ch, samplesPerSec() / 8 / ch * ch);
    while (g_cursor < total && SDL_GetAudioStreamQueued(g_stream) < ahead) {
        size_t chunk = std::min(step, total - g_cursor);
        if (!SDL_PutAudioStreamData(g_stream, g_cur->pcm.data() + g_cursor,
                                    (int)(chunk * 2)))
            break;
        g_cursor += chunk;
    }
    if (g_cursor >= total) SDL_FlushAudioStream(g_stream);
}

void freeTrack() {
    if (g_stream) {
        SDL_UnbindAudioStream(g_stream);
        SDL_DestroyAudioStream(g_stream);
        g_stream = nullptr;
    }
    g_cur.reset();
    g_curToken = 0;
    g_cursor = 0;
}

void startTrack(std::unique_ptr<Decoded> d, int64_t token) {
    freeTrack();
    g_cur = std::move(d);
    g_curToken = token;
    g_paused = false;
    if (!g_ok) return;
    SDL_AudioSpec spec{SDL_AUDIO_S16, g_cur->channels, g_cur->freq};
    g_stream = SDL_CreateAudioStream(&spec, &g_devSpec);
    if (!g_stream) return;
    SDL_SetAudioStreamGain(g_stream, g_volume);
    if (!SDL_BindAudioStream(g_dev, g_stream)) {
        SDL_DestroyAudioStream(g_stream);
        g_stream = nullptr;
        return;
    }
    // pausing pauses the device; make sure it runs for the new stream
    SDL_ResumeAudioStreamDevice(g_stream);
    topUp();
}

size_t playedSamples() {
    if (!g_cur) return 0;
    size_t queued = g_stream ? (size_t)SDL_GetAudioStreamQueued(g_stream) / 2 : 0;
    // queued bytes are in the stream's *input* format (S16)
    return g_cursor > queued ? g_cursor - queued : 0;
}

}  // namespace

bool init() {
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
        std::fprintf(stderr, "playback: SDL_INIT_AUDIO failed: %s\n", SDL_GetError());
        return false;
    }
    g_dev = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, nullptr);
    if (!g_dev) {
        std::fprintf(stderr, "playback: no audio device: %s\n", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_AUDIO);
        return false;
    }
    SDL_GetAudioDeviceFormat(g_dev, &g_devSpec, nullptr);
    g_ok = true;
    return true;
}

bool ready() { return g_ok; }

void shutdown() {
    for (auto& j : g_jobs) {
        j->cancel = true;
        if (j->th.joinable()) j->th.join();
    }
    g_jobs.clear();
    freeTrack();
    if (g_dev) SDL_CloseAudioDevice(g_dev);
    g_dev = 0;
    if (g_ok) SDL_QuitSubSystem(SDL_INIT_AUDIO);
    g_ok = false;
}

void load(const std::string& path, int64_t token) {
    for (auto& j : g_jobs) j->cancel = true;  // only the newest request wins
    auto job = std::make_unique<Job>();
    job->path = path;
    job->token = token;
    job->deviceRate = (g_ok && g_devSpec.freq >= 8000) ? g_devSpec.freq : 44100;
    Job* raw = job.get();
    job->th = std::thread(runJob, raw);
    g_jobs.push_back(std::move(job));
}

int64_t loadingToken() {
    for (auto it = g_jobs.rbegin(); it != g_jobs.rend(); ++it)
        if (!(*it)->cancel) return (*it)->token;
    return 0;
}

int64_t currentToken() { return g_curToken; }

bool takeError(int64_t& token, std::string& err) {
    if (!g_hasErr) return false;
    token = g_errToken;
    err = g_err;
    g_hasErr = false;
    return true;
}

void stop() {
    for (auto& j : g_jobs) j->cancel = true;
    freeTrack();
}

void setPaused(bool p) {
    if (g_paused == p) return;
    g_paused = p;
    if (!g_stream) return;
    if (p) SDL_PauseAudioStreamDevice(g_stream);
    else   SDL_ResumeAudioStreamDevice(g_stream);
}

bool paused() { return g_paused; }
bool active() { return g_cur != nullptr; }

bool finished() {
    if (!g_cur) return false;
    if (!g_stream) return false;  // no device: there is no clock to finish
    return g_cursor >= g_cur->pcm.size() &&
           SDL_GetAudioStreamQueued(g_stream) == 0 &&
           SDL_GetAudioStreamAvailable(g_stream) == 0;
}

double duration() {
    size_t sps = samplesPerSec();
    return sps ? (double)g_cur->pcm.size() / sps : 0.0;
}

double position() {
    size_t sps = samplesPerSec();
    return sps ? (double)playedSamples() / sps : 0.0;
}

void seekTo(double secs) {
    if (!g_cur) return;
    secs = std::clamp(secs, 0.0, duration());
    size_t off = (size_t)(secs * g_cur->freq) * g_cur->channels;
    g_cursor = std::min(off, g_cur->pcm.size());
    if (g_stream) {
        SDL_ClearAudioStream(g_stream);
        topUp();
    }
}

int channels()   { return g_cur ? g_cur->channels : 0; }
int sampleRate() { return g_cur ? g_cur->freq : 0; }

int visSamples(float* out, int n) {
    if (!g_cur) return 0;
    const int ch = g_cur->channels;
    size_t s = playedSamples() / ch * ch;
    int got = 0;
    for (; got < n && s + ch <= g_cur->pcm.size(); ++got, s += ch) {
        int acc = 0;
        for (int c = 0; c < ch; ++c) acc += g_cur->pcm[s + c];
        out[got] = acc / (32768.0f * ch);
    }
    return got;
}

void setVolume(float v) {
    g_volume = std::clamp(v, 0.0f, 1.0f);
    if (g_stream) SDL_SetAudioStreamGain(g_stream, g_volume);
}

float volume() { return g_volume; }

// ----------------------------------------------------------- tracker data

int trackerChannels() { return g_cur && g_cur->infoMod ? g_cur->tkChannels : 0; }

int trackerPatternRows(int pattern) {
    if (!g_cur || pattern < 0 || pattern >= (int)g_cur->patRows.size()) return 0;
    return g_cur->patRows[pattern];
}

bool trackerState(TrackerState& out) {
    if (!trackerChannels() || g_cur->timeline.empty()) return false;
    uint32_t frame = (uint32_t)(playedSamples() / g_cur->channels);
    const auto& tl = g_cur->timeline;
    auto it = std::upper_bound(tl.begin(), tl.end(), frame,
                               [](uint32_t f, const RowEvent& e) { return f < e.frame; });
    const RowEvent& e = it == tl.begin() ? *it : *(it - 1);
    out = {e.order, e.pattern, e.row, trackerPatternRows(e.pattern), e.speed,
           e.tempo};
    return true;
}

std::string trackerCell(int pattern, int row, int channel, int width) {
    if (!trackerChannels() || channel < 0 || channel >= g_cur->tkChannels ||
        row < 0 || row >= trackerPatternRows(pattern))
        return "";
    const openmpt::Api& api = openmpt::api();
    return openmpt::take(
        api.formatCell(g_cur->infoMod, pattern, row, channel, (size_t)width, 1));
}

const std::vector<std::string>& trackerInstruments() {
    static const std::vector<std::string> kNone;
    return g_cur ? g_cur->instruments : kNone;
}

// ----------------------------------------------------------------- update

void update() {
    for (auto it = g_jobs.begin(); it != g_jobs.end();) {
        Job& j = **it;
        if (!j.done) { ++it; continue; }
        if (j.th.joinable()) j.th.join();
        if (!j.cancel) {
            if (j.ok) {
                startTrack(std::move(j.result), j.token);
            } else {
                g_hasErr = true;
                g_errToken = j.token;
                g_err = j.err.empty() ? "cannot decode" : j.err;
            }
        }
        it = g_jobs.erase(it);
    }
    topUp();
}

}  // namespace playback
