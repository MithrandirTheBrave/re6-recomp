#pragma once
// nn::audio AudioOut types (audio.cpp), shared with the audio renderer (audio_renderer.cpp), which plays its mix
// through an AudioOut of its own: the same process-wide AAudio queue and the same audio clock.

#include <cstddef>
#include <cstdint>

#include "nnsdk/types.h"

namespace nn::audio {

struct AudioDeviceName {
    char name[256];
};

struct AudioOutParameter {  // lo que rellena el sink tras InitializeAudioOutParameter
    int32_t sample_rate;
    uint16_t channel_count;
    uint16_t reserved;
    uint32_t magic;
};
struct AudioOutBuffer {  // 40 bytes en el juego (stride de su array); el formato interno es nuestro
    void* next;
    void* buffer;
    size_t buffer_size;
    size_t data_size;
    size_t reserved;
};
static_assert(sizeof(AudioOutBuffer) == 40);
struct AudioOut {
    uint32_t handle;  // el sink lee esta palabra como "abierto" y la pone a 0 tras cerrar
};

void InitializeAudioOutParameter(AudioOutParameter* p);
Result OpenDefaultAudioOut(AudioOut* out, const AudioOutParameter& p);
void SetAudioOutBufferInfo(AudioOutBuffer* b, void* buffer, size_t buffer_size, size_t data_size);
Result StartAudioOut(AudioOut* out);
void StopAudioOut(AudioOut* out);
void CloseAudioOut(AudioOut* out);
bool AppendAudioOutBuffer(AudioOut* out, AudioOutBuffer* b);
AudioOutBuffer* GetReleasedAudioOutBuffer(AudioOut* out);

}  // namespace nn::audio
