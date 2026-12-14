// Runtime <-> Xenia GPU glue: host threads for the kernel shims, the UI thread/window and the
// D3D12 graphics system instance.
#include "xe_glue.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "xenia/base/logging.h"
#include "xenia/base/cvar.h"

// Render target emulation path (xenia/gpu/d3d12/d3d12_render_target_cache.cc).
DECLARE_string(render_target_path_d3d12);
// Approximate alpha test (xenia/gpu/dxbc_shader_translator_om.cc).
DECLARE_bool(use_fuzzy_alpha_epsilon);
// CPU readback of render-to-texture results (xenia/gpu/command_processor.cc).
DECLARE_string(readback_resolve);
DECLARE_bool(readback_memexport);
// Shader microcode/translation dump directory (xenia/gpu/gpu_flags.cc).
DECLARE_path(dump_shaders);
#include "xenia/cpu/processor.h"
#include "xenia/emulator.h"
#include "xenia/gpu/command_processor.h"
#include "xenia/gpu/d3d12/d3d12_graphics_system.h"
#include "xenia/kernel/kernel_state.h"
#include "xenia/kernel/xthread.h"
#include "xenia/memory.h"
#include "xenia/ui/window.h"
#include "xenia/ui/window_listener.h"
#include "xenia/ui/windowed_app_context_win.h"

namespace rt
{
    // From the runtime (declared here to keep the runtime's headers out of Xenia code).
    void RunHostGuestThread(const char* name, std::function<void()> body);
    void LogFlush();
}

// ---------------------------------------------------------------------------------------------
// kernel shim: XThread / XHostThread
// ---------------------------------------------------------------------------------------------
namespace xe::kernel
{
    static thread_local XThread* t_currentXThread = nullptr;

    XThread* XThread::GetCurrentThread() { return t_currentXThread; }

    struct XHostThread::State
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool done = false;
    };

    XHostThread::XHostThread(KernelState*, uint32_t, uint32_t, std::function<int()> host_fn, uint32_t)
        : state_(std::make_shared<State>()), host_fn_(std::move(host_fn))
    {
    }

    XHostThread::~XHostThread() = default;

    X_STATUS XHostThread::Create()
    {
        auto state = state_;
        auto fn = host_fn_;
        XThread* self = this;
        rt::RunHostGuestThread(name_.c_str(), [state, fn, self]()
        {
            t_currentXThread = self;
            fn();
            t_currentXThread = nullptr;
            std::lock_guard lock(state->mutex);
            state->done = true;
            state->cv.notify_all();
        });
        return X_STATUS_SUCCESS;
    }

    X_STATUS XHostThread::Wait(uint32_t, uint32_t, uint32_t, uint64_t*)
    {
        std::unique_lock lock(state_->mutex);
        state_->cv.wait(lock, [&] { return state_->done; });
        return X_STATUS_SUCCESS;
    }
}

// ---------------------------------------------------------------------------------------------
// Graphics system + window
// ---------------------------------------------------------------------------------------------
namespace rt::xegpu
{
    using xe::X_STATUS;
    namespace
    {
        struct QuitOnClose : xe::ui::WindowListener
        {
            xe::ui::WindowedAppContext* context = nullptr;
            void OnClosing(xe::ui::UIEvent&) override
            {
                rt::LogFlush();
                context->QuitFromUIThread();
            }
        };

        std::unique_ptr<xe::ui::Win32WindowedAppContext> s_appContext;
        std::unique_ptr<xe::ui::Window> s_window;
        QuitOnClose s_quitListener;

        std::unique_ptr<xe::cpu::Processor> s_processor;
        std::unique_ptr<xe::Emulator> s_emulator;
        std::unique_ptr<xe::kernel::KernelState> s_kernelState;
        // Exposes the protected vblank entry point (the runtime paces vblanks itself).
        class GraphicsSystem : public xe::gpu::d3d12::D3D12GraphicsSystem
        {
        public:
            using xe::gpu::GraphicsSystem::MarkVblank;
        };
        std::unique_ptr<GraphicsSystem> s_graphics;
        std::atomic<bool> s_ready{ false };
    }

    bool Init(const char* title, uint32_t width, uint32_t height)
    {
        xe::InitializeLogging("bakugan_gpu");
        // Host render targets (RTV). The speckle noise once blamed on this path was the exact
        // alpha test (fixed by the fuzzy epsilon below); ROV is much slower and showed more
        // scrambled transition frames. BAKUGAN_RT_PATH=rtv|rov overrides.
        const char* rtPath = getenv("BAKUGAN_RT_PATH");
        cvars::render_target_path_d3d12 = rtPath ? rtPath : "rtv";
        // This title alpha-tests with exact comparisons; on the PC (NVIDIA especially) alpha values
        // land a hair off and pixels randomly pass/fail - the "noise" on arenas and cards (reported
        // for this title in xenia-canary/game-compatibility#320). BAKUGAN_EXACT_ALPHA=1 disables.
        cvars::use_fuzzy_alpha_epsilon = getenv("BAKUGAN_EXACT_ALPHA") == nullptr;
        // The title reads some render-to-texture results back on the CPU (battle loading built
        // textures from stale memory - rainbow garbage - without it; xenia-canary game-
        // compatibility#320). BAKUGAN_READBACK=fast|full|none overrides.
        const char* readback = getenv("BAKUGAN_READBACK");
        cvars::readback_resolve = readback ? readback : "fast";
        // Data written by memexport shaders read back on the CPU (BAKUGAN_MEMEXPORT_READBACK=1; slow).
        const char* memexport = getenv("BAKUGAN_MEMEXPORT_READBACK");
        cvars::readback_memexport = memexport && strcmp(memexport, "0") != 0;
        // BAKUGAN_DUMP_SHADERS=<dir>: writes every shader the title loads (original Xenos microcode
        // as found in the game's memory, plus its translation) to <dir>.
        if (const char* dumpShaders = getenv("BAKUGAN_DUMP_SHADERS"))
            cvars::dump_shaders = std::filesystem::path(dumpShaders);
        // The GPU log is written by a buffering thread; flush periodically so it survives the
        // process being terminated.
        std::thread([] {
            for (;;)
            {
                std::this_thread::sleep_for(std::chrono::seconds(2));
                xe::FlushLog();
            }
        }).detach();

        if (!xe::gpu::d3d12::D3D12GraphicsSystem::IsAvailable())
        {
            XELOGE("Direct3D 12 is not available");
            return false;
        }

        // UI thread: owns the app context (message loop) and the window.
        std::mutex mutex;
        std::condition_variable cv;
        bool opened = false, failed = false;
        std::string titleCopy = title;
        std::thread([&, titleCopy, width, height]()
        {
            auto context = std::make_unique<xe::ui::Win32WindowedAppContext>(GetModuleHandleW(nullptr), SW_SHOWNORMAL);
            if (!context->Initialize())
                context.reset();
            auto window = context ? xe::ui::Window::Create(*context, titleCopy, width, height) : nullptr;
            bool ok = window && window->Open();
            if (ok)
            {
                s_quitListener.context = context.get();
                window->AddListener(&s_quitListener);
                s_appContext = std::move(context);
                s_window = std::move(window);
            }
            {
                std::lock_guard lock(mutex);
                opened = ok;
                failed = !ok;
                cv.notify_all();
            }
            if (!ok)
                return;
            s_appContext->RunMainMessageLoop();
            // Window closed: end the process (the guest has no notion of being closed).
            XELOGI("Window closed - exiting");
            rt::LogFlush();
            ExitProcess(0);
        }).detach();
        {
            std::unique_lock lock(mutex);
            cv.wait(lock, [&] { return opened || failed; });
        }
        if (failed)
        {
            XELOGE("Could not open the game window");
            return false;
        }

        fprintf(stderr, "[gpu] window ok\n");
        s_processor = std::make_unique<xe::cpu::Processor>(XeMemory());
        s_emulator = std::make_unique<xe::Emulator>();
        s_kernelState = std::make_unique<xe::kernel::KernelState>(XeMemory(), s_processor.get(), s_emulator.get());
        s_graphics = std::make_unique<GraphicsSystem>();
        if (s_graphics->Setup(s_processor.get(), s_kernelState.get(), s_appContext.get(), true) != X_STATUS_SUCCESS)
        {
            XELOGE("D3D12 graphics system setup failed");
            return false;
        }
        fprintf(stderr, "[gpu] setup ok\n");
        s_appContext->CallInUIThreadSynchronous([]() { s_window->SetPresenter(s_graphics->presenter()); });
        s_ready = true;
        XELOGI("Xenia D3D12 graphics system ready");
        return true;
    }

    bool Ready() { return s_ready.load(); }

    void InitializeRingBuffer(uint32_t ptr, uint32_t sizeLog2) { s_graphics->InitializeRingBuffer(ptr, sizeLog2); }
    void EnableReadPointerWriteBack(uint32_t ptr, uint32_t blockSizeLog2) { s_graphics->EnableReadPointerWriteBack(ptr, blockSizeLog2); }
    void SetInterruptCallback(uint32_t callback, uint32_t userData) { s_graphics->SetInterruptCallback(callback, userData); }
    void UpdateWritePointer(uint32_t value) { s_graphics->command_processor()->UpdateWritePointer(value); }
    void MarkVblank() { s_graphics->MarkVblank(); }
    uint32_t PhysicalAddress(uint32_t virtualAddress) { return XeMemory()->GetPhysicalAddress(virtualAddress); }
}
