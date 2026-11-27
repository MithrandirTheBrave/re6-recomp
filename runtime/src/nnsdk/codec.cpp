// nn::codec::HardwareOpusDecoder. El juego solo importa el constructor: el resto va por vtable, y
// el orden de los métodos virtuales es el del vtable que exporta el sdk (tools/vtable.py), así el
// compilador genera uno idéntico. El juego reserva 64 bytes para el objeto (main+0xd8d734).
//
// Cada paquete trae la cabecera de Nintendo (tamaño y rango final, big-endian) y luego el paquete Opus, que
// decodifica libopus (third_party/opus). El decodificador vive en la memoria de trabajo que da el juego
// (GetWorkBufferSize); si no cabe, en el heap. Si un paquete no se puede decodificar, silencio de su duración (el
// reloj de audio avanza igual).

#include <opus.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "nnsdk/types.h"

namespace {

uint32_t be32(const uint8_t* p) { return uint32_t{p[0]} << 24 | uint32_t{p[1]} << 16 | uint32_t{p[2]} << 8 | p[3]; }

// Muestras por canal de un paquete Opus (RFC 6716, 3.1): duración del frame por la config del TOC
// y número de frames por el código del TOC.
int opus_samples(const uint8_t* packet, size_t size, int sample_rate) {
    if (size == 0) return 0;
    int config = packet[0] >> 3;
    int tenths_ms;  // duración de un frame en décimas de ms
    if (config < 12)
        tenths_ms = (const int[]){100, 200, 400, 600}[config & 3];
    else if (config < 16)
        tenths_ms = (config & 1) ? 200 : 100;
    else
        tenths_ms = (const int[]){25, 50, 100, 200}[config & 3];
    int code = packet[0] & 3;
    int frames = code == 0 ? 1 : code < 3 ? 2 : (size > 1 ? packet[1] & 0x3F : 0);
    return frames * tenths_ms * sample_rate / 10000;
}

}  // namespace

namespace nn::codec {

class HardwareOpusDecoder {
public:
    explicit HardwareOpusDecoder(int);
    virtual ~HardwareOpusDecoder();
    virtual size_t GetWorkBufferSize(int sample_rate, int channels) const;
    virtual bool IsInitialized() const;
    virtual Result Initialize(int sample_rate, int channels, void* work, size_t work_size);
    virtual Result Finalize();
    virtual int GetSampleRate() const;
    virtual int GetChannelCount() const;
    virtual Result Reset();
    virtual Result DecodeInterleaved(size_t* consumed, int* samples, int16_t* out, size_t out_size, const void* in,
                                     size_t in_size);
    // La memoria del objeto la reserva el juego: el destructor con delete no la libera.
    static void operator delete(void*) {}

private:
    int sample_rate_ = 0, channels_ = 0;
    bool initialized_ = false, owned_ = false;
    ::OpusDecoder* dec_ = nullptr;  // libopus's (::OpusDecoder): in the game's work buffer, or ours if owned_
};
static_assert(sizeof(HardwareOpusDecoder) <= 64);  // MH Rise reserves 64 bytes for one

HardwareOpusDecoder::HardwareOpusDecoder(int) {}
HardwareOpusDecoder::~HardwareOpusDecoder() {}
size_t HardwareOpusDecoder::GetWorkBufferSize(int, int) const { return 64 * 1024; }
bool HardwareOpusDecoder::IsInitialized() const { return initialized_; }

Result HardwareOpusDecoder::Initialize(int sample_rate, int channels, void* work, size_t work_size) {
    if (dec_) Finalize();
    sample_rate_ = sample_rate;
    channels_ = channels;
    const int size = opus_decoder_get_size(channels);
    if (size > 0 && work && work_size >= size_t(size) && !(reinterpret_cast<uintptr_t>(work) & 7)) {
        dec_ = static_cast<::OpusDecoder*>(work);
        owned_ = false;
    } else {
        dec_ = static_cast<::OpusDecoder*>(malloc(size > 0 ? size_t(size) : 1));
        owned_ = true;
    }
    const int err = dec_ ? opus_decoder_init(dec_, sample_rate, channels) : OPUS_ALLOC_FAIL;
    if (err != OPUS_OK) {
        printf("[codec] opus_decoder_init(%d Hz, %d channels): %s\n", sample_rate, channels, opus_strerror(err));
        if (owned_) free(dec_);
        dec_ = nullptr;
    }
    initialized_ = true;
    return ResultSuccess;
}

Result HardwareOpusDecoder::Finalize() {
    if (owned_) free(dec_);
    dec_ = nullptr;
    owned_ = false;
    initialized_ = false;
    return ResultSuccess;
}

int HardwareOpusDecoder::GetSampleRate() const { return sample_rate_; }
int HardwareOpusDecoder::GetChannelCount() const { return channels_; }
Result HardwareOpusDecoder::Reset() {
    if (dec_) opus_decoder_ctl(dec_, OPUS_RESET_STATE);
    return ResultSuccess;
}

Result HardwareOpusDecoder::DecodeInterleaved(size_t* consumed, int* samples, int16_t* out, size_t out_size,
                                              const void* in, size_t in_size) {
    auto* data = static_cast<const uint8_t*>(in);
    size_t packet_size = in_size >= 8 ? be32(data) : 0;
    const uint8_t* packet = data + 8;
    size_t used = 8 + packet_size;
    if (in_size < 8 || used > in_size) {  // sin cabecera de Nintendo: el paquete entero
        packet = data;
        packet_size = in_size;
        used = in_size;
    }
    const int max = channels_ > 0 ? static_cast<int>(out_size / (channels_ * sizeof(int16_t))) : 0;
    int n = dec_ && packet_size ? opus_decode(dec_, packet, static_cast<opus_int32>(packet_size), out, max, 0) : -1;
    if (n < 0) {  // undecodable: silence of the packet's length
        static int logged = 0;
        if (dec_ && logged++ < 16) printf("[codec] opus_decode (%zu bytes): %s\n", packet_size, opus_strerror(n));
        n = std::min(opus_samples(packet, packet_size, sample_rate_), max);
        memset(out, 0, static_cast<size_t>(n) * channels_ * sizeof(int16_t));
    }
    *consumed = used;
    *samples = n;
    return ResultSuccess;
}

}  // namespace nn::codec

// nn::codec::OpusDecoder (the software decoder; RE6 uses it instead of the hardware one). Its vtable is slot for slot the
// same as HardwareOpusDecoder's (tools/vtable.py on RE6's sdk), so it shares the decoding above. RE6 keeps 0xa0
// bytes per object (main+0x167c8f4).
namespace nn::codec {

class OpusDecoder {
public:
    OpusDecoder();
    virtual ~OpusDecoder();
    virtual size_t GetWorkBufferSize(int sample_rate, int channels) const;
    virtual bool IsInitialized() const;
    virtual Result Initialize(int sample_rate, int channels, void* work, size_t work_size);
    virtual Result Finalize();
    virtual int GetSampleRate() const;
    virtual int GetChannelCount() const;
    virtual Result Reset();
    virtual Result DecodeInterleaved(size_t* consumed, int* samples, int16_t* out, size_t out_size, const void* in,
                                     size_t in_size);
    static void operator delete(void*) {}

private:
    HardwareOpusDecoder impl_{0};
};

OpusDecoder::OpusDecoder() {}
OpusDecoder::~OpusDecoder() {}
size_t OpusDecoder::GetWorkBufferSize(int r, int c) const { return impl_.GetWorkBufferSize(r, c); }
bool OpusDecoder::IsInitialized() const { return impl_.IsInitialized(); }
Result OpusDecoder::Initialize(int r, int c, void* w, size_t s) { return impl_.Initialize(r, c, w, s); }
Result OpusDecoder::Finalize() { return impl_.Finalize(); }
int OpusDecoder::GetSampleRate() const { return impl_.GetSampleRate(); }
int OpusDecoder::GetChannelCount() const { return impl_.GetChannelCount(); }
Result OpusDecoder::Reset() { return impl_.Reset(); }
Result OpusDecoder::DecodeInterleaved(size_t* consumed, int* samples, int16_t* out, size_t out_size, const void* in,
                                      size_t in_size) {
    return impl_.DecodeInterleaved(consumed, samples, out, out_size, in, in_size);
}

// As RE6's sdk does it (sdk+0x116400): the packet's size with its 8-byte Nintendo header (size, final range; BE), 0
// past 1508 bytes. The size argument isn't looked at.
size_t GetOpusPacketSize(const unsigned char* data, unsigned long) {
    size_t n = size_t{be32(data)} + 8;
    return n > 0x5e4 ? 0 : n;
}

// libopus's opus_packet_get_samples_per_frame on the packet after its header (sdk+0x116460).
static int samples_per_frame(const unsigned char* d, int fs) {
    if (d[0] & 0x80) return (fs << ((d[0] >> 3) & 3)) / 400;
    if ((d[0] & 0x60) == 0x60) return (d[0] & 0x08) ? fs / 50 : fs / 100;
    int a = (d[0] >> 3) & 3;
    return a == 3 ? fs * 60 / 1000 : (fs << a) / 100;
}
int GetOpusPacketSampleCountPerFrame(int* out, const unsigned char* data, unsigned long, int sample_rate) {
    *out = samples_per_frame(data + 8, sample_rate);
    return 0;
}
int GetOpusPacketSampleCountPerFrame(const unsigned char* data, unsigned long size, int sample_rate) {
    return size < 9 ? -1 : samples_per_frame(data + 8, sample_rate);
}

}  // namespace nn::codec
