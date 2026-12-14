// Bakugan: replacement for xenia/gpu/graphics_system.cc (Xenia, BSD license).
// Differences from upstream:
//  * no MMIO trapping of the GPU register window - the runtime polls CP_RB_WPTR instead
//    (the recompiled code accesses guest memory with instructions Xenia's MMIO decoder doesn't
//    know), and mirrors registers back before interrupts;
//  * vblank pacing is done by the runtime (kernel/video.cpp), not by a frame limiter thread;
//  * interrupts go to the runtime's dispatcher (rt::GpuDispatchInterrupt);
//  * fixed 1280x720 internal resolution (no xconfig).
#include "xenia/gpu/graphics_system.h"

#include "xenia/base/logging.h"
#include "xenia/base/math.h"
#include "xenia/base/threading.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/gpu_flags.h"
#include "xenia/ui/graphics_provider.h"
#include "xenia/ui/windowed_app_context.h"

#include "xe_glue.h"

DEFINE_uint32(custom_internal_display_resolution_x, 0,
              "Custom width. See internal_display_resolution. Range 1-1920.",
              "Video");
DEFINE_uint32(custom_internal_display_resolution_y, 0,
              "Custom height. See internal_display_resolution. Range 1-1080.\n",
              "Video");
DEFINE_bool(store_shaders, true, "Store shaders persistently.", "GPU.Debug");

namespace xe {
namespace gpu {

#if XE_PLATFORM_WIN32
extern "C" {
__declspec(dllexport) uint32_t NvOptimusEnablement = 0x00000001;
__declspec(dllexport) uint32_t AmdPowerXpressRequestHighPerformance = 1;
}
#endif

GraphicsSystem::GraphicsSystem() : frame_limiter_worker_running_(false) {
  register_file_ = reinterpret_cast<RegisterFile*>(memory::AllocFixed(
      nullptr, sizeof(RegisterFile), memory::AllocationType::kReserveCommit,
      memory::PageAccess::kReadWrite));
}

GraphicsSystem::~GraphicsSystem() = default;

X_STATUS GraphicsSystem::Setup(cpu::Processor* processor,
                               kernel::KernelState* kernel_state,
                               ui::WindowedAppContext* app_context,
                               bool with_presentation) {
  memory_ = processor->memory();
  processor_ = processor;
  kernel_state_ = kernel_state;
  app_context_ = app_context;

  scaled_aspect_x_ = 16;
  scaled_aspect_y_ = 9;

  if (with_presentation && provider_) {
    auto create = [this]() {
      presenter_ = provider_->CreatePresenter(
          [this](bool is_responsible, bool statically_from_ui_thread) {
            OnHostGpuLossFromAnyThread(is_responsible);
          });
    };
    if (app_context_) {
      app_context_->CallInUIThreadSynchronous(create);
    } else {
      create();
    }
  }

  command_processor_ = CreateCommandProcessor();
  if (!command_processor_->Initialize()) {
    XELOGE("Unable to initialize command processor");
    return X_STATUS_UNSUCCESSFUL;
  }
  return X_STATUS_SUCCESS;
}

void GraphicsSystem::Shutdown() {
  if (command_processor_) {
    command_processor_->Shutdown();
    command_processor_.reset();
  }
  if (presenter_) {
    if (app_context_) {
      app_context_->CallInUIThreadSynchronous([this]() { presenter_.reset(); });
    }
    presenter_.reset();
  }
  provider_.reset();
}

void GraphicsSystem::OnHostGpuLossFromAnyThread(bool is_responsible) {
  if (host_gpu_loss_reported_.test_and_set(std::memory_order_relaxed)) {
    return;
  }
  xe::FatalError("Graphics device lost (probably due to an internal error)");
}

uint32_t GraphicsSystem::ReadRegisterThunk(void* ppc_context,
                                           GraphicsSystem* gs, uint32_t addr) {
  return gs->ReadRegister(addr);
}

void GraphicsSystem::WriteRegisterThunk(void* ppc_context, GraphicsSystem* gs,
                                        uint32_t addr, uint32_t value) {
  gs->WriteRegister(addr, value);
}

uint32_t GraphicsSystem::ReadRegister(uint32_t addr) {
  uint32_t r = (addr & 0xFFFF) / 4;
  switch (r) {
    case 0x0F00:  // RB_EDRAM_TIMING
      return 0x08100748;
    case 0x0F01:  // RB_BC_CONTROL
      return 0x0000200E;
    case 0x0F2D:  // RB_HSIO_INTERFACE_ALIGNER_VALUE
      return 0x00BBBBBB;
    case 0x1951:  // interrupt status
      return 1;   // vblank
    case 0x1961:  // AVIVO_D1MODE_VIEWPORT_SIZE
      return 0x050002D0;
    default:
      break;
  }
  if (r >= RegisterFile::kRegisterCount) {
    return 0;
  }
  return register_file()->values[r];
}

void GraphicsSystem::WriteRegister(uint32_t addr, uint32_t value) {
  uint32_t r = (addr & 0xFFFF) / 4;
  if (r == 0x01C5) {  // CP_RB_WPTR
    command_processor_->UpdateWritePointer(value);
  }
  if (r < RegisterFile::kRegisterCount) {
    register_file()->values[r] = value;
  }
}

void GraphicsSystem::InitializeRingBuffer(uint32_t ptr, uint32_t size_log2) {
  command_processor_->InitializeRingBuffer(ptr, size_log2);
}

void GraphicsSystem::EnableReadPointerWriteBack(uint32_t ptr,
                                                uint32_t block_size_log2) {
  command_processor_->EnableReadPointerWriteBack(ptr, block_size_log2);
}

void GraphicsSystem::SetInterruptCallback(uint32_t callback,
                                          uint32_t user_data) {
  interrupt_callback_ = callback;
  interrupt_callback_data_ = user_data;
}

void GraphicsSystem::DispatchInterruptCallback(uint32_t source, uint32_t cpu) {
  if (!interrupt_callback_) {
    return;
  }
  rt::GpuMirrorRegisters(register_file()->values, RegisterFile::kRegisterCount);
  rt::GpuDispatchInterrupt(interrupt_callback_, interrupt_callback_data_,
                           source, cpu);
}

void GraphicsSystem::MarkVblank() {
  command_processor_->increment_counter();
  register_file()->values[XE_GPU_REG_D1MODE_V_COUNTER] += GetResolution().second;
  DispatchInterruptCallback(0, 2);
}

void GraphicsSystem::ClearCaches() {
  command_processor_->CallInThread(
      [&]() { command_processor_->ClearCaches(); });
}

void GraphicsSystem::InitializeShaderStorage(
    const std::filesystem::path& cache_root, uint32_t title_id, bool blocking,
    std::function<void()> completion_callback) {
  if (!cvars::store_shaders) {
    if (completion_callback) {
      completion_callback();
    }
    return;
  }
  xe::threading::Fence fence;
  command_processor_->CallInThread(
      [this, cache_root, title_id, &fence,
       completion_callback = std::move(completion_callback)]() mutable {
        command_processor_->InitializeShaderStorage(
            cache_root, title_id, true, std::move(completion_callback));
        fence.Signal();
      });
  fence.Wait();  // always wait: the fence lives on this stack frame
}

void GraphicsSystem::RequestFrameTrace() {}
void GraphicsSystem::BeginTracing() {}
void GraphicsSystem::EndTracing() { command_processor_->EndTracing(); }

void GraphicsSystem::Pause() {
  paused_ = true;
  command_processor_->Pause();
}

void GraphicsSystem::Resume() {
  paused_ = false;
  command_processor_->Resume();
}

bool GraphicsSystem::Save(ByteStream* stream) { return false; }
bool GraphicsSystem::Restore(ByteStream* stream) { return false; }

std::pair<uint32_t, uint32_t> GraphicsSystem::GetResolution() const {
  if (cvars::custom_internal_display_resolution_x != 0 &&
      cvars::custom_internal_display_resolution_y != 0) {
    return {cvars::custom_internal_display_resolution_x,
            cvars::custom_internal_display_resolution_y};
  }
  return {1280, 720};
}

}  // namespace gpu
}  // namespace xe
