#pragma once
#include "protocol.h"
#include "panel-audio.h"
namespace ds {
// Requires MinHook to be initialized. Creates and queues, but does not enable hooks.
bool InstallOverlay(Shared* state, panel::SoundSink sound=nullptr);
void RemoveOverlayHooks(); // Only before hooks are enabled / in an isolated test.
void DrawPanel(Shared* state); // Also exercised by the software-renderer smoke test.
}
