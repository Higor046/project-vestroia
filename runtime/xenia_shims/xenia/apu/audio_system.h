// Bakugan shim: audio is handled by the runtime (runtime/audio, runtime/kernel/xma.cpp).
#pragma once

#include <string>

namespace xe {
namespace apu {

class AudioSystem {
 public:
  std::string name() const { return "Bakugan"; }
};

}  // namespace apu
}  // namespace xe
