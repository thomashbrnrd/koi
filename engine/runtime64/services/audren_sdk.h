// audren through the game SDK's own CPU audio renderer (docs/AUDIO_SDK_RENDERER.md). See audren_sdk.c.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct AudrenSdk AudrenSdk;

// On the game thread that opens the renderer (its nn::os TLS is used). iparam: the AudioRendererParameterInternal
// (0x34 bytes) the game sent to audren:u OpenAudioRenderer. NULL when the game's SDK has no in-process renderer or
// it fails to open (the reason is logged).
AudrenSdk *audren_sdk_open(const uint8_t *iparam);
// On the calling game thread: AudioRenderSystem::Update with the RequestUpdate buffers; the nn::Result.
uint32_t audren_sdk_update(AudrenSdk *a, void *out, size_t out_size, void *perf, size_t perf_size, const void *in,
                           size_t in_size);
void audren_sdk_start(AudrenSdk *a);
void audren_sdk_stop(AudrenSdk *a);
// On the audio thread: one frame (GenerateCommand, then CommandListProcessor Setup / Process). The renderer's mix
// buffers afterwards (buffers x samples int32), and the device sink's inputs: the absolute buffer indices its
// command in this frame's command list names (sink_in[*sink_n]; 0 inputs: no device sink this frame).
const int32_t *audren_sdk_render(AudrenSdk *a, uint32_t *buffers, uint32_t *samples, int16_t sink_in[6], int *sink_n);
