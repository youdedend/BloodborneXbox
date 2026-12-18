#pragma once

#include <cstddef>
#include <cstdint>

// Host audio output over XAudio2 on Xbox and SDL elsewhere. Returns 0
// when an output cannot be created, so the caller can pace the mixer.
int host_audio_open(unsigned freq, unsigned channels, bool is_float, unsigned frames_per_write);
// Queue one buffer (frames * channels samples). Blocks while more than a few
// buffers are queued so the guest mixer runs at real-time rate.
void host_audio_write(int handle, const void* data, unsigned frames);
void host_audio_set_gain(int handle, float gain);
// App-level gain applied on top of each guest output's own per-port gain.
void host_audio_set_master_gain(float gain);
// Waits for writes in progress on the handle, then destroys its stream.
void host_audio_close(int handle);
// Before SDL_Quit: stops every output (writes in progress finish first, later
// writes return at once) and shuts the audio subsystem down.
void host_audio_shutdown();
// Every output's device paused at once, nothing waited for: the game's sound
// stops while bbhost says why it has to end.
void host_audio_pause_all();
