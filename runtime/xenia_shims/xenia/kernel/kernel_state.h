// Bakugan shim: replaces Xenia's kernel/kernel_state.h for the GPU module.
#pragma once

#include <cstdint>

#include "xenia/kernel/xthread.h"
#include "xenia/xbox.h"

namespace xe {
class Memory;
class Emulator;
namespace cpu {
class Processor;
}

namespace kernel {

class KernelState {
 public:
  KernelState(Memory* memory, cpu::Processor* processor, Emulator* emulator)
      : memory_(memory), processor_(processor), emulator_(emulator) {}

  Memory* memory() const { return memory_; }
  cpu::Processor* processor() const { return processor_; }
  Emulator* emulator() const { return emulator_; }
  uint32_t GetIdleProcess() const { return 0; }
  bool is_title_open() const { return true; }

 private:
  Memory* memory_;
  cpu::Processor* processor_;
  Emulator* emulator_;
};

}  // namespace kernel
}  // namespace xe
