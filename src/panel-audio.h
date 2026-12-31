#pragma once
#include <cstdint>
#include <span>

namespace ds::panel {
enum class Cue { Silence, Open, Close, Page, Enable, Disable, Tick, Apply, Alert };
using SoundSink = void (*)(Cue cue, int volume);
constexpr int SampleRate=24000;
constexpr int MaxSamples=SampleRate/2;

// Decode a short, fixed-format embedded cue without touching an audio device.
int Samples(Cue cue, int volume, std::span<int16_t> output);
void Post(Cue cue, int volume);
void WaitForSound(unsigned timeoutMs);
}
