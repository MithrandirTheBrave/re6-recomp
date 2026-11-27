// SPDX-License-Identifier: GPL-3.0-or-later
// nn::audio audio renderer (the SDK's high-level API: voices, sub mixes, the final mix, splitters, effects, the
// device sink). Resident Evil 6 mixes all its sound with it; MH Rise used Wwise over an AudioOut instead.
//
// On the Switch these functions build an update for the audren service and the ADSP mixes. Here the SDK is gone, so
// the API calls change our own state directly (each game object keeps a pointer to ours in its first 8 bytes, as
// the SDK keeps a pointer to its info there), and a thread of ours mixes a 5 ms frame (sample_count samples) at a
// time into an AudioOut of our own (audio.cpp: the process-wide AAudio queue and its clock), signalling the
// renderer's event after every frame, as the ADSP does. Layouts checked against the disassembly of RE6's sdk:
// AudioRendererParameter (0x3c bytes), WaveBuffer, BiquadFilterParameter, DownMixParameter, the memory pool states.
//
// The DSP follows Eden's audio_core (GPL-3.0-or-later; yuzu, GPL-2.0-or-later): DSP-ADPCM decoding, the wave buffer
// rules (DecodeFromWaveBuffers), the aux send/return layout (each frame: one block of sample_count samples per
// channel), the I3DL2 reverb, the 6 -> 2 channel downmix and the voice biquad filters. Mix buffers are floats in
// 16-bit sample units (Eden's s32 mix buffers hold the same values).

#include <pthread.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <numbers>
#include <thread>
#include <vector>

#include "nnsdk/audio_out.h"
#include "nnsdk/os.h"
#include "nnsdk/types.h"
#include "nnsdk/nvn/flags.h"

namespace nn::os {
class SystemEvent;  // its first member is the SystemEventType: same address
}

namespace nn::audio {

// --- The SDK's types (names as in the imports' mangling) ---

struct AudioRendererParameter {
    int32_t sample_rate;               // 0x00 48000
    int32_t sample_count;              // 0x04 240
    int32_t mix_buffer_count;          // 0x08
    int32_t sub_mix_count;             // 0x0c
    int32_t voice_count;               // 0x10
    int32_t sink_count;                // 0x14
    int32_t effect_count;              // 0x18
    int32_t performance_frame_count;   // 0x1c
    bool voice_drop;                   // 0x20
    int32_t splitter_count;            // 0x24
    int32_t splitter_send_channel_count;  // 0x28
    int32_t rendering_device;          // 0x2c
    int32_t execution_mode;            // 0x30
    int32_t unknown34;                 // 0x34
    uint32_t revision;                 // 0x38
};
static_assert(sizeof(AudioRendererParameter) == 0x3c);

struct AudioRendererHandle {  // 16 bytes: in x0/x1
    void* handle;
    void* context;
};
struct AudioRendererConfig {
    void* impl;
};
struct MemoryPoolType {
    void* impl;
};
struct VoiceType {
    enum PlayState { PlayState_Started = 0, PlayState_Stopped = 1, PlayState_Paused = 2 };
    void* impl;
};
struct SubMixType {
    void* impl;
};
struct FinalMixType {
    void* impl;
};
struct SplitterType {
    void* impl;
};
struct AuxType {
    void* impl;
};
struct I3dl2ReverbType {
    void* impl;
};
struct BufferMixerType {
    void* impl;
};
struct DeviceSinkType {
    struct DownMixParameter {
        float coeff[4];  // front, center, lfe, back
    };
    void* impl;
};

enum SampleFormat {
    SampleFormat_Invalid = 0,
    SampleFormat_PcmInt8 = 1,
    SampleFormat_PcmInt16 = 2,
    SampleFormat_PcmInt24 = 3,
    SampleFormat_PcmInt32 = 4,
    SampleFormat_PcmFloat = 5,
    SampleFormat_Adpcm = 6,
};

struct WaveBuffer {
    const void* buffer;      // 0x00
    size_t size;             // 0x08
    int32_t start_offset;    // 0x10 (samples)
    int32_t end_offset;      // 0x14
    bool loop;               // 0x18
    bool end_of_stream;      // 0x19
    const void* context;     // 0x20 (AdpcmContext)
    size_t context_size;     // 0x28
};
static_assert(sizeof(WaveBuffer) == 0x30);

struct BiquadFilterParameter {
    bool enable;
    int16_t numerator[3];    // Q14
    int16_t denominator[2];  // Q14, already negated
};
static_assert(sizeof(BiquadFilterParameter) == 12);

namespace {

constexpr int kMaxChannels = 6;
constexpr int kMaxMixBuffers = 24;
constexpr int kMaxWaveBuffers = 4;
constexpr int kHistory = 3;  // input samples kept for the cubic resampler

int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

bool verbose() { return NVN_FLAG("verbose_log"); }

// --- Objects ---

struct Mix;
struct Splitter;
struct Effect;

struct Destination {  // where a voice or a sub mix sends its channels
    Mix* mix = nullptr;
    Splitter* splitter = nullptr;
};

struct Mix {
    bool final = false;
    int sample_rate = 48000;
    int buffers = 0;
    Destination dest;
    float vol[kMaxMixBuffers][kMaxMixBuffers] = {};   // [source buffer][destination buffer]
    float prev[kMaxMixBuffers][kMaxMixBuffers] = {};
    std::vector<Effect*> effects;                     // in the order added
    std::vector<float> data;                          // buffers * sample_count
    float* buf(int i, int n) { return data.data() + size_t(i) * n; }
};

struct Splitter {
    int sample_rate = 48000, channels = 0;
    struct Dest {
        Mix* mix = nullptr;
        float vol[kMaxChannels][kMaxMixBuffers] = {};  // [source channel][destination buffer]
        float prev[kMaxChannels][kMaxMixBuffers] = {};
    };
    std::vector<Dest> dests;
};

struct WaveBuf {
    const WaveBuffer* user;
    const uint8_t* buffer;
    size_t size;
    int32_t start, end;
    bool loop, eos;
    const uint8_t* context;
    size_t context_size;
};

struct Biquad {
    bool enable = false;
    float b[3] = {}, a[2] = {};
    float s[kMaxChannels][4] = {};  // x1 x2 y1 y2
};

struct Voice {
    int sample_rate = 48000, channels = 1, priority = 0;
    SampleFormat format = SampleFormat_PcmInt16;
    int16_t coefficients[16] = {};
    int play_state = VoiceType::PlayState_Stopped;
    float pitch = 1.0f;
    Destination dest;
    float vol[kMaxChannels][kMaxMixBuffers] = {};   // direct mix: [channel][destination buffer]
    float prev[kMaxChannels][kMaxMixBuffers] = {};
    Biquad biquad[2];
    std::deque<WaveBuf> queue;                    // appended, not finished (at most 4)
    std::deque<const WaveBuffer*> released;       // finished, for GetReleasedWaveBuffer
    int32_t offset = 0;                           // samples into queue.front() (from its start offset)
    int64_t played = 0;
    double fraction = 0;
    int16_t history[kMaxChannels][kHistory] = {};
    struct { uint16_t header; int16_t yn0, yn1; } adpcm{};
};

struct I3dl2Params {
    float room_hf_gain = 0, reference_hf = 5000, decay_time = 1.0f, hf_decay_ratio = 0.5f, room_gain = -1000,
          reflection_gain = -10000, reverb_gain = 0, diffusion = 100, reflection_delay = 0.02f,
          late_delay = 0.04f, density = 100, dry_gain = 1.0f;
};

struct DelayLine {  // Eden's I3dl2DelayLine
    std::vector<float> buffer;
    int max_delay = 0, delay = 0, input = 0, output = 0;
    float wet_gain = 0;
    void init(int t) {
        max_delay = t;
        buffer.assign(size_t(t) + 1, 0.0f);
        output = 0;
        set_delay(t);
        wet_gain = 0;
    }
    void set_delay(int t) {
        if (max_delay < t) return;
        delay = t;
        input = (output + delay) % (max_delay + 1);
    }
    float tick(float s) {
        write(s);
        float out = buffer[output];
        if (++output >= max_delay) output = 0;  // buffer_end is &buffer[max_delay]
        return out;
    }
    float read() const { return buffer[output]; }
    void write(float s) {
        buffer[input] = s;
        if (++input >= max_delay) input = 0;
    }
    float tap(int index) const {
        int o = input - (index + 1);
        if (o < 0) o += max_delay + 1;
        return buffer[o];
    }
};

struct I3dl2State {
    static constexpr int kLines = 4, kTaps = 20;
    float lowpass_0 = 0, lowpass_1 = 0, lowpass_2 = 0;
    DelayLine early;
    int early_tap_steps[kTaps] = {};
    float early_gain = 0, late_gain = 0;
    int early_to_late_taps = 0;
    DelayLine fdn[kLines], decay0[kLines], decay1[kLines];
    float last_reverb_echo = 0;
    DelayLine center;
    float lowpass_coeff[kLines][3] = {};
    float shelf[kLines] = {};
    float dry_gain = 0;
};

enum class EffectKind { Aux, I3dl2Reverb, BufferMixer };

struct Effect {
    EffectKind kind;
    Mix* mix = nullptr;
    bool enabled = false;
    int count = 0;
    int8_t input[kMaxChannels] = {}, output[kMaxChannels] = {};
    // Aux: rings of int32 samples, a frame being one block of sample_count samples per channel.
    int aux_capacity = 0;                // samples (GetAuxSampleCount)
    std::deque<int32_t> send, ret;
    bool ret_primed = false;
    // I3DL2
    int channels_max = 0;
    I3dl2Params params;
    bool params_dirty = true, initialized = false;
    std::unique_ptr<I3dl2State> state;
    // Buffer mixer
    float volume[kMaxMixBuffers] = {};
};

struct MemoryPool {
    int state = 3;  // public MemoryPoolType::State: 0 RequestAttach, 1 Attached, 2 RequestDetach, 3 Detached
};

struct Sink {
    Mix* mix = nullptr;
    int count = 0;
    int8_t input[kMaxChannels] = {};
    float downmix[4] = {1.0f, 0.707f, 0.0f, 0.707f};
    bool downmix_enabled = false;
};

struct Renderer {
    AudioRendererParameter param{};
    nn::os::SystemEventType* event = nullptr;
    bool started = false;
    std::vector<std::unique_ptr<Voice>> voices;
    std::vector<std::unique_ptr<Mix>> mixes;
    std::vector<std::unique_ptr<Splitter>> splitters;
    std::vector<std::unique_ptr<Effect>> effects;
    std::vector<std::unique_ptr<MemoryPool>> pools;
    std::vector<std::unique_ptr<Sink>> sinks;
    int live_voices = 0;
    // Output thread
    std::thread thread;
    std::atomic<bool> stop{false};
    // DEBUG: counters for the log
    uint64_t frames = 0, aux_underruns = 0, starved = 0;
    int64_t render_ns = 0, next_report = 0;
};

std::mutex g_mutex;            // the whole renderer state (API calls and the mixing thread)
Renderer* g_renderer = nullptr;  // only one: RE6 opens one

template <class T>
T* impl(const void* object) {
    return object ? static_cast<T*>(*static_cast<void* const*>(object)) : nullptr;
}
void set_impl(void* object, void* p) { *static_cast<void**>(object) = p; }

Renderer* renderer_of(const AudioRendererConfig* config) { return impl<Renderer>(config); }

template <class T>
void erase_owned(std::vector<std::unique_ptr<T>>& v, T* p) {
    v.erase(std::remove_if(v.begin(), v.end(), [p](const std::unique_ptr<T>& q) { return q.get() == p; }), v.end());
}

void log_call(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void log_call(const char* fmt, ...) {
    static std::atomic<int> n{0};
    if (n.fetch_add(1) >= 400 && !verbose()) return;
    va_list ap;
    va_start(ap, fmt);
    printf("[audren] ");
    vprintf(fmt, ap);
    va_end(ap);
}

// --- Decoding (Eden: DecodePcm, DecodeAdpcm, DecodeFromWaveBuffers) ---

inline int16_t clamp16(int32_t v) { return int16_t(std::clamp(v, -32768, 32767)); }

// `count` samples of `wb` from sample `pos` (relative to the buffer) into out[c][...] for every channel.
void decode_pcm(Voice& v, const WaveBuf& wb, int32_t pos, int count, float* const* out) {
    const int ch = v.channels;
    switch (v.format) {
    case SampleFormat_PcmInt16: {
        const auto* s = reinterpret_cast<const int16_t*>(wb.buffer) + size_t(pos) * ch;
        for (int i = 0; i < count; i++)
            for (int c = 0; c < ch; c++) out[c][i] = s[i * ch + c];
        break;
    }
    case SampleFormat_PcmInt8: {
        const auto* s = reinterpret_cast<const int8_t*>(wb.buffer) + size_t(pos) * ch;
        for (int i = 0; i < count; i++)
            for (int c = 0; c < ch; c++) out[c][i] = float(s[i * ch + c] * 256);
        break;
    }
    case SampleFormat_PcmInt32: {
        const auto* s = reinterpret_cast<const int32_t*>(wb.buffer) + size_t(pos) * ch;
        for (int i = 0; i < count; i++)
            for (int c = 0; c < ch; c++) out[c][i] = float(s[i * ch + c] >> 16);
        break;
    }
    case SampleFormat_PcmFloat: {
        const auto* s = reinterpret_cast<const float*>(wb.buffer) + size_t(pos) * ch;
        for (int i = 0; i < count; i++)
            for (int c = 0; c < ch; c++) out[c][i] = float(clamp16(int32_t(s[i * ch + c] * 32767.0f)));
        break;
    }
    default:
        for (int c = 0; c < ch; c++) memset(out[c], 0, size_t(count) * sizeof(float));
        break;
    }
}

// DSP-ADPCM (mono): frames of 8 bytes, a header byte (scale, coefficient pair) and 14 nibbles.
void decode_adpcm(Voice& v, const WaveBuf& wb, int32_t pos, int count, float* out) {
    constexpr int kSamplesPerFrame = 14;
    int32_t yn0 = v.adpcm.yn0, yn1 = v.adpcm.yn1;
    for (int i = 0; i < count; i++, pos++) {
        const int frame = pos / kSamplesPerFrame, in_frame = pos % kSamplesPerFrame;
        const size_t base = size_t(frame) * 8;
        if (base + 1 + in_frame / 2 >= wb.size) {  // past the data: silence
            out[i] = 0;
            continue;
        }
        const uint8_t header = wb.buffer[base];
        const int scale = header & 0xf, index = (header >> 4) & 7;
        const int32_t coeff0 = v.coefficients[index * 2], coeff1 = v.coefficients[index * 2 + 1];
        const uint8_t byte = wb.buffer[base + 1 + in_frame / 2];
        int code = (in_frame & 1) ? (byte & 0xf) : (byte >> 4);
        if (code >= 8) code -= 16;
        const int32_t xn = code * (1 << scale);
        const int32_t sample = ((xn << 11) + 0x400 + coeff0 * yn0 + coeff1 * yn1) >> 11;
        yn1 = yn0;
        yn0 = clamp16(sample);
        out[i] = float(yn0);
        v.adpcm.header = header;
    }
    v.adpcm.yn0 = int16_t(yn0);
    v.adpcm.yn1 = int16_t(yn1);
}

void release_front(Voice& v) {
    const WaveBuf& wb = v.queue.front();
    if (wb.eos) v.played = 0;
    v.released.push_back(wb.user);
    v.queue.pop_front();
    v.offset = 0;
}

// Fill x[c][0..need) from the wave buffers; returns how many came from them (the rest is silence: starved).
int read_samples(Voice& v, int need, std::vector<float>* x) {
    int got = 0;
    int guard = 0;
    while (got < need && !v.queue.empty() && guard++ < 64) {
        WaveBuf& wb = v.queue.front();
        const int32_t length = wb.end - wb.start;
        if (length <= 0) {  // an empty buffer is finished at once (looping or not)
            release_front(v);
            continue;
        }
        if (v.offset == 0 && v.format == SampleFormat_Adpcm && wb.context && wb.context_size >= 6)
            memcpy(&v.adpcm, wb.context, 6);
        const int n = std::min(need - got, length - v.offset);
        float* out[kMaxChannels];
        for (int c = 0; c < v.channels; c++) out[c] = x[c].data() + kHistory + got;
        if (v.format == SampleFormat_Adpcm)
            decode_adpcm(v, wb, wb.start + v.offset, n, out[0]);
        else
            decode_pcm(v, wb, wb.start + v.offset, n, out);
        got += n;
        v.offset += n;
        v.played += n;
        if (v.offset >= length) {
            if (wb.loop) {
                v.offset = 0;  // loops until the voice stops (this SDK has no loop count)
            } else {
                release_front(v);
            }
        }
    }
    for (int c = 0; c < v.channels; c++)
        std::fill(x[c].begin() + kHistory + got, x[c].begin() + kHistory + need, 0.0f);
    return got;
}

// Catmull-Rom between b and c.
inline float cubic(float a, float b, float c, float d, float t) {
    return b + 0.5f * t * (c - a + t * (2.0f * a - 5.0f * b + 4.0f * c - d + t * (3.0f * (b - c) + d - a)));
}

// One voice: decode, resample to the output rate, filter; out[c][0..n).
bool render_voice(Renderer& r, Voice& v, int n, float (*out)[512]) {
    const double ratio = double(v.sample_rate) / r.param.sample_rate * v.pitch;
    if (!(ratio > 0) || ratio > 16) return false;
    const double end = v.fraction + n * ratio;
    const int need = int(end);
    static thread_local std::vector<float> x[kMaxChannels];
    for (int c = 0; c < v.channels; c++) {
        x[c].resize(size_t(kHistory) + need + 4);
        for (int h = 0; h < kHistory; h++) x[c][h] = v.history[c][h];
    }
    const int got = read_samples(v, need, x);
    if (got < need) r.starved++;
    for (int c = 0; c < v.channels; c++) {
        const float* s = x[c].data();
        for (int i = 0; i < n; i++) {
            const double p = v.fraction + i * ratio;
            const int m = int(p);
            out[c][i] = cubic(s[m], s[m + 1], s[m + 2], s[m + 3], float(p - m));
        }
        // the last kHistory input samples, for the next frame
        for (int h = 0; h < kHistory; h++) v.history[c][h] = int16_t(std::clamp(s[need + h], -32768.0f, 32767.0f));
    }
    v.fraction = end - need;
    for (auto& bq : v.biquad) {
        if (!bq.enable) continue;
        for (int c = 0; c < v.channels; c++) {
            float* st = bq.s[c];
            for (int i = 0; i < n; i++) {
                const float in = out[c][i];
                const float y = in * bq.b[0] + st[0] * bq.b[1] + st[1] * bq.b[2] + st[2] * bq.a[0] + st[3] * bq.a[1];
                st[1] = st[0];
                st[0] = in;
                st[3] = st[2];
                st[2] = y;
                out[c][i] = y;
            }
        }
    }
    return got > 0;
}

// dst += src * volume, ramping from `prev` to `cur` over the frame.
inline void mix_ramp(float* dst, const float* src, float prev, float cur, int n) {
    if (prev == 0 && cur == 0) return;
    if (prev == cur) {
        for (int i = 0; i < n; i++) dst[i] += src[i] * cur;
        return;
    }
    const float step = (cur - prev) / n;
    float g = prev;
    for (int i = 0; i < n; i++, g += step) dst[i] += src[i] * g;
}

// Channels src[0..count) to a destination; `vol`/`prev` for a direct mix (ignored for a splitter, which has its own).
void send(const Destination& d, const float* const* src, int count, float (*vol)[kMaxMixBuffers],
          float (*prev)[kMaxMixBuffers], int n) {
    if (d.mix) {
        Mix& m = *d.mix;
        for (int c = 0; c < count; c++)
            for (int b = 0; b < m.buffers; b++) mix_ramp(m.buf(b, n), src[c], prev[c][b], vol[c][b], n);
        for (int c = 0; c < count; c++) memcpy(prev[c], vol[c], sizeof vol[c]);
    } else if (d.splitter) {
        for (auto& sd : d.splitter->dests) {
            if (!sd.mix) continue;
            for (int c = 0; c < count && c < kMaxChannels; c++)
                for (int b = 0; b < sd.mix->buffers; b++)
                    mix_ramp(sd.mix->buf(b, n), src[c], sd.prev[c][b], sd.vol[c][b], n);
            for (int c = 0; c < kMaxChannels; c++) memcpy(sd.prev[c], sd.vol[c], sizeof sd.vol[c]);
        }
    }
}

// --- Effects ---

void i3dl2_update(I3dl2State& st, const I3dl2Params& p, int sample_rate, bool reset) {  // Eden: UpdateI3dl2ReverbEffectParameter
    static constexpr float kMin[4] = {5.0f, 6.0f, 13.0f, 14.0f};
    static constexpr float kMax[4] = {45.7042007446f, 82.7817001343f, 149.938293457f, 271.575805664f};
    static constexpr float kTapTimes[20] = {0.0171360000968f, 0.0591540001333f, 0.161733001471f, 0.390186011791f,
                                            0.425262004137f, 0.455410987139f, 0.689737021923f, 0.74590998888f,
                                            0.833844006062f, 0.859502017498f, 0.0f, 0.0750240013003f,
                                            0.168788000941f, 0.299901008606f, 0.337442994118f, 0.371903002262f,
                                            0.599011003971f, 0.716741025448f, 0.817858994007f, 0.85166400671f};
    auto pow10 = [](float v) { return v >= 0.0f ? 1.0f : v <= -5.3f ? 0.0f : std::pow(10.0f, v); };
    auto sind = [](float d) { return std::sin(d * std::numbers::pi_v<float> / 180.0f); };
    auto cosd = [](float d) { return std::cos(d * std::numbers::pi_v<float> / 180.0f); };
    const float delay = sample_rate / 1000.0f;
    st.dry_gain = p.dry_gain;
    st.early_gain = pow10(std::min(p.room_gain + p.reflection_gain, 5000.0f) / 2000.0f);
    st.late_gain = pow10(std::min(p.room_gain + p.reverb_gain, 5000.0f) / 2000.0f);
    const float hf_gain = pow10(p.room_hf_gain / 2000.0f);
    if (hf_gain >= 1.0f) {
        st.lowpass_1 = 0.0f;
        st.lowpass_2 = 1.0f;
    } else {
        const float reference_hf = (p.reference_hf * 256.0f) / sample_rate;
        const float a = 1.0f - hf_gain;
        const float b = 2.0f + (-cosd(reference_hf) * (hf_gain * 2.0f));
        const float c = std::sqrt(b * b + a * a * -4.0f);
        st.lowpass_1 = std::min((b - c) / (a * 2.0f), 0.99723f);
        st.lowpass_2 = 1.0f - st.lowpass_1;
    }
    st.early_to_late_taps = int((p.reflection_delay + p.late_delay) * 1000.0f * delay);
    st.last_reverb_echo = p.diffusion * 0.6f * 0.01f;
    for (int i = 0; i < 4; i++) {
        st.fdn[i].set_delay(int((kMin[i] + (p.density / 100.0f) * (kMax[i] - kMin[i])) * delay));
        const float a = float(st.fdn[i].delay + st.decay0[i].delay + st.decay1[i].delay) * -60.0f /
                        (p.decay_time * sample_rate);
        const float b = a / p.hf_decay_ratio;
        const float arg = ((p.reference_hf * 0.5f) * 128.0f) / sample_rate;
        const float c = cosd(arg) / sind(arg);
        const float d = pow10((b - a) / 40.0f);
        const float e = pow10((b + a) / 40.0f) * 0.7071f;
        st.lowpass_coeff[i][0] = ((c * d + 1.0f) * e) / (c + d);
        st.lowpass_coeff[i][1] = ((1.0f - (c * d)) * e) / (c + d);
        st.lowpass_coeff[i][2] = (c - d) / (c + d);
        st.decay0[i].wet_gain = st.last_reverb_echo;
        st.decay1[i].wet_gain = st.last_reverb_echo * -0.9f;
    }
    if (reset) {
        std::fill(std::begin(st.shelf), std::end(st.shelf), 0.0f);
        st.lowpass_0 = 0;
        for (int i = 0; i < 4; i++) {
            std::fill(st.fdn[i].buffer.begin(), st.fdn[i].buffer.end(), 0.0f);
            std::fill(st.decay0[i].buffer.begin(), st.decay0[i].buffer.end(), 0.0f);
            std::fill(st.decay1[i].buffer.begin(), st.decay1[i].buffer.end(), 0.0f);
        }
        std::fill(st.center.buffer.begin(), st.center.buffer.end(), 0.0f);
        std::fill(st.early.buffer.begin(), st.early.buffer.end(), 0.0f);
    }
    const float reflection_time = (p.late_delay * 0.9998f + 0.02f) * 1000.0f;
    const float reflection_delay = p.reflection_delay * 1000.0f;
    for (int i = 0; i < 20; i++) {
        int length = int((reflection_delay + reflection_time * kTapTimes[i]) * delay);
        st.early_tap_steps[i] = std::min(length, st.early.max_delay);
    }
}

void i3dl2_init(I3dl2State& st, const I3dl2Params& p, int sample_rate) {  // Eden: InitializeI3dl2ReverbEffect
    static constexpr float kMax[4] = {45.7042007446f, 82.7817001343f, 149.938293457f, 271.575805664f};
    static constexpr float kDecay0[4] = {17.0f, 13.0f, 9.0f, 7.0f};
    static constexpr float kDecay1[4] = {19.0f, 11.0f, 10.0f, 6.0f};
    st = I3dl2State{};
    const float delay = sample_rate / 1000.0f;
    for (int i = 0; i < 4; i++) {
        st.fdn[i].init(int(kMax[i] * delay));
        st.decay0[i].init(int(kDecay0[i] * delay));
        st.decay1[i].init(int(kDecay1[i] * delay));
    }
    st.center.init(int(5 * delay));
    st.early.init(int(400 * delay));
    i3dl2_update(st, p, sample_rate, true);
}

float allpass_tick(DelayLine& d0, DelayLine& d1, DelayLine& fdn, float mix) {  // Eden: Axfx2AllPassTick
    float val = d0.read();
    float mixed = mix - val * d0.wet_gain;
    float out = d0.tick(mixed) + mixed * d0.wet_gain;
    val = d1.read();
    mixed = out - val * d1.wet_gain;
    out = d1.tick(mixed) + mixed * d1.wet_gain;
    fdn.tick(out);
    return out;
}

void i3dl2_apply(I3dl2State& st, int channels, float* const* in, float* const* out, int n) {  // Eden: ApplyI3dl2ReverbEffect
    static constexpr float kEarlyGains[20] = {0.67096f, 0.61027f, 1.0f, 0.3568f, 0.68361f, 0.65978f, 0.51939f,
                                              0.24712f, 0.45945f, 0.45021f, 0.64196f, 0.54879f, 0.92925f, 0.3827f,
                                              0.72867f, 0.69794f, 0.5464f, 0.24563f, 0.45214f, 0.44042f};
    static constexpr uint8_t kTaps1[20] = {};
    static constexpr uint8_t kTaps2[20] = {0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1};
    static constexpr uint8_t kTaps4[20] = {0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 1, 1, 1, 0, 0, 0, 0, 3, 3, 3};
    static constexpr uint8_t kTaps6[20] = {2, 0, 0, 1, 1, 1, 1, 4, 4, 4, 1, 1, 1, 0, 0, 0, 0, 5, 5, 5};
    const uint8_t* taps = channels == 1 ? kTaps1 : channels == 2 ? kTaps2 : channels == 4 ? kTaps4 : kTaps6;
    for (int i = 0; i < n; i++) {
        const float early_to_late = st.early.tap(st.early_to_late_taps);
        float o[kMaxChannels] = {};
        for (int t = 0; t < 20; t++) {
            const float e = st.early.tap(st.early_tap_steps[t]) * kEarlyGains[t];
            o[taps[t]] += e;
            if (channels == 6) o[3] += e;  // LFE
        }
        float current = 0;
        for (int c = 0; c < channels; c++) current += in[c][i];
        st.lowpass_0 = current * st.lowpass_2 + st.lowpass_0 * st.lowpass_1;
        st.early.tick(st.lowpass_0);
        for (int c = 0; c < channels; c++) o[c] *= st.early_gain;
        float filtered[4];
        for (int l = 0; l < 4; l++) {
            filtered[l] = st.fdn[l].read() * st.lowpass_coeff[l][0] + st.shelf[l];
            st.shelf[l] = filtered[l] * st.lowpass_coeff[l][2] + st.fdn[l].read() * st.lowpass_coeff[l][1];
        }
        const float late = early_to_late * st.late_gain;
        const float mixm[4] = {filtered[1] + filtered[2] + late, -filtered[0] - filtered[3] + late,
                               filtered[0] - filtered[3] + late, filtered[1] - filtered[2] + late};
        float ap[4];
        for (int l = 0; l < 4; l++) ap[l] = allpass_tick(st.decay0[l], st.decay1[l], st.fdn[l], mixm[l]);
        if (channels == 6) {
            const float apo[6] = {ap[0], ap[1], ap[2] - ap[3], ap[3], ap[2], ap[3]};
            for (int c = 0; c < 6; c++) {
                const float a = c == 2 ? st.center.tick(apo[c] * 0.5f) : apo[c];
                out[c][i] = std::clamp(o[c] + a + st.dry_gain * in[c][i], -8388600.0f, 8388600.0f);
            }
        } else {
            for (int c = 0; c < channels; c++)
                out[c][i] = std::clamp(o[c] + ap[c] + st.dry_gain * in[c][i], -8388600.0f, 8388600.0f);
        }
    }
}

void apply_effect(Renderer& r, Effect& e, int n) {
    Mix& m = *e.mix;
    const int count = std::min(e.count, kMaxChannels);
    float* in[kMaxChannels];
    float* out[kMaxChannels];
    for (int c = 0; c < count; c++) {
        if (e.input[c] < 0 || e.input[c] >= m.buffers || e.output[c] < 0 || e.output[c] >= m.buffers) return;
        in[c] = m.buf(e.input[c], n);
        out[c] = m.buf(e.output[c], n);
    }
    auto bypass = [&] {
        for (int c = 0; c < count; c++)
            if (in[c] != out[c]) memcpy(out[c], in[c], size_t(n) * sizeof(float));
    };
    switch (e.kind) {
    case EffectKind::Aux: {
        if (!e.enabled || !count) {
            e.send.clear();
            e.ret.clear();
            e.ret_primed = false;
            bypass();
            return;
        }
        const size_t frame = size_t(count) * n;
        for (int c = 0; c < count; c++)
            for (int i = 0; i < n; i++)
                e.send.push_back(int32_t(std::lrint(std::clamp(in[c][i], -2147483520.0f, 2147483520.0f))));
        const size_t cap = std::max<size_t>(frame, size_t(e.aux_capacity) / frame * frame);
        while (e.send.size() > cap) e.send.erase(e.send.begin(), e.send.begin() + frame);  // the game isn't reading
        // The return: once two frames are waiting (the game processes after each frame), one per frame.
        if (!e.ret_primed && e.ret.size() >= 2 * frame) e.ret_primed = true;
        if (e.ret_primed && e.ret.size() >= frame) {
            for (int c = 0; c < count; c++)
                for (int i = 0; i < n; i++) {
                    out[c][i] = float(e.ret.front());
                    e.ret.pop_front();
                }
        } else {
            if (e.ret_primed) r.aux_underruns++;
            e.ret_primed = false;
            for (int c = 0; c < count; c++) memset(out[c], 0, size_t(n) * sizeof(float));
        }
        return;
    }
    case EffectKind::I3dl2Reverb: {
        if (!e.enabled || !(count == 1 || count == 2 || count == 4 || count == 6)) {
            bypass();
            return;
        }
        if (!e.state) e.state = std::make_unique<I3dl2State>();
        if (!e.initialized) {
            i3dl2_init(*e.state, e.params, r.param.sample_rate);
            e.initialized = true;
            e.params_dirty = false;
        } else if (e.params_dirty) {
            i3dl2_update(*e.state, e.params, r.param.sample_rate, false);
            e.params_dirty = false;
        }
        i3dl2_apply(*e.state, count, in, out, n);
        return;
    }
    case EffectKind::BufferMixer:
        if (!e.enabled) return;
        for (int c = 0; c < count; c++)
            for (int i = 0; i < n; i++) out[c][i] += in[c][i] * e.volume[c];
        return;
    }
}

// --- One frame ---

void render_frame(Renderer& r, int16_t* pcm) {
    const int n = r.param.sample_count;
    for (auto& m : r.mixes) std::fill(m->data.begin(), m->data.end(), 0.0f);
    static thread_local float tmp[kMaxChannels][512];
    for (auto& vp : r.voices) {
        Voice& v = *vp;
        if (v.play_state != VoiceType::PlayState_Started || (!v.dest.mix && !v.dest.splitter)) continue;
        if (!render_voice(r, v, n, tmp)) {
            // nothing queued: keep the volumes where they are (no ramp from silence on the next buffer)
            if (v.queue.empty()) continue;
        }
        const float* src[kMaxChannels];
        for (int c = 0; c < v.channels; c++) src[c] = tmp[c];
        send(v.dest, src, v.channels, v.vol, v.prev, n);
    }
    // Sub mixes before the mixes they feed (a few: ordering by a fixed-point pass is enough).
    std::vector<Mix*> order;
    for (auto& m : r.mixes)
        if (!m->final) order.push_back(m.get());
    auto feeds = [](const Mix* a, const Mix* b) {  // does a send to b
        if (a->dest.mix == b) return true;
        if (a->dest.splitter)
            for (auto& d : a->dest.splitter->dests)
                if (d.mix == b) return true;
        return false;
    };
    for (size_t pass = 0; pass < order.size(); pass++) {
        bool swapped = false;
        for (size_t i = 0; i + 1 < order.size(); i++)
            if (feeds(order[i + 1], order[i])) std::swap(order[i], order[i + 1]), swapped = true;
        if (!swapped) break;
    }
    for (Mix* m : order) {
        for (Effect* e : m->effects) apply_effect(r, *e, n);
        const float* src[kMaxMixBuffers];
        for (int b = 0; b < m->buffers; b++) src[b] = m->buf(b, n);
        send(m->dest, src, std::min(m->buffers, m->dest.splitter ? kMaxChannels : kMaxMixBuffers), m->vol, m->prev, n);
    }
    for (auto& m : r.mixes)
        if (m->final)
            for (Effect* e : m->effects) apply_effect(r, *e, n);
    // Device sink: stereo out (6 channels down to 2 when the game enables its downmix).
    memset(pcm, 0, size_t(n) * 2 * sizeof(int16_t));
    for (auto& sp : r.sinks) {
        Sink& s = *sp;
        if (!s.mix) continue;
        auto ch = [&](int i) -> const float* {
            return i < s.count && s.input[i] >= 0 && s.input[i] < s.mix->buffers ? s.mix->buf(s.input[i], n) : nullptr;
        };
        const float *l = ch(0), *rr = ch(1), *c = ch(2), *lfe = ch(3), *bl = ch(4), *br = ch(5);
        const bool down = s.count >= 6 && s.downmix_enabled && l && rr && c && lfe && bl && br;
        for (int i = 0; i < n; i++) {
            float L = l ? l[i] : 0, R = rr ? rr[i] : (l ? l[i] : 0);
            if (down) {
                const float* k = s.downmix;
                L = L * k[0] + c[i] * k[1] + lfe[i] * k[2] + bl[i] * k[3];
                R = R * k[0] + c[i] * k[1] + lfe[i] * k[2] + br[i] * k[3];
            }
            pcm[i * 2] = clamp16(int32_t(std::lrint(L)) + pcm[i * 2]);
            pcm[i * 2 + 1] = clamp16(int32_t(std::lrint(R)) + pcm[i * 2 + 1]);
        }
    }
}

// --- The output thread: a frame per released AudioOut buffer, the event after each ---

void output_loop(Renderer* r) {
    pthread_setname_np(pthread_self(), "audren");
    setpriority(PRIO_PROCESS, 0, -16);  // as Android's audio threads (THREAD_PRIORITY_URGENT_AUDIO); may be refused
    const int n = r->param.sample_count;
    constexpr int kBuffers = 4;
    AudioOut out{};
    AudioOutParameter op{};
    InitializeAudioOutParameter(&op);
    OpenDefaultAudioOut(&out, op);
    std::vector<int16_t> pcm(size_t(kBuffers) * n * 2, 0);
    AudioOutBuffer bufs[kBuffers];
    for (int i = 0; i < kBuffers; i++) {
        SetAudioOutBufferInfo(&bufs[i], pcm.data() + size_t(i) * n * 2, size_t(n) * 4, size_t(n) * 4);
        AppendAudioOutBuffer(&out, &bufs[i]);
    }
    StartAudioOut(&out);
    printf("[audren] mixing: %d Hz, %d samples a frame, %d buffers ahead\n", r->param.sample_rate, n, kBuffers);
    while (!r->stop.load()) {
        AudioOutBuffer* b = GetReleasedAudioOutBuffer(&out);
        if (!b) {
            usleep(1000);
            continue;
        }
        nn::os::SystemEventType* event;
        {
            std::lock_guard lock(g_mutex);
            const int64_t t0 = now_ns();
            render_frame(*r, static_cast<int16_t*>(b->buffer));
            const int64_t t1 = now_ns();
            r->render_ns += t1 - t0;
            r->frames++;
            if (!r->next_report) r->next_report = t1 + 5'000'000'000;
            if (t1 >= r->next_report && verbose()) {
                int playing = 0;
                for (auto& v : r->voices) playing += v->play_state == VoiceType::PlayState_Started;
                printf("[audren] 5 s: %llu frames, %.1f us a frame, %d voices (%d playing), %llu starved, %llu aux "
                       "underruns\n",
                       (unsigned long long)r->frames, r->render_ns / 1000.0 / std::max<uint64_t>(r->frames, 1),
                       int(r->voices.size()), playing, (unsigned long long)r->starved,
                       (unsigned long long)r->aux_underruns);
                r->frames = r->starved = r->aux_underruns = 0;
                r->render_ns = 0;
                r->next_report = t1 + 5'000'000'000;
            }
            event = r->event;
        }
        AppendAudioOutBuffer(&out, b);
        if (event) nnsdk::signal_system_event(event);
    }
    StopAudioOut(&out);
    CloseAudioOut(&out);
}

Mix* mix_of(const void* object) { return impl<Mix>(object); }

void set_mix_volume(float (*vol)[kMaxMixBuffers], int rows, const Mix* dest, float volume, int src, int dst) {
    if (!dest || src < 0 || src >= rows || dst < 0 || dst >= dest->buffers || dst >= kMaxMixBuffers) return;
    vol[src][dst] = volume;
}

// A mix going away: nothing may point to it any more (its effects stay, detached, until the game removes them).
void detach_mix(Renderer& r, Mix* m) {
    if (!m) return;
    for (auto& o : r.mixes)
        if (o->dest.mix == m) o->dest.mix = nullptr;
    for (auto& v : r.voices)
        if (v->dest.mix == m) v->dest.mix = nullptr;
    for (auto& s : r.splitters)
        for (auto& d : s->dests)
            if (d.mix == m) d.mix = nullptr;
    for (auto& s : r.sinks)
        if (s->mix == m) s->mix = nullptr;
    for (Effect* e : m->effects) e->mix = nullptr;
}

}  // namespace

// --- Renderer ---

void InitializeAudioRendererParameter(AudioRendererParameter* p) {
    memset(p, 0, sizeof *p);
    p->sample_rate = 48000;
    p->sample_count = 240;
    p->mix_buffer_count = 1;
    p->voice_count = 1;
    p->sink_count = 1;
    p->rendering_device = 0;
    p->execution_mode = 0;
    p->revision = 0x52455638;  // "REV8"
}

size_t GetAudioRendererWorkBufferSize(const AudioRendererParameter&) { return 0x4000; }
size_t GetAudioRendererConfigWorkBufferSize(const AudioRendererParameter&) { return 0x4000; }

Result OpenAudioRenderer(AudioRendererHandle* handle, nn::os::SystemEvent* event, const AudioRendererParameter& p,
                         void*, size_t) {
    std::lock_guard lock(g_mutex);
    log_call("OpenAudioRenderer: %d Hz, %d samples, %d mix buffers, %d sub mixes, %d voices, %d sinks, %d effects, "
             "%d splitters (%d send channels), device %d, mode %d\n",
             p.sample_rate, p.sample_count, p.mix_buffer_count, p.sub_mix_count, p.voice_count, p.sink_count,
             p.effect_count, p.splitter_count, p.splitter_send_channel_count, p.rendering_device, p.execution_mode);
    if (g_renderer) {
        log_call("OpenAudioRenderer: one is already open\n");
        return Result{0x2e399};  // ResultOutOfResource-like: RE6 opens one
    }
    auto* r = new Renderer;
    r->param = p;
    if (r->param.sample_count <= 0 || r->param.sample_count > 512) r->param.sample_count = 240;
    if (r->param.sample_rate <= 0) r->param.sample_rate = 48000;
    r->event = reinterpret_cast<nn::os::SystemEventType*>(event);
    nnsdk::create_system_event(r->event, /*auto_clear=*/true, /*signaled=*/false);
    g_renderer = r;
    handle->handle = r;
    handle->context = event;
    return ResultSuccess;
}

Result StartAudioRenderer(AudioRendererHandle h) {
    Renderer* r = static_cast<Renderer*>(h.handle);
    if (!r) return Result{1};
    std::lock_guard lock(g_mutex);
    log_call("StartAudioRenderer\n");
    if (!r->started) {
        r->started = true;
        r->stop = false;
        r->thread = std::thread(output_loop, r);
    }
    return ResultSuccess;
}

void StopAudioRenderer(AudioRendererHandle h) {
    Renderer* r = static_cast<Renderer*>(h.handle);
    if (!r) return;
    std::thread t;
    {
        std::lock_guard lock(g_mutex);
        log_call("StopAudioRenderer\n");
        if (!r->started) return;
        r->started = false;
        r->stop = true;
        t = std::move(r->thread);
    }
    if (t.joinable()) t.join();
}

void CloseAudioRenderer(AudioRendererHandle h) {
    StopAudioRenderer(h);
    std::lock_guard lock(g_mutex);
    log_call("CloseAudioRenderer\n");
    Renderer* r = static_cast<Renderer*>(h.handle);
    if (r == g_renderer) g_renderer = nullptr;
    delete r;
}

Result RequestUpdateAudioRenderer(AudioRendererHandle, const AudioRendererConfig* config) {
    std::lock_guard lock(g_mutex);
    if (Renderer* r = renderer_of(config)) {
        for (auto& pool : r->pools) {  // the server's answer to the requests since the last update
            if (pool->state == 0) pool->state = 1;
            if (pool->state == 2) pool->state = 3;
        }
    }
    return ResultSuccess;
}

void InitializeAudioRendererConfig(AudioRendererConfig* config, const AudioRendererParameter& p, void*, size_t) {
    std::lock_guard lock(g_mutex);
    // The config and the renderer are one object here (RE6 has one of each).
    Renderer* r = g_renderer;
    if (!r) {
        log_call("InitializeAudioRendererConfig before OpenAudioRenderer\n");
        r = new Renderer;
        r->param = p;
        g_renderer = r;
    }
    set_impl(config, r);
}

// --- Memory pools (the game's memory is ours: only their states) ---

bool AcquireMemoryPool(AudioRendererConfig* config, MemoryPoolType* pool, void* address, size_t size) {
    std::lock_guard lock(g_mutex);
    Renderer* r = renderer_of(config);
    if (!r) return false;
    r->pools.push_back(std::make_unique<MemoryPool>());
    set_impl(pool, r->pools.back().get());
    log_call("AcquireMemoryPool %p (%zu bytes)\n", address, size);
    return true;
}
void ReleaseMemoryPool(AudioRendererConfig* config, MemoryPoolType* pool) {
    std::lock_guard lock(g_mutex);
    if (Renderer* r = renderer_of(config)) erase_owned(r->pools, impl<MemoryPool>(pool));
    set_impl(pool, nullptr);
}
bool RequestAttachMemoryPool(MemoryPoolType* pool) {
    std::lock_guard lock(g_mutex);
    MemoryPool* p = impl<MemoryPool>(pool);
    if (!p) return false;
    if (p->state != 1) p->state = 0;
    return true;
}
bool RequestDetachMemoryPool(MemoryPoolType* pool) {
    std::lock_guard lock(g_mutex);
    MemoryPool* p = impl<MemoryPool>(pool);
    if (!p) return false;
    if (p->state != 3) p->state = 2;
    return true;
}
int GetMemoryPoolState(const MemoryPoolType* pool) {
    std::lock_guard lock(g_mutex);
    MemoryPool* p = impl<MemoryPool>(pool);
    return p ? p->state : 3;
}
bool IsMemoryPoolAttached(const MemoryPoolType* pool) {
    std::lock_guard lock(g_mutex);
    MemoryPool* p = impl<MemoryPool>(pool);
    return p && (p->state == 1 || p->state == 2);
}
size_t CopyMemoryPoolData(const MemoryPoolType*, void* dst, const void* src, size_t size) {
    memcpy(dst, src, size);
    return size;
}

// --- Mixes ---

bool AcquireFinalMix(AudioRendererConfig* config, FinalMixType* mix, int buffers) {
    std::lock_guard lock(g_mutex);
    Renderer* r = renderer_of(config);
    if (!r || buffers <= 0 || buffers > kMaxMixBuffers) return false;
    auto m = std::make_unique<Mix>();
    m->final = true;
    m->buffers = buffers;
    m->data.assign(size_t(buffers) * r->param.sample_count, 0.0f);
    set_impl(mix, m.get());
    r->mixes.push_back(std::move(m));
    log_call("AcquireFinalMix: %d buffers\n", buffers);
    return true;
}
void ReleaseFinalMix(AudioRendererConfig* config, FinalMixType* mix) {
    std::lock_guard lock(g_mutex);
    if (Renderer* r = renderer_of(config)) {
        detach_mix(*r, mix_of(mix));
        erase_owned(r->mixes, mix_of(mix));
    }
    set_impl(mix, nullptr);
}
bool AcquireSubMix(AudioRendererConfig* config, SubMixType* mix, int sample_rate, int buffers) {
    std::lock_guard lock(g_mutex);
    Renderer* r = renderer_of(config);
    if (!r || buffers <= 0 || buffers > kMaxMixBuffers) return false;
    auto m = std::make_unique<Mix>();
    m->sample_rate = sample_rate;
    m->buffers = buffers;
    m->data.assign(size_t(buffers) * r->param.sample_count, 0.0f);
    set_impl(mix, m.get());
    r->mixes.push_back(std::move(m));
    log_call("AcquireSubMix %p: %d Hz, %d buffers\n", static_cast<void*>(mix), sample_rate, buffers);
    return true;
}
void ReleaseSubMix(AudioRendererConfig* config, SubMixType* mix) {
    std::lock_guard lock(g_mutex);
    Mix* m = mix_of(mix);
    if (Renderer* r = renderer_of(config); r && m) {
        detach_mix(*r, m);
        erase_owned(r->mixes, m);
    }
    set_impl(mix, nullptr);
}
void SetSubMixDestination(AudioRendererConfig*, SubMixType* mix, FinalMixType* dest) {
    std::lock_guard lock(g_mutex);
    if (Mix* m = mix_of(mix)) m->dest = {mix_of(dest), nullptr};
}
void SetSubMixDestination(AudioRendererConfig*, SubMixType* mix, SubMixType* dest) {
    std::lock_guard lock(g_mutex);
    if (Mix* m = mix_of(mix)) m->dest = {mix_of(dest), nullptr};
}
void SetSubMixDestination(AudioRendererConfig*, SubMixType* mix, SplitterType* dest) {
    std::lock_guard lock(g_mutex);
    if (Mix* m = mix_of(mix)) m->dest = {nullptr, impl<Splitter>(dest)};
}
void SetSubMixMixVolume(SubMixType* mix, FinalMixType* dest, float volume, int src, int dst) {
    std::lock_guard lock(g_mutex);
    if (Mix* m = mix_of(mix)) set_mix_volume(m->vol, m->buffers, mix_of(dest), volume, src, dst);
}
void SetSubMixMixVolume(SubMixType* mix, SubMixType* dest, float volume, int src, int dst) {
    std::lock_guard lock(g_mutex);
    if (Mix* m = mix_of(mix)) set_mix_volume(m->vol, m->buffers, mix_of(dest), volume, src, dst);
}

// --- Splitters ---

bool AcquireSplitter(AudioRendererConfig* config, SplitterType* splitter, int sample_rate, int channels,
                     int destinations) {
    std::lock_guard lock(g_mutex);
    Renderer* r = renderer_of(config);
    if (!r || destinations <= 0 || destinations > 64) return false;
    auto s = std::make_unique<Splitter>();
    s->sample_rate = sample_rate;
    s->channels = channels;
    s->dests.resize(size_t(destinations));
    set_impl(splitter, s.get());
    r->splitters.push_back(std::move(s));
    log_call("AcquireSplitter %p: %d Hz, %d channels, %d destinations\n", static_cast<void*>(splitter), sample_rate,
             channels, destinations);
    return true;
}
void ReleaseSplitter(AudioRendererConfig* config, SplitterType* splitter) {
    std::lock_guard lock(g_mutex);
    Splitter* s = impl<Splitter>(splitter);
    if (Renderer* r = renderer_of(config); r && s) {
        for (auto& v : r->voices)
            if (v->dest.splitter == s) v->dest.splitter = nullptr;
        for (auto& m : r->mixes)
            if (m->dest.splitter == s) m->dest.splitter = nullptr;
        erase_owned(r->splitters, s);
    }
    set_impl(splitter, nullptr);
}
void SetSplitterDestination(AudioRendererConfig*, SplitterType* splitter, int index, SubMixType* mix) {
    std::lock_guard lock(g_mutex);
    Splitter* s = impl<Splitter>(splitter);
    if (s && index >= 0 && size_t(index) < s->dests.size()) s->dests[index].mix = mix_of(mix);
}
void SetSplitterDestination(AudioRendererConfig*, SplitterType* splitter, int index, FinalMixType* mix) {
    std::lock_guard lock(g_mutex);
    Splitter* s = impl<Splitter>(splitter);
    if (s && index >= 0 && size_t(index) < s->dests.size()) s->dests[index].mix = mix_of(mix);
}
void SetSplitterMixVolume(SplitterType* splitter, int index, SubMixType* mix, float volume, int src, int dst) {
    std::lock_guard lock(g_mutex);
    Splitter* s = impl<Splitter>(splitter);
    if (s && index >= 0 && size_t(index) < s->dests.size())
        set_mix_volume(s->dests[index].vol, kMaxChannels, mix_of(mix), volume, src, dst);
}
void SetSplitterMixVolume(SplitterType* splitter, int index, FinalMixType* mix, float volume, int src, int dst) {
    std::lock_guard lock(g_mutex);
    Splitter* s = impl<Splitter>(splitter);
    if (s && index >= 0 && size_t(index) < s->dests.size())
        set_mix_volume(s->dests[index].vol, kMaxChannels, mix_of(mix), volume, src, dst);
}

// --- Voices ---

bool AcquireVoiceSlot(AudioRendererConfig* config, VoiceType* voice, int sample_rate, int channels,
                      SampleFormat format, int priority, const void* parameter, size_t parameter_size) {
    std::lock_guard lock(g_mutex);
    Renderer* r = renderer_of(config);
    if (!r || channels <= 0 || channels > kMaxChannels || sample_rate <= 0) return false;
    if (r->live_voices >= std::max(r->param.voice_count, 1)) return false;
    static std::atomic<int> logged{0};
    if (logged++ < 24 || verbose())
        printf("[audren] AcquireVoiceSlot: %d Hz, %d channels, format %d, priority %d, parameter %zu bytes\n",
               sample_rate, channels, int(format), priority, parameter_size);
    auto v = std::make_unique<Voice>();
    v->sample_rate = sample_rate;
    v->channels = channels;
    v->format = format;
    v->priority = priority;
    if (format == SampleFormat_Adpcm && parameter && parameter_size >= 32) memcpy(v->coefficients, parameter, 32);
    set_impl(voice, v.get());
    r->voices.push_back(std::move(v));
    r->live_voices++;
    return true;
}
void ReleaseVoiceSlot(AudioRendererConfig* config, VoiceType* voice) {
    std::lock_guard lock(g_mutex);
    Voice* v = impl<Voice>(voice);
    if (Renderer* r = renderer_of(config); r && v) {
        erase_owned(r->voices, v);
        r->live_voices--;
    }
    set_impl(voice, nullptr);
}
bool IsVoiceValid(const VoiceType* voice) {
    std::lock_guard lock(g_mutex);
    return impl<Voice>(voice) != nullptr;
}
int GetVoiceChannelCount(const VoiceType* voice) {
    std::lock_guard lock(g_mutex);
    Voice* v = impl<Voice>(voice);
    return v ? v->channels : 0;
}
VoiceType::PlayState GetVoicePlayState(const VoiceType* voice) {
    std::lock_guard lock(g_mutex);
    Voice* v = impl<Voice>(voice);
    return v ? VoiceType::PlayState(v->play_state) : VoiceType::PlayState_Stopped;
}
void SetVoicePlayState(VoiceType* voice, VoiceType::PlayState state) {
    std::lock_guard lock(g_mutex);
    Voice* v = impl<Voice>(voice);
    if (!v) return;
    if (state == VoiceType::PlayState_Stopped && v->play_state != VoiceType::PlayState_Stopped) {
        // Stopping releases the wave buffers still queued and rewinds (as the ADSP does on the next update).
        while (!v->queue.empty()) {
            v->released.push_back(v->queue.front().user);
            v->queue.pop_front();
        }
        v->offset = 0;
        v->played = 0;
        v->fraction = 0;
        memset(v->history, 0, sizeof v->history);
        memset(v->prev, 0, sizeof v->prev);
        for (auto& bq : v->biquad) memset(bq.s, 0, sizeof bq.s);
    }
    v->play_state = state;
}
int64_t GetVoicePlayedSampleCount(const VoiceType* voice) {
    std::lock_guard lock(g_mutex);
    Voice* v = impl<Voice>(voice);
    return v ? v->played : 0;
}
void SetVoicePitch(VoiceType* voice, float pitch) {
    std::lock_guard lock(g_mutex);
    if (Voice* v = impl<Voice>(voice)) v->pitch = pitch;
}
void SetVoiceDestination(AudioRendererConfig*, VoiceType* voice, SubMixType* mix) {
    std::lock_guard lock(g_mutex);
    if (Voice* v = impl<Voice>(voice)) v->dest = {mix_of(mix), nullptr};
}
void SetVoiceDestination(AudioRendererConfig*, VoiceType* voice, FinalMixType* mix) {
    std::lock_guard lock(g_mutex);
    if (Voice* v = impl<Voice>(voice)) v->dest = {mix_of(mix), nullptr};
}
void SetVoiceDestination(AudioRendererConfig*, VoiceType* voice, SplitterType* splitter) {
    std::lock_guard lock(g_mutex);
    if (Voice* v = impl<Voice>(voice)) v->dest = {nullptr, impl<Splitter>(splitter)};
}
void SetVoiceMixVolume(VoiceType* voice, SubMixType* mix, float volume, int src, int dst) {
    std::lock_guard lock(g_mutex);
    if (Voice* v = impl<Voice>(voice)) set_mix_volume(v->vol, v->channels, mix_of(mix), volume, src, dst);
}
void SetVoiceMixVolume(VoiceType* voice, FinalMixType* mix, float volume, int src, int dst) {
    std::lock_guard lock(g_mutex);
    if (Voice* v = impl<Voice>(voice)) set_mix_volume(v->vol, v->channels, mix_of(mix), volume, src, dst);
}
void SetVoiceBiquadFilterParameter(VoiceType* voice, int index, const BiquadFilterParameter& p) {
    std::lock_guard lock(g_mutex);
    Voice* v = impl<Voice>(voice);
    if (!v || index < 0 || index > 1) return;
    Biquad& bq = v->biquad[index];
    if (p.enable && !bq.enable) memset(bq.s, 0, sizeof bq.s);
    bq.enable = p.enable;
    for (int i = 0; i < 3; i++) bq.b[i] = p.numerator[i] / 16384.0f;
    for (int i = 0; i < 2; i++) bq.a[i] = p.denominator[i] / 16384.0f;
}
bool AppendWaveBuffer(VoiceType* voice, const WaveBuffer* wb) {
    std::lock_guard lock(g_mutex);
    Voice* v = impl<Voice>(voice);
    if (!v || !wb || v->queue.size() >= kMaxWaveBuffers) return false;
    v->queue.push_back({wb, static_cast<const uint8_t*>(wb->buffer), wb->size, wb->start_offset, wb->end_offset,
                        wb->loop, wb->end_of_stream, static_cast<const uint8_t*>(wb->context), wb->context_size});
    return true;
}
const WaveBuffer* GetReleasedWaveBuffer(VoiceType* voice) {
    std::lock_guard lock(g_mutex);
    Voice* v = impl<Voice>(voice);
    if (!v || v->released.empty()) return nullptr;
    const WaveBuffer* wb = v->released.front();
    v->released.pop_front();
    return wb;
}

// --- Effects ---

namespace {
Effect* add_effect(AudioRendererConfig* config, void* object, Mix* mix, EffectKind kind) {
    Renderer* r = renderer_of(config);
    if (!r || !mix) return nullptr;
    auto e = std::make_unique<Effect>();
    e->kind = kind;
    e->mix = mix;
    Effect* p = e.get();
    mix->effects.push_back(p);
    r->effects.push_back(std::move(e));
    set_impl(object, p);
    return p;
}
void remove_effect(AudioRendererConfig* config, void* object) {
    Effect* e = impl<Effect>(object);
    Renderer* r = renderer_of(config);
    if (!e || !r) return;
    if (e->mix) e->mix->effects.erase(std::remove(e->mix->effects.begin(), e->mix->effects.end(), e), e->mix->effects.end());
    erase_owned(r->effects, e);
    set_impl(object, nullptr);
}
void set_io(Effect* e, const int8_t* in, const int8_t* out, int count) {
    if (!e) return;
    e->count = std::clamp(count, 0, kMaxChannels);
    for (int i = 0; i < e->count; i++) e->input[i] = in[i], e->output[i] = out[i];
}
Result add_aux(AudioRendererConfig* config, AuxType* aux, Mix* mix, size_t size) {
    std::lock_guard lock(g_mutex);
    Effect* e = add_effect(config, aux, mix, EffectKind::Aux);
    if (!e) return Result{1};
    e->aux_capacity = int(size > 0x80 ? (size - 0x80) / 4 : 0);
    log_call("AddAux %p on a mix of %d buffers: %zu bytes (%d samples)\n", static_cast<void*>(aux), mix->buffers, size,
             e->aux_capacity);
    return ResultSuccess;
}
Result add_reverb(AudioRendererConfig* config, I3dl2ReverbType* reverb, Mix* mix, int channels_max) {
    std::lock_guard lock(g_mutex);
    Effect* e = add_effect(config, reverb, mix, EffectKind::I3dl2Reverb);
    if (!e) return Result{1};
    e->channels_max = channels_max;
    log_call("AddI3dl2Reverb %p on a mix of %d buffers, up to %d channels\n", static_cast<void*>(reverb), mix->buffers,
             channels_max);
    return ResultSuccess;
}
I3dl2Params* reverb_params(I3dl2ReverbType* reverb) {
    Effect* e = impl<Effect>(reverb);
    if (!e) return nullptr;
    e->params_dirty = true;
    return &e->params;
}
}  // namespace

Result AddAux(AudioRendererConfig* config, AuxType* aux, FinalMixType* mix, void*, void*, size_t size) {
    return add_aux(config, aux, mix_of(mix), size);
}
Result AddAux(AudioRendererConfig* config, AuxType* aux, SubMixType* mix, void*, void*, size_t size) {
    return add_aux(config, aux, mix_of(mix), size);
}
void RemoveAux(AudioRendererConfig* config, AuxType* aux, FinalMixType*) {
    std::lock_guard lock(g_mutex);
    remove_effect(config, aux);
}
void RemoveAux(AudioRendererConfig* config, AuxType* aux, SubMixType*) {
    std::lock_guard lock(g_mutex);
    remove_effect(config, aux);
}
bool IsAuxRemovable(const AuxType* aux) {
    std::lock_guard lock(g_mutex);
    Effect* e = impl<Effect>(aux);
    return !e || !e->enabled;
}
void SetAuxEnabled(AuxType* aux, bool enabled) {
    std::lock_guard lock(g_mutex);
    if (Effect* e = impl<Effect>(aux)) e->enabled = enabled;
}
void SetAuxInputOutput(AuxType* aux, const int8_t* in, const int8_t* out, int count) {
    std::lock_guard lock(g_mutex);
    Effect* e = impl<Effect>(aux);
    set_io(e, in, out, count);
    if (e) log_call("SetAuxInputOutput %p: %d channels (%d %d -> %d %d)\n", static_cast<void*>(aux), e->count, in[0],
                    count > 1 ? in[1] : -1, out[0], count > 1 ? out[1] : -1);
}
int GetAuxSampleCount(const AuxType* aux) {
    std::lock_guard lock(g_mutex);
    Effect* e = impl<Effect>(aux);
    return e ? e->aux_capacity : 0;
}
// What the renderer sent since the last read, in whole frames (sample_count samples per channel, a block each).
int ReadAuxSendBuffer(AuxType* aux, int32_t* out, int count) {
    std::lock_guard lock(g_mutex);
    Effect* e = impl<Effect>(aux);
    if (!e || !g_renderer || count <= 0) return 0;
    const size_t frame = size_t(std::max(e->count, 1)) * g_renderer->param.sample_count;
    const size_t n = std::min<size_t>(e->send.size(), size_t(count)) / frame * frame;
    std::copy(e->send.begin(), e->send.begin() + n, out);
    e->send.erase(e->send.begin(), e->send.begin() + n);
    return int(n);
}
int WriteAuxReturnBuffer(AuxType* aux, const int32_t* in, int count) {
    std::lock_guard lock(g_mutex);
    Effect* e = impl<Effect>(aux);
    if (!e || count <= 0) return 0;
    e->ret.insert(e->ret.end(), in, in + count);
    const size_t cap = size_t(std::max(e->aux_capacity, 1)) * 2;
    if (e->ret.size() > cap) e->ret.erase(e->ret.begin(), e->ret.begin() + (e->ret.size() - cap));
    return count;
}

size_t GetRequiredBufferSizeForI3dl2Reverb(int, int) { return 0x40000; }
// The SDK's formula (sdk+0x7d050): frames * channels * sample_count int32 samples and a 0x80-byte header.
size_t GetRequiredBufferSizeForAuxSendReturnBuffer(const AudioRendererParameter* p, int frames, int channels) {
    return (size_t(int64_t(frames) * channels * p->sample_count) * 4 + 0xbf) & ~size_t(0x3f);
}
Result AddI3dl2Reverb(AudioRendererConfig* config, I3dl2ReverbType* reverb, void*, size_t, FinalMixType* mix,
                      int channels) {
    return add_reverb(config, reverb, mix_of(mix), channels);
}
Result AddI3dl2Reverb(AudioRendererConfig* config, I3dl2ReverbType* reverb, void*, size_t, SubMixType* mix,
                      int channels) {
    return add_reverb(config, reverb, mix_of(mix), channels);
}
void RemoveI3dl2Reverb(AudioRendererConfig* config, I3dl2ReverbType* reverb, FinalMixType*) {
    std::lock_guard lock(g_mutex);
    remove_effect(config, reverb);
}
void RemoveI3dl2Reverb(AudioRendererConfig* config, I3dl2ReverbType* reverb, SubMixType*) {
    std::lock_guard lock(g_mutex);
    remove_effect(config, reverb);
}
bool IsI3dl2ReverbRemovable(const I3dl2ReverbType* reverb) {
    std::lock_guard lock(g_mutex);
    Effect* e = impl<Effect>(reverb);
    return !e || !e->enabled;
}
void SetI3dl2ReverbEnabled(I3dl2ReverbType* reverb, bool enabled) {
    std::lock_guard lock(g_mutex);
    if (Effect* e = impl<Effect>(reverb)) {
        if (enabled && !e->enabled) e->initialized = false;  // fresh delay lines, as a newly enabled effect
        e->enabled = enabled;
    }
}
void SetI3dl2ReverbInputOutput(I3dl2ReverbType* reverb, const int8_t* in, const int8_t* out, int count) {
    std::lock_guard lock(g_mutex);
    set_io(impl<Effect>(reverb), in, out, count);
}
#define REVERB_SETTER(name, field, conv)                     \
    void name(I3dl2ReverbType* reverb, float value) {        \
        std::lock_guard lock(g_mutex);                       \
        if (I3dl2Params* p = reverb_params(reverb)) p->field = conv; \
    }
REVERB_SETTER(SetI3dl2ReverbRoomGain, room_gain, value)
REVERB_SETTER(SetI3dl2ReverbRoomHfGain, room_hf_gain, value)
REVERB_SETTER(SetI3dl2ReverbLateReverbHfDecayRatio, hf_decay_ratio, value)
REVERB_SETTER(SetI3dl2ReverbReflectionsGain, reflection_gain, value)
REVERB_SETTER(SetI3dl2ReverbReverbGain, reverb_gain, value)
REVERB_SETTER(SetI3dl2ReverbLateReverbDiffusion, diffusion, value)
REVERB_SETTER(SetI3dl2ReverbLateReverbDensity, density, value)
REVERB_SETTER(SetI3dl2ReverbHfReference, reference_hf, value)
REVERB_SETTER(SetI3dl2ReverbDryGain, dry_gain, value)
#undef REVERB_SETTER
void SetI3dl2ReverbLateReverbDecayTime(I3dl2ReverbType* reverb, TimeSpan t) {
    std::lock_guard lock(g_mutex);
    if (I3dl2Params* p = reverb_params(reverb)) p->decay_time = std::max(float(t.ns / 1e9), 0.1f);
}
void SetI3dl2ReverbReflectionDelayTime(I3dl2ReverbType* reverb, TimeSpan t) {
    std::lock_guard lock(g_mutex);
    if (I3dl2Params* p = reverb_params(reverb)) p->reflection_delay = float(t.ns / 1e9);
}
void SetI3dl2ReverbLateReverbDelayTime(I3dl2ReverbType* reverb, TimeSpan t) {
    std::lock_guard lock(g_mutex);
    if (I3dl2Params* p = reverb_params(reverb)) p->late_delay = float(t.ns / 1e9);
}

Result AddBufferMixer(AudioRendererConfig* config, BufferMixerType* mixer, FinalMixType* mix) {
    std::lock_guard lock(g_mutex);
    return add_effect(config, mixer, mix_of(mix), EffectKind::BufferMixer) ? ResultSuccess : Result{1};
}
Result AddBufferMixer(AudioRendererConfig* config, BufferMixerType* mixer, SubMixType* mix) {
    std::lock_guard lock(g_mutex);
    return add_effect(config, mixer, mix_of(mix), EffectKind::BufferMixer) ? ResultSuccess : Result{1};
}
void RemoveBufferMixer(AudioRendererConfig* config, BufferMixerType* mixer, FinalMixType*) {
    std::lock_guard lock(g_mutex);
    remove_effect(config, mixer);
}
void RemoveBufferMixer(AudioRendererConfig* config, BufferMixerType* mixer, SubMixType*) {
    std::lock_guard lock(g_mutex);
    remove_effect(config, mixer);
}
bool IsBufferMixerRemovable(const BufferMixerType* mixer) {
    std::lock_guard lock(g_mutex);
    Effect* e = impl<Effect>(mixer);
    return !e || !e->enabled;
}
void SetBufferMixerEnabled(BufferMixerType* mixer, bool enabled) {
    std::lock_guard lock(g_mutex);
    if (Effect* e = impl<Effect>(mixer)) e->enabled = enabled;
}
void SetBufferMixerInputOutput(BufferMixerType* mixer, const int8_t* in, const int8_t* out, int count) {
    std::lock_guard lock(g_mutex);
    set_io(impl<Effect>(mixer), in, out, count);
}
void SetBufferMixerVolume(BufferMixerType* mixer, int index, float volume) {
    std::lock_guard lock(g_mutex);
    Effect* e = impl<Effect>(mixer);
    if (e && index >= 0 && index < kMaxMixBuffers) e->volume[index] = volume;
}

// --- Device sink ---

Result AddDeviceSink(AudioRendererConfig* config, DeviceSinkType* sink, FinalMixType* mix, const int8_t* input,
                     int count, const char* name) {
    std::lock_guard lock(g_mutex);
    Renderer* r = renderer_of(config);
    if (!r) return Result{1};
    auto s = std::make_unique<Sink>();
    s->mix = mix_of(mix);
    s->count = std::clamp(count, 0, kMaxChannels);
    for (int i = 0; i < s->count; i++) s->input[i] = input[i];
    set_impl(sink, s.get());
    r->sinks.push_back(std::move(s));
    log_call("AddDeviceSink '%s': %d channels (%d %d %d %d %d %d)\n", name ? name : "", count, input[0],
             count > 1 ? input[1] : -1, count > 2 ? input[2] : -1, count > 3 ? input[3] : -1,
             count > 4 ? input[4] : -1, count > 5 ? input[5] : -1);
    return ResultSuccess;
}
void RemoveDeviceSink(AudioRendererConfig* config, DeviceSinkType* sink, FinalMixType*) {
    std::lock_guard lock(g_mutex);
    if (Renderer* r = renderer_of(config)) erase_owned(r->sinks, impl<Sink>(sink));
    set_impl(sink, nullptr);
}
void SetDownMixParameter(DeviceSinkType* sink, const DeviceSinkType::DownMixParameter* p) {
    std::lock_guard lock(g_mutex);
    if (Sink* s = impl<Sink>(sink)) {
        memcpy(s->downmix, p->coeff, sizeof s->downmix);
        log_call("SetDownMixParameter: %.3f %.3f %.3f %.3f\n", p->coeff[0], p->coeff[1], p->coeff[2], p->coeff[3]);
    }
}
void SetDownMixParameterEnabled(DeviceSinkType* sink, bool enabled) {
    std::lock_guard lock(g_mutex);
    if (Sink* s = impl<Sink>(sink)) s->downmix_enabled = enabled;
}
Result SetAudioDeviceOutputVolume(const AudioDeviceName* name, float volume) {
    log_call("SetAudioDeviceOutputVolume '%.32s' %.3f\n", name ? name->name : "", volume);
    return ResultSuccess;
}

}  // namespace nn::audio
