// nn::hid: the SDK's vibration graph (VibrationNode and the classes under it), with the layout of the SDK that
// Resident Evil 6 was built with (its exefs "sdk", read 2026-12-01). The game makes the nodes in its own memory, all
// from one pool of 0xc0-byte blocks (main 1.0.2 +0x1baab8 sets the size; players +0x163c920, targets +0x1717ffc, the
// mixer +0x17181c4), and connects them with VibrationNodeConnection: players of .bnvib files and writers of single
// values, through mixers, to a VibrationTarget per actuator. A thread of its own calls VibrationNode::Update() every
// DefaultVibrationSampleInterval (5 ms, +0x1717cc0) and the game reads back IsPlaying and the like, so the graph is
// worked out whole as in the SDK.
//
// The sizes are the SDK's: node and writer 0x40, mixer 0x40 (its mix mode at +0x3c; this SDK has no compressor),
// target 0x48 (+0x40 handle set, +0x44 the handle), player 0xc0 (+0x39 loaded, +0x3a playing, +0x3b loop, +0x3c the
// sample playing, +0x40 the next, +0x44 loop start, +0x48 loop end, +0x4c pause between loops, +0x50 the file's
// VibrationFileInfo, +0x70 the parser's context). (Until 2026-12-01 these were MH Rise's later SDK: a player of 0xd0,
// written 16 bytes past each of the game's blocks, and a mixer and target 8 bytes bigger.) One recursive mutex guards
// the whole graph: the SDK has several, but nothing here calls the game while holding it.
//
// What the targets end up with goes to the device: player 1's actuators (the handheld or No1, left and right), one
// sample per Update into NnsdkInput::rumble, as the game's own strength (unscaled; all 0 while the Gameplay > Vibration
// setting, mhr.ini game_vibration, is off); the app reads them every 20 ms and plays them (GameActivity, which also
// scales them by the setting's strength): a controller's left motor gets the left actuator and its right motor the
// right one, a single motor (the device's own) everything together. The game's effects (nativeNXx64/etc/*.vib: 118 made of
// two timed steps, 31 HD rumble files of 125 ms to 3 s) differ mostly in how their strength moves over time, so every
// sample is kept: until 2026-12-01 only one value every 20 ms (and only on a change of 10 or more) reached the motor,
// and every gun felt the same.

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "nnsdk/host.h"
#include "nnsdk/ini.h"
#include "nnsdk/runtime.h"
#include "nnsdk/types.h"

#define HIDDEN __attribute__((visibility("hidden")))

namespace nn::hid {

struct VibrationValue {
    float amplitude_low, frequency_low, amplitude_high, frequency_high;
};
struct VibrationModulation {
    float gain_low, pitch_low, gain_high, pitch_high;
};
struct VibrationDeviceHandle {
    uint32_t storage;
};
struct VibrationDeviceInfo {  // (as in hid.cpp)
    uint32_t device_type;
    uint32_t position;
};
enum VibrationMixMode : int {
    VibrationMixMode_None = 0,
    VibrationMixMode_MaxAmplitude = 1,            // la entrada con más amplitud total, entera
    VibrationMixMode_MaxAmplitudePerSubband = 2,  // la mayor de cada banda por separado
    VibrationMixMode_AmplitudeSum = 3,            // suma de amplitudes, frecuencia media ponderada
};

// Cabecera de un .bnvib tal como la devuelve GetFileInfo (el juego lee sampleLength y samplingRate, main+0x6f89a34).
struct VibrationFileInfo {
    uint32_t meta_data_size;
    uint16_t format_id;
    uint16_t sampling_rate;
    uint32_t data_size;
    int32_t sample_length;
    int32_t is_loop;
    int32_t loop_start_position;
    int32_t loop_end_position;
    int32_t loop_interval;
};
static_assert(sizeof(VibrationFileInfo) == 0x20);

namespace detail {
// Nodo de nn::util::IntrusiveList: lista circular con cabecera, {anterior, siguiente}.
struct ListNode {
    ListNode* prev;
    ListNode* next;
};
}  // namespace detail

class VibrationNodeConnection;

// Base: enlace en la lista global de nodos (+0x08), valor actual (+0x18), lista de conexiones que llegan (+0x28) y la
// muestra en la que se calculó (+0x38). Los derivados empiezan en +0x39, dentro del relleno del final de la base.
class VibrationNode : public detail::ListNode {
public:
    static void Update();
    VibrationValue GetCurrentVibration() const;
    bool IsConnectedTo(const VibrationNode* destination) const;
    // Por si el juego borra uno con delete a través de la vtable: la memoria es de su allocator.
    HIDDEN static void operator delete(void* p) { nnsdk::host().game_delete(p); }

protected:
    HIDDEN VibrationNode();
    HIDDEN virtual ~VibrationNode();
    HIDDEN virtual void OnNextSampleRequired(VibrationValue* value, detail::ListNode* inputs);
    HIDDEN void SetCurrentVibration(const VibrationValue& value);

private:
    friend class VibrationNodeConnection;
    friend class VibrationMixer;
    HIDDEN void SyncSampleNumber();

    VibrationValue value_;
    detail::ListNode inputs_;
    uint8_t sample_;
};

class VibrationNodeConnection : public detail::ListNode {
public:
    VibrationNodeConnection();
    virtual ~VibrationNodeConnection();
    bool Connect(VibrationNode* source, VibrationNode* destination);
    void Disconnect();
    bool IsConnected() const;
    VibrationNode* GetDestination() const;
    void SetModulation(const VibrationModulation& modulation);
    HIDDEN static void operator delete(void* p) { nnsdk::host().game_delete(p); }

private:
    friend class VibrationNode;
    friend class VibrationMixer;
    VibrationNode* source_;
    VibrationNode* destination_;
    VibrationModulation modulation_;
};

class VibrationMixer : public VibrationNode {
public:
    VibrationMixer();
    ~VibrationMixer() override;
    void SetMixMode(const VibrationMixMode& mode);

protected:
    HIDDEN void OnNextSampleRequired(VibrationValue* value, detail::ListNode* inputs) override;

private:
    int32_t mix_mode_;
};

class VibrationTarget : public VibrationMixer {
public:
    VibrationTarget();
    ~VibrationTarget() override;
    void SetVibrationDeviceHandle(const VibrationDeviceHandle& handle);
    void UnsetVibrationDeviceHandle();
    bool IsVibrationDeviceHandleSet() const;
    void GetVibrationDeviceInfo(VibrationDeviceInfo* out) const;

protected:
    HIDDEN void OnNextSampleRequired(VibrationValue* value, detail::ListNode* inputs) override;

private:
    bool handle_set_;
    VibrationDeviceHandle handle_;
};

class VibrationWriter : public VibrationNode {
public:
    VibrationWriter();
    ~VibrationWriter() override;
    void Write(const VibrationValue& value);

protected:
    HIDDEN void OnNextSampleRequired(VibrationValue* value, detail::ListNode* inputs) override;
};

class VibrationPlayer : public VibrationNode {
public:
    VibrationPlayer();
    ~VibrationPlayer() override;
    Result Load(const void* address, size_t size);
    Result SetVibrationFileAddress(const void* address, size_t size) { return Load(address, size); }  // (the later name)
    void Unload();
    bool IsLoaded() const;
    VibrationFileInfo GetFileInfo() const;
    void Play();
    void Stop();
    bool IsPlaying() const;
    void SetCurrentPosition(int position);
    int GetCurrentPosition() const;
    void SetLoop(bool loop);
    bool IsLoop() const;
    void SetLoopStartPosition(int position);
    void SetLoopEndPosition(int position);
    void SetLoopInterval(int interval);

protected:
    HIDDEN void OnNextSampleRequired(VibrationValue* value, detail::ListNode* inputs) override;

private:
    HIDDEN void Retrieve(VibrationValue* value, int index) const;

    bool loaded_;
    bool playing_;
    bool loop_;
    int32_t position_;     // the sample playing now
    int32_t next_;         // the next; negative during the pause between rounds of the loop
    int32_t loop_start_;
    int32_t loop_end_;
    int32_t loop_interval_;
    VibrationFileInfo info_;
    // VibrationFileParserContext: the samples and how many; the rest of the SDK's isn't used.
    const uint8_t* data_;
    [[maybe_unused]] uint32_t reserved_;
    int32_t sample_count_;
    [[maybe_unused]] uint8_t parser_reserved_[0x40];
};

static_assert(sizeof(VibrationNode) == 0x40);
static_assert(sizeof(VibrationNodeConnection) == 0x38);
static_assert(sizeof(VibrationMixer) == 0x40);
static_assert(sizeof(VibrationTarget) == 0x48);
static_assert(sizeof(VibrationWriter) == 0x40);
static_assert(sizeof(VibrationPlayer) == 0xc0);

void GetVibrationDeviceInfo(VibrationDeviceInfo* out, const VibrationDeviceHandle& handle);  // hid.cpp

}  // namespace nn::hid

using namespace nn;
using namespace nn::hid;

namespace {

// Lo que vale un nodo sin vibración: amplitud 0 en las dos bandas, a 160 y 320 Hz.
constexpr VibrationValue kSilence{0.0f, 160.0f, 0.0f, 320.0f};

// Errores de ParseVibrationFile (módulo hid, 202).
constexpr Result kResultInvalidVibrationFile{202 | 141 << 9};
constexpr Result kResultUnsupportedFormat{202 | 142 << 9};
constexpr Result kResultUnsupportedSamplingRate{202 | 143 << 9};
constexpr Result kResultTruncatedData{202 | 144 << 9};
constexpr Result kResultInvalidLoopRange{202 | 145 << 9};

std::recursive_mutex& graph_mutex() {
    static std::recursive_mutex m;
    return m;
}

detail::ListNode& all_nodes() {
    static detail::ListNode head{&head, &head};
    return head;
}

// Número de la muestra en curso (VibrationNode::Update lo avanza): un nodo ya calculado en esta muestra no se repite
// aunque lo alcancen varias conexiones.
uint8_t g_sample = 0;

void link_back(detail::ListNode& head, detail::ListNode& node) {
    node.prev = head.prev;
    node.next = &head;
    head.prev->next = &node;
    head.prev = &node;
}

void unlink(detail::ListNode& node) {
    node.prev->next = node.next;
    node.next->prev = node.prev;
    node.prev = node.next = &node;
}

uint32_t read32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, sizeof v);
    return v;
}

// El formato .bnvib igual que nn::hid::detail::ParseVibrationFile: tamaño de la metainformación (4, 12 o 16),
// formato 3, 200 muestras por segundo, inicio y fin del bucle y pausa entre vueltas si los hay, y luego el tamaño de
// los datos y las muestras de 4 bytes.
Result parse_vibration_file(VibrationFileInfo* info, const uint8_t** data, int32_t* count, const uint8_t* file,
                            size_t size) {
    if (!file || size < 8) return kResultInvalidVibrationFile;
    info->meta_data_size = read32(file);
    memcpy(&info->format_id, file + 4, 2);
    memcpy(&info->sampling_rate, file + 6, 2);
    if (info->meta_data_size < 4) return kResultInvalidVibrationFile;
    if (info->format_id != 3) return kResultUnsupportedFormat;
    if (info->sampling_rate != 200) return kResultUnsupportedSamplingRate;
    const bool loop = info->meta_data_size >= 0xc;
    info->is_loop = loop;
    if (loop) {
        if (size < 0x10) return kResultInvalidVibrationFile;
        info->loop_start_position = static_cast<int32_t>(read32(file + 8));
        info->loop_end_position = static_cast<int32_t>(read32(file + 0xc));
        info->loop_interval = 0;
        if (read32(file + 8) > read32(file + 0xc)) return kResultInvalidLoopRange;
        if (info->meta_data_size >= 0x10) {
            if (size < 0x14) return kResultInvalidVibrationFile;
            info->loop_interval = static_cast<int32_t>(read32(file + 0x10));
            if (info->loop_interval < 0) return kResultInvalidLoopRange;
        }
    }
    const size_t header = size_t{info->meta_data_size} + 8;
    if (header > size) return kResultInvalidVibrationFile;
    info->data_size = read32(file + info->meta_data_size + 4);
    info->sample_length = static_cast<int32_t>(info->data_size >> 2);
    if (loop) {
        if (static_cast<uint32_t>(info->loop_end_position) > static_cast<uint32_t>(info->sample_length))
            return kResultInvalidLoopRange;
    } else {
        info->loop_start_position = 0;
        info->loop_end_position = info->sample_length;
        info->loop_interval = 0;
    }
    *data = file + header;
    *count = info->sample_length;
    return header + info->data_size > size ? kResultTruncatedData : ResultSuccess;
}

// ---- To the device: player 1's actuators ----
// What player 1's targets sent in this sample (VibrationTarget::OnNextSampleRequired): each band, the stronger of the
// left and right actuators, and each side's two bands together. Cleared at the start of every Update, so a target that
// stops sending (gone, or its handle unset) stops the vibration.
float g_low = 0, g_high = 0, g_side[2] = {};

// Two bands as one strength: the stronger plus half the other (two at once feel stronger than one), at most 1
float together(float low, float high) {
    return std::fmin(1.0f, std::fmax(low, high) + 0.5f * std::fmin(low, high));
}

// A handle (hid.cpp make_handle: type | npad id << 8 | actuator << 16) of player 1: No1 or the handheld
bool player1(uint32_t handle) {
    const uint32_t id = handle >> 8 & 0xFF;
    return id == 0 || id == 0x20;
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// The setting (mhr.ini game_vibration: 0 off, 1 weak, 2 medium, 3 strong), read at most once a second
int vibration_level() {
    static int level = 0;
    static int64_t next = 0;
    const int64_t now = now_ms();
    if (now >= next) {
        next = now + 1000;
        const int v = static_cast<int>(nnsdk::ini::number("game_vibration"));
        level = v >= 1 && v <= 3 ? v : 0;
    }
    return level;
}

// This sample for the app (NnsdkInput::rumble), each as the game's strength 0..1 in 0..255: everything together, the
// left side, the right side. (The game's amplitudes are the Joy-Con's: its gun effects peak at 0.2 to 0.4 before the
// mixer's gain of 0.8, and fade out slowly; how much to raise them, and where the faint tail is cut, is the app's,
// per kind of motor.) Every 10 s while on, the strongest and how much of the time it vibrated go to the log.
void publish(int level) {
    NnsdkInput* in = nnsdk::host().input;
    if (!in) return;
    auto byte = [&](float a) -> uint32_t {
        if (!level || a <= 0.0f) return 0;
        return static_cast<uint32_t>(std::lround(std::fmin(255.0f, a * 255.0f)));
    };
    const float both = together(g_low, g_high);
    const uint32_t sample = byte(both) | byte(g_side[0]) << 8 | byte(g_side[1]) << 16;
    const uint64_t n = in->rumble_count.load(std::memory_order_relaxed);
    in->rumble[n % NnsdkInput::kRumbleSamples].store(sample, std::memory_order_relaxed);
    in->rumble_count.store(n + 1, std::memory_order_release);
    static float peak = 0;
    static int samples = 0, on = 0;
    static int64_t next_log = 0;
    if (!level) return;
    peak = std::fmax(peak, both);
    samples++;
    if ((sample & 0xFF) >= 12) on++;
    const int64_t now = now_ms();
    if (now >= next_log) {
        if (next_log && on) {
            printf("[vibration] last 10 s: strongest %.2f, vibrating %d%% of the time (level %d)\n", peak,
                   samples ? on * 100 / samples : 0, level);
            fflush(stdout);
        }
        next_log = now + 10000;
        peak = 0, samples = on = 0;
    }
}

}  // namespace

namespace nn::hid {

// --- VibrationNode ---

VibrationNode::VibrationNode() : detail::ListNode{this, this}, value_(kSilence), inputs_{&inputs_, &inputs_} {
    std::lock_guard lock(graph_mutex());
    sample_ = g_sample;
    link_back(all_nodes(), *this);
}

// Como el SDK, solo sale de la lista global: las conexiones que lo usen son cosa del juego (las desconecta antes).
VibrationNode::~VibrationNode() {
    std::lock_guard lock(graph_mutex());
    if (next != this) unlink(*this);
}

void VibrationNode::OnNextSampleRequired(VibrationValue*, detail::ListNode*) {}

VibrationValue VibrationNode::GetCurrentVibration() const {
    std::lock_guard lock(graph_mutex());
    return value_;
}

void VibrationNode::SetCurrentVibration(const VibrationValue& value) {
    std::lock_guard lock(graph_mutex());
    value_ = value;
}

// Primero las fuentes (recursivo), luego este nodo si aún no tiene la muestra actual.
void VibrationNode::SyncSampleNumber() {
    for (detail::ListNode* n = inputs_.next; n != &inputs_; n = n->next) {
        if (VibrationNode* source = static_cast<VibrationNodeConnection*>(n)->source_) source->SyncSampleNumber();
    }
    if (sample_ == g_sample) return;
    VibrationValue value = value_;
    OnNextSampleRequired(&value, &inputs_);
    value_ = value;
    sample_ = g_sample;
}

// Whether a connection from this node reaches destination
bool VibrationNode::IsConnectedTo(const VibrationNode* destination) const {
    std::lock_guard lock(graph_mutex());
    if (!destination) return false;
    for (const detail::ListNode* n = destination->inputs_.next; n != &destination->inputs_; n = n->next)
        if (static_cast<const VibrationNodeConnection*>(n)->source_ == this) return true;
    return false;
}

void VibrationNode::Update() {
    const int level = vibration_level();  // (outside the lock: it may read the settings file)
    std::lock_guard lock(graph_mutex());
    ++g_sample;
    g_low = g_high = g_side[0] = g_side[1] = 0.0f;
    detail::ListNode& head = all_nodes();
    for (detail::ListNode* n = head.next; n != &head; n = n->next) static_cast<VibrationNode*>(n)->SyncSampleNumber();
    publish(level);  // (where the SDK sends the targets' values to the controllers)
}

// --- VibrationNodeConnection ---

VibrationNodeConnection::VibrationNodeConnection()
    : detail::ListNode{this, this}, source_(nullptr), destination_(nullptr), modulation_{1.0f, 1.0f, 1.0f, 1.0f} {}

VibrationNodeConnection::~VibrationNodeConnection() { Disconnect(); }

// Falla si ya está conectada o si el destino ya tiene una conexión desde esa fuente.
bool VibrationNodeConnection::Connect(VibrationNode* source, VibrationNode* destination) {
    std::lock_guard lock(graph_mutex());
    if (destination_ || !destination) return false;
    for (detail::ListNode* n = destination->inputs_.next; n != &destination->inputs_; n = n->next) {
        if (static_cast<VibrationNodeConnection*>(n)->source_ == source) return false;
    }
    source_ = source;
    destination_ = destination;
    link_back(destination->inputs_, *this);
    return true;
}

void VibrationNodeConnection::Disconnect() {
    std::lock_guard lock(graph_mutex());
    if (!destination_) return;
    if (next != this) unlink(*this);
    source_ = destination_ = nullptr;
}

bool VibrationNodeConnection::IsConnected() const {
    std::lock_guard lock(graph_mutex());
    return destination_ != nullptr;
}

VibrationNode* VibrationNodeConnection::GetDestination() const { return destination_; }

void VibrationNodeConnection::SetModulation(const VibrationModulation& modulation) {
    std::lock_guard lock(graph_mutex());
    modulation_ = modulation;
}

// --- VibrationMixer ---

VibrationMixer::VibrationMixer() : mix_mode_(VibrationMixMode_MaxAmplitudePerSubband) {}
VibrationMixer::~VibrationMixer() = default;

void VibrationMixer::SetMixMode(const VibrationMixMode& mode) {
    std::lock_guard lock(graph_mutex());
    mix_mode_ = mode;
}

// Cada entrada es el valor actual de su fuente con la modulación de la conexión (ganancia en la amplitud, tono en la
// frecuencia). (This SDK's mixer has no compressor.)
void VibrationMixer::OnNextSampleRequired(VibrationValue* value, detail::ListNode* inputs) {
    std::lock_guard lock(graph_mutex());
    *value = kSilence;
    float weighted_low = 0.0f, weighted_high = 0.0f;
    for (detail::ListNode* n = inputs->next; n != inputs; n = n->next) {
        auto* connection = static_cast<VibrationNodeConnection*>(n);
        if (mix_mode_ == VibrationMixMode_None || !connection->source_) continue;
        const VibrationValue in = connection->source_->value_;
        const VibrationModulation& m = connection->modulation_;
        const float low = in.amplitude_low * m.gain_low, high = in.amplitude_high * m.gain_high;
        const float freq_low = in.frequency_low * m.pitch_low, freq_high = in.frequency_high * m.pitch_high;
        switch (mix_mode_) {
            case VibrationMixMode_MaxAmplitude:
                if (low + high >= value->amplitude_low + value->amplitude_high)
                    *value = {low, freq_low, high, freq_high};
                break;
            case VibrationMixMode_MaxAmplitudePerSubband:
                if (low >= value->amplitude_low) value->amplitude_low = low, value->frequency_low = freq_low;
                if (high >= value->amplitude_high) value->amplitude_high = high, value->frequency_high = freq_high;
                break;
            case VibrationMixMode_AmplitudeSum:
                value->amplitude_low += low;
                value->amplitude_high += high;
                weighted_low += low * freq_low;
                weighted_high += high * freq_high;
                break;
        }
    }
    if (mix_mode_ == VibrationMixMode_AmplitudeSum) {
        if (value->amplitude_low > 0.0f) value->frequency_low = weighted_low / value->amplitude_low;
        if (value->amplitude_high > 0.0f) value->frequency_high = weighted_high / value->amplitude_high;
    }
}

// --- VibrationTarget: el mezclador final de un actuador ---

VibrationTarget::VibrationTarget() : handle_set_(false), handle_{0} {}
VibrationTarget::~VibrationTarget() = default;

void VibrationTarget::SetVibrationDeviceHandle(const VibrationDeviceHandle& handle) {
    std::lock_guard lock(graph_mutex());
    handle_set_ = true;
    handle_ = handle;
}

// The SDK first sends silence to the actuator so it doesn't keep vibrating: here, a target that stops sending is
// silence from the next Update on (g_low and g_high are cleared each time).
void VibrationTarget::UnsetVibrationDeviceHandle() {
    std::lock_guard lock(graph_mutex());
    handle_set_ = false;
    handle_ = {0};
}

bool VibrationTarget::IsVibrationDeviceHandleSet() const {
    std::lock_guard lock(graph_mutex());
    return handle_set_;
}

// The actuator's kind and side (hid.cpp), zeros without a handle
void VibrationTarget::GetVibrationDeviceInfo(VibrationDeviceInfo* out) const {
    std::lock_guard lock(graph_mutex());
    if (handle_set_) nn::hid::GetVibrationDeviceInfo(out, handle_);
    else *out = {};
}

// Without a handle it keeps its last value, as the SDK. With one it mixes, and the value goes to the actuator: player
// 1's to the device (Update, publish).
void VibrationTarget::OnNextSampleRequired(VibrationValue* value, detail::ListNode* inputs) {
    std::lock_guard lock(graph_mutex());
    if (!handle_set_) return;
    VibrationMixer::OnNextSampleRequired(value, inputs);
    if (player1(handle_.storage)) {
        g_low = std::fmax(g_low, value->amplitude_low);
        g_high = std::fmax(g_high, value->amplitude_high);
        const uint32_t side = handle_.storage >> 16 & 0xFF;  // (hid.cpp: 0 left, 1 right)
        if (side <= 1) g_side[side] = std::fmax(g_side[side], together(value->amplitude_low, value->amplitude_high));
    }
}

// --- VibrationWriter: el valor que escribe el juego, tal cual ---

VibrationWriter::VibrationWriter() = default;
VibrationWriter::~VibrationWriter() = default;
void VibrationWriter::Write(const VibrationValue& value) { SetCurrentVibration(value); }
void VibrationWriter::OnNextSampleRequired(VibrationValue*, detail::ListNode*) {}

// --- VibrationPlayer: plays a .bnvib, one sample per Update (this SDK's: no delay, no speed) ---

VibrationPlayer::VibrationPlayer()
    : loaded_(false), playing_(false), loop_(false), position_(0), next_(0), loop_start_(0), loop_end_(0),
      loop_interval_(0), info_{}, data_(nullptr), reserved_(0), sample_count_(0), parser_reserved_{} {}
VibrationPlayer::~VibrationPlayer() = default;

// As the SDK: not loaded while it parses; then loaded and stopped at 0, with the file's loop, and silent.
Result VibrationPlayer::Load(const void* address, size_t size) {
    std::lock_guard lock(graph_mutex());
    loaded_ = false;
    Result r = parse_vibration_file(&info_, &data_, &sample_count_, static_cast<const uint8_t*>(address), size);
    if (r.value) return r;
    loaded_ = true;
    playing_ = false;
    position_ = next_ = 0;
    loop_ = info_.is_loop != 0;
    SetCurrentVibration(kSilence);
    loop_start_ = info_.loop_start_position;
    loop_end_ = info_.loop_end_position;
    loop_interval_ = info_.loop_interval;
    return ResultSuccess;
}

void VibrationPlayer::Unload() { loaded_ = false; }
bool VibrationPlayer::IsLoaded() const { return loaded_; }
bool VibrationPlayer::IsPlaying() const { return playing_; }
bool VibrationPlayer::IsLoop() const { return loop_; }
int VibrationPlayer::GetCurrentPosition() const { return position_; }

VibrationFileInfo VibrationPlayer::GetFileInfo() const {
    std::lock_guard lock(graph_mutex());
    return info_;
}

void VibrationPlayer::Play() {
    std::lock_guard lock(graph_mutex());
    if (loaded_) playing_ = true;
}

// It stays at the next sample: Play() goes on from there.
void VibrationPlayer::Stop() {
    std::lock_guard lock(graph_mutex());
    if (!loaded_) return;
    position_ = next_;
    playing_ = false;
    SetCurrentVibration(kSilence);
}

void VibrationPlayer::SetCurrentPosition(int position) {
    std::lock_guard lock(graph_mutex());
    if (!loaded_) return;
    position_ = next_ = position;
    if (!playing_) return;
    VibrationValue value;
    Retrieve(&value, position);
    SetCurrentVibration(value);
}

void VibrationPlayer::SetLoop(bool loop) {
    std::lock_guard lock(graph_mutex());
    if (loaded_) loop_ = loop;
}

void VibrationPlayer::SetLoopStartPosition(int position) {
    std::lock_guard lock(graph_mutex());
    if (loaded_ && position >= 0) loop_start_ = position;
}

void VibrationPlayer::SetLoopEndPosition(int position) {
    std::lock_guard lock(graph_mutex());
    if (loaded_ && position >= 0) loop_end_ = position;
}

void VibrationPlayer::SetLoopInterval(int interval) {
    std::lock_guard lock(graph_mutex());
    if (loaded_ && interval >= 0) loop_interval_ = interval;
}

// A 4-byte sample: low amplitude, low frequency, high amplitude, high frequency. Amplitude in 1/255; frequency with 3
// bits of octave (10 Hz << n) and 5 of fine semitone (2^(k/32)).
void VibrationPlayer::Retrieve(VibrationValue* value, int index) const {
    if (!data_ || index < 0 || index >= sample_count_) {
        *value = kSilence;
        return;
    }
    const uint8_t* s = data_ + size_t(index) * 4;
    auto frequency = [](uint8_t b) { return std::exp2(float(b & 0x1F) / 32.0f) * float(10 << (b >> 5)); };
    *value = {s[0] / 255.0f, frequency(s[1]), s[2] / 255.0f, frequency(s[3])};
}

// The SDK's (sdk +0x242d80): with a loop, past its end (or past the pause) the next sample is -pause (counting silent
// samples up to 0) or the loop's start; at 0 after a pause, the loop's start. Without one, at the end it stops and goes
// back to 0. Then, while playing, the next sample (silence outside the file) and one on.
void VibrationPlayer::OnNextSampleRequired(VibrationValue* value, detail::ListNode*) {
    std::lock_guard lock(graph_mutex());
    if (!loaded_) {
        *value = kSilence;
        return;
    }
    if (!playing_) return;
    if (loop_) {
        if (next_ < -loop_interval_ || next_ >= loop_end_) next_ = loop_interval_ >= 1 ? -loop_interval_ : loop_start_;
    } else if (next_ >= info_.sample_length) {
        position_ = next_ = 0;
        playing_ = false;
        *value = kSilence;
        return;
    }
    if (position_ < 0 && next_ == 0) next_ = loop_start_;
    Retrieve(value, next_);
    position_ = next_;
    next_ = position_ + 1;
}

}  // namespace nn::hid
