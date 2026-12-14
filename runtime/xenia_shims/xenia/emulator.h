// Bakugan shim: replaces Xenia's emulator.h for the GPU module.
#pragma once

#include "xenia/apu/audio_system.h"

namespace xe {

class Emulator {
 public:
  apu::AudioSystem* audio_system() const { return nullptr; }
};

}  // namespace xe
