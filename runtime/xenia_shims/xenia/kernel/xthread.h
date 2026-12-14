// Bakugan shim: replaces Xenia's kernel/xthread.h for the GPU module.
// Only the host-thread facilities used by gpu/ are provided; threads run as runtime
// "host guest threads" (own KPCR/stack/context) so they can call guest interrupt handlers.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "xenia/base/threading.h"
#include "xenia/xbox.h"

namespace xe {
namespace kernel {

class KernelState;

template <typename T>
class object_ref {
 public:
  object_ref() = default;
  explicit object_ref(T* value) : value_(value) {}
  T* get() const { return value_.get(); }
  T* operator->() const { return value_.get(); }
  T& operator*() const { return *value_; }
  explicit operator bool() const { return bool(value_); }
  void reset() { value_.reset(); }

 private:
  std::shared_ptr<T> value_;
};

class XThread {
 public:
  virtual ~XThread() = default;
  static XThread* GetCurrentThread();
  static bool IsInThread(XThread* other) { return GetCurrentThread() == other; }
  static bool IsInThread() { return GetCurrentThread() != nullptr; }
};

class XHostThread : public XThread {
 public:
  XHostThread(KernelState* kernel_state, uint32_t stack_size,
              uint32_t creation_flags, std::function<int()> host_fn,
              uint32_t guest_process = 0);
  ~XHostThread() override;

  // Pause/Resume of the GPU worker (only used by Xenia's save states) is a no-op.
  struct HostThreadControl {
    void Suspend() {}
    void Resume() {}
  };
  HostThreadControl* thread() { return &control_; }

  X_STATUS Create();
  void set_name(const std::string& name) { name_ = name; }
  void set_can_debugger_suspend(bool) {}
  X_STATUS Wait(uint32_t wait_reason, uint32_t processor_mode,
                uint32_t alertable, uint64_t* opt_timeout);

 private:
  struct State;
  std::shared_ptr<State> state_;
  HostThreadControl control_;
  std::function<int()> host_fn_;
  std::string name_ = "XHostThread";
};

}  // namespace kernel
}  // namespace xe
