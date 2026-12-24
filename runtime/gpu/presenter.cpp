// Native presenter: Win32 window + D3D12 flip swap chain. Each VdSwap shows the title's front
// buffer: the GPU texture of its last resolve (renderer.cpp), or memory untiled on the CPU. The
// 1280x720 frame lands in s_frame and is scaled to the window / monitor size (swap chain = client
// size) by postfx.cpp: bilinear or FSR 1, letterboxed to 16:9.
#include "gpu.h"
#include "../common.h"
#include "achievement_toast.h"
#include "subtitle_overlay.h"
#include "pause_menu.h"
#include "../input/kbm.h"
#include "postfx.h"
#include "vestroia.h"
#include "hd_textures.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#include <dwmapi.h>
#pragma comment(lib, "dwmapi.lib")
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <imgui.h>
#include <imgui_impl_dx12.h>
#include <imgui_impl_win32.h>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

using Microsoft::WRL::ComPtr;

namespace rt
{
    void LogFlush();
}

namespace rt::gpu::detail
{
    namespace
    {
        constexpr UINT kBufferCount = 3; // 3: the 60 fps in-between frames never wait for a buffer still on screen
        HWND s_hwnd = nullptr;
        uint32_t s_width = 1280, s_height = 720;   // the game's frame
        uint32_t s_outW = 1280, s_outH = 720;      // swap chain (window client area)
        std::atomic<uint32_t> s_pendingW{ 0 }, s_pendingH{ 0 }; // WM_SIZE (window thread)
        // The game's frame (s_width x s_height): COPY_DEST between frames, kept for the pause menu.
        ComPtr<ID3D12Resource> s_frame;
        uint32_t s_frameW = 1280, s_frameH = 720;  // part of s_frame holding the current picture
        uint32_t s_frameCapW = 1280, s_frameCapH = 720; // size of s_frame (larger with internal resolution > 1x)
        std::atomic<int> s_scaler{ 1 }, s_sharpness{ 60 };
        // 60 fps (renderer.cpp InterpolatedFrame): the pictures of a game frame - the in-between one(s) and the real
        // one - are copied into queue slots and presented by the pacing thread, each at its due time. Two sets of
        // slots: the next game frame fills the other set while this one may still be waiting to be shown.
        // s_presentMutex serializes the presenter's command list / swap chain between the GPU thread and the
        // pacing thread.
        std::mutex s_presentMutex;
        std::condition_variable s_pacingCv;
        constexpr uint32_t kQueueSets = 2, kQueueSlots = 4; // per set: up to 3 in-between pictures + the real one
        struct QueuedFrame
        {
            ComPtr<ID3D12Resource> texture; // COPY_DEST between uses
            uint32_t w = 0, h = 0;
            LARGE_INTEGER due = {};
            bool pending = false;
            char kind = 'R';    // present dump: R real, P in-between
            uint64_t order = 0; // presentation order
        };
        QueuedFrame s_queued[kQueueSets][kQueueSlots];
        uint32_t s_queueSet = 0; // the set the next game frame fills
        uint64_t s_queueOrder = 0;
        uint64_t s_presents = 0;                     // for the presents-per-second log
        // Frame rate overlay (F3 / menu): game frames (VdSwap) and presented frames per second.
        std::atomic<bool> s_showFps{ false };
        uint64_t s_gameFrames = 0;
        double s_fpsGame = 0, s_fpsScreen = 0;
        // GPU timestamps: 0 = renderer frame start, 1 = before scaling, 2 = after scaling.
        ComPtr<ID3D12QueryHeap> s_queryHeap;
        ComPtr<ID3D12Resource> s_queryReadback;
        uint64_t s_timestampFrequency = 0;
        bool s_frameStartStamped = false;
        ComPtr<ID3D12Device> s_device;
        ComPtr<ID3D12CommandQueue> s_queue;
        ComPtr<IDXGISwapChain3> s_swapChain;
        ComPtr<ID3D12CommandAllocator> s_allocator;
        ComPtr<ID3D12GraphicsCommandList> s_list;
        ComPtr<ID3D12Resource> s_backBuffers[kBufferCount];
        ComPtr<ID3D12Resource> s_upload;
        uint8_t* s_uploadMapped = nullptr;
        UINT s_uploadPitch = 0;
        ComPtr<ID3D12Fence> s_fence;
        uint64_t s_fenceValue = 0;
        HANDLE s_fenceEvent = nullptr;

        // Player settings next to the executable (settings.ini: [display] fullscreen, vsync, window_scale).
        std::wstring SettingsPath() { return vestroia::SettingsPath().wstring(); }
        std::atomic<bool> s_vsync{ false };

        // In-game menu (pause_menu.cpp): ImGui on the presenter's swap chain. The window thread
        // feeds it messages and the GPU thread builds/draws frames, so both hold s_imguiMutex.
        std::recursive_mutex s_imguiMutex; // recursive: letting go of the mouse sends the window another message at once
        bool s_imguiReady = false;
        ComPtr<ID3D12DescriptorHeap> s_rtvHeap, s_srvHeap;
        UINT s_rtvIncrement = 0, s_srvIncrement = 0, s_srvNext = 0;
        constexpr UINT kSrvCount = 64;
        std::vector<UINT> s_srvFree;
        constexpr UINT WM_APP_FULLSCREEN = WM_APP + 1; // wParam = on (from other threads)

        // Borderless fullscreen on the window's monitor (Alt+Enter / F11): the swap chain follows the
        // window (WM_SIZE), so fullscreen renders at the monitor's resolution.
        bool s_fullscreen = false;
        RECT s_windowedRect = {};
        void SetFullscreen(HWND hwnd, bool on, bool remember)
        {
            if (on == s_fullscreen)
                return;
            s_fullscreen = on;
            if (on)
            {
                GetWindowRect(hwnd, &s_windowedRect);
                MONITORINFO mi = { sizeof(mi) };
                GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi);
                SetWindowLongPtrW(hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
                SetWindowPos(hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                             mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
            }
            else
            {
                SetWindowLongPtrW(hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | WS_VISIBLE);
                SetWindowPos(hwnd, HWND_NOTOPMOST, s_windowedRect.left, s_windowedRect.top, s_windowedRect.right - s_windowedRect.left,
                             s_windowedRect.bottom - s_windowedRect.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER);
            }
            if (remember)
                WritePrivateProfileStringW(L"display", L"fullscreen", on ? L"1" : L"0", SettingsPath().c_str());
            LOGI("Display: %s", on ? "fullscreen (borderless)" : "windowed");
        }

        LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
        {
            if (vestroia::keys::CaptureMessage(msg, wp, lp)) // "press the new key"
                return 0;
            if (menu::IsOpen())
            {
                std::lock_guard lock(s_imguiMutex);
                if (s_imguiReady && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp))
                    return 1;
            }
            if (int64_t result = 0; kbm::WindowMessage(hwnd, msg, wp, lp, result))
                return LRESULT(result);
            switch (msg)
            {
            case WM_CLOSE:
                LOGI("Window closed (WM_CLOSE) - exiting");
                LogFlush();
                ExitProcess(0);
            case WM_SYSKEYDOWN:
                if (wp == VK_RETURN && (lp & (1 << 29)) && !(lp & (1 << 30)))
                {
                    SetFullscreen(hwnd, !s_fullscreen, true);
                    return 0;
                }
                break;
            case WM_SYSCHAR:
                if (wp == VK_RETURN)
                    return 0; // no beep on Alt+Enter
                break;
            case WM_APP_FULLSCREEN:
                SetFullscreen(hwnd, wp != 0, true);
                return 0;
            case WM_SIZE:
                if (wp != SIZE_MINIMIZED && LOWORD(lp) > 0 && HIWORD(lp) > 0)
                {
                    s_pendingW = LOWORD(lp);
                    s_pendingH = HIWORD(lp);
                }
                break;
            case WM_KEYDOWN:
                if (lp & (1 << 30))
                    break; // auto-repeat
                if (wp == VK_F11)
                {
                    SetFullscreen(hwnd, !s_fullscreen, true);
                    return 0;
                }
                if (wp == VK_F12)
                {
                    // Players mark the moment a problem happens; reports point to these lines.
                    menu::MarkProblem();
                    FlashWindow(hwnd, FALSE);
                    return 0;
                }
                if (wp == VK_F3)
                {
                    bool on = !s_showFps;
                    s_showFps = on;
                    WritePrivateProfileStringW(L"graphics", L"fps_counter", on ? L"1" : L"0", SettingsPath().c_str());
                    return 0;
                }
                if (wp == VK_ESCAPE || wp == VK_F1)
                {
                    menu::RequestToggle(); // opens on the next frame / closes the menu
                    return 0;
                }
                break;
            case WM_SETCURSOR:
                if (s_fullscreen && LOWORD(lp) == HTCLIENT && !menu::IsOpen())
                {
                    SetCursor(nullptr);
                    return TRUE;
                }
                break;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        // GPU hang diagnostics: BAKUGAN_DRED=1 turns on D3D12 DRED (auto-breadcrumbs + page fault
        // data); when the device is removed, ReportDeviceRemoved() logs the reason, the last GPU
        // operations and, for a page fault, the allocations at the faulting address.
        const char* BreadcrumbOpName(D3D12_AUTO_BREADCRUMB_OP op)
        {
            switch (op)
            {
            case D3D12_AUTO_BREADCRUMB_OP_SETMARKER: return "SetMarker";
            case D3D12_AUTO_BREADCRUMB_OP_BEGINEVENT: return "BeginEvent";
            case D3D12_AUTO_BREADCRUMB_OP_ENDEVENT: return "EndEvent";
            case D3D12_AUTO_BREADCRUMB_OP_DRAWINSTANCED: return "DrawInstanced";
            case D3D12_AUTO_BREADCRUMB_OP_DRAWINDEXEDINSTANCED: return "DrawIndexedInstanced";
            case D3D12_AUTO_BREADCRUMB_OP_EXECUTEINDIRECT: return "ExecuteIndirect";
            case D3D12_AUTO_BREADCRUMB_OP_DISPATCH: return "Dispatch";
            case D3D12_AUTO_BREADCRUMB_OP_COPYBUFFERREGION: return "CopyBufferRegion";
            case D3D12_AUTO_BREADCRUMB_OP_COPYTEXTUREREGION: return "CopyTextureRegion";
            case D3D12_AUTO_BREADCRUMB_OP_COPYRESOURCE: return "CopyResource";
            case D3D12_AUTO_BREADCRUMB_OP_COPYTILES: return "CopyTiles";
            case D3D12_AUTO_BREADCRUMB_OP_RESOLVESUBRESOURCE: return "ResolveSubresource";
            case D3D12_AUTO_BREADCRUMB_OP_CLEARRENDERTARGETVIEW: return "ClearRenderTargetView";
            case D3D12_AUTO_BREADCRUMB_OP_CLEARUNORDEREDACCESSVIEW: return "ClearUnorderedAccessView";
            case D3D12_AUTO_BREADCRUMB_OP_CLEARDEPTHSTENCILVIEW: return "ClearDepthStencilView";
            case D3D12_AUTO_BREADCRUMB_OP_RESOURCEBARRIER: return "ResourceBarrier";
            case D3D12_AUTO_BREADCRUMB_OP_EXECUTEBUNDLE: return "ExecuteBundle";
            case D3D12_AUTO_BREADCRUMB_OP_PRESENT: return "Present";
            case D3D12_AUTO_BREADCRUMB_OP_RESOLVEQUERYDATA: return "ResolveQueryData";
            default: return nullptr;
            }
        }

        void EnableDred()
        {
            if (!getenv("BAKUGAN_DRED"))
                return;
            ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dred))))
            {
                dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
                LOGI("[gpu] DRED on (auto-breadcrumbs, page faults)");
            }
            else
                LOGW("[gpu] DRED not available");
        }

        void ReportDeviceRemoved(const char* where)
        {
            static std::atomic<bool> reported{ false };
            if (!s_device || reported.exchange(true))
                return;
            HRESULT reason = s_device->GetDeviceRemovedReason();
            LOGE("[gpu] device removed (%s): reason %08X", where, unsigned(reason));
            ComPtr<ID3D12DeviceRemovedExtendedData> dred;
            if (FAILED(s_device.As(&dred)))
            {
                LOGW("[gpu] no DRED data (run with BAKUGAN_DRED=1)");
                rt::LogFlush();
                return;
            }
            D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT crumbs = {};
            if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&crumbs)))
            {
                int nodes = 0;
                for (const D3D12_AUTO_BREADCRUMB_NODE* n = crumbs.pHeadAutoBreadcrumbNode; n && nodes < 16; n = n->pNext, nodes++)
                {
                    uint32_t done = n->pLastBreadcrumbValue ? *n->pLastBreadcrumbValue : 0;
                    LOGE("[gpu] DRED list %d: %u ops, %u completed%s", nodes, n->BreadcrumbCount, done,
                         done < n->BreadcrumbCount ? " <- unfinished" : "");
                    if (done >= n->BreadcrumbCount)
                        continue;
                    // Totals by op kind, then the ops around the first unfinished one.
                    uint32_t counts[64] = {};
                    for (uint32_t i = 0; i < n->BreadcrumbCount; i++)
                        if (unsigned(n->pCommandHistory[i]) < 64)
                            counts[n->pCommandHistory[i]]++;
                    std::string totals;
                    for (int k = 0; k < 64; k++)
                        if (counts[k])
                        {
                            const char* name = BreadcrumbOpName(D3D12_AUTO_BREADCRUMB_OP(k));
                            totals += (name ? std::string(name) : "op" + std::to_string(k)) + " " + std::to_string(counts[k]) + ", ";
                        }
                    LOGE("[gpu] DRED   ops: %s", totals.c_str());
                    uint32_t from = done > 12 ? done - 12 : 0, to = std::min(n->BreadcrumbCount, done + 6);
                    for (uint32_t i = from; i < to; i++)
                    {
                        const char* name = BreadcrumbOpName(n->pCommandHistory[i]);
                        LOGE("[gpu] DRED   #%u %s%s", i, name ? name : ("op" + std::to_string(int(n->pCommandHistory[i]))).c_str(),
                             i == done ? "   <== first not completed" : "");
                    }
                }
            }
            D3D12_DRED_PAGE_FAULT_OUTPUT fault = {};
            if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&fault)) && fault.PageFaultVA)
            {
                LOGE("[gpu] DRED page fault at GPU VA %016llX", (unsigned long long)fault.PageFaultVA);
                int k = 0;
                for (const D3D12_DRED_ALLOCATION_NODE* a = fault.pHeadExistingAllocationNode; a && k < 16; a = a->pNext, k++)
                    LOGE("[gpu] DRED   existing allocation: type %d name %s", int(a->AllocationType), a->ObjectNameA ? a->ObjectNameA : "-");
                k = 0;
                for (const D3D12_DRED_ALLOCATION_NODE* a = fault.pHeadRecentFreedAllocationNode; a && k < 16; a = a->pNext, k++)
                    LOGE("[gpu] DRED   recently freed allocation: type %d name %s", int(a->AllocationType), a->ObjectNameA ? a->ObjectNameA : "-");
            }
            else
                LOGE("[gpu] DRED: no page fault recorded (a hang/timeout, not a bad address)");
            rt::LogFlush();
        }

        void CreateBackBufferViews()
        {
            for (UINT i = 0; i < kBufferCount; i++)
            {
                D3D12_CPU_DESCRIPTOR_HANDLE h = s_rtvHeap->GetCPUDescriptorHandleForHeapStart();
                h.ptr += SIZE_T(i) * s_rtvIncrement;
                s_device->CreateRenderTargetView(s_backBuffers[i].Get(), nullptr, h);
            }
        }

        void PresentStats(LARGE_INTEGER t0, LARGE_INTEGER t1);
        bool s_statsPending = false;
        LARGE_INTEGER s_statsT0 = {}, s_statsT1 = {};

        // Waits for the presenter's last submission (frames are presented without waiting for the GPU),
        // then logs that frame's statistics.
        void WaitPresented()
        {
            if (s_fence && s_fence->GetCompletedValue() < s_fenceValue)
            {
                s_fence->SetEventOnCompletion(s_fenceValue, s_fenceEvent);
                WaitForSingleObject(s_fenceEvent, INFINITE);
            }
            if (s_statsPending)
            {
                s_statsPending = false;
                PresentStats(s_statsT0, s_statsT1);
            }
        }

        // Internal resolution above 1x: the game's frame is larger than s_width x s_height. s_frame (and
        // the queue slots, recreated on demand) follow the frame size. Called with s_presentMutex held, no list open.
        void EnsureFrameSize(uint32_t width, uint32_t height)
        {
            uint32_t w = std::max(width, s_width), h = std::max(height, s_height);
            if (!s_frame || (w == s_frameCapW && h == s_frameCapH))
                return;
            // Work queued so far (renderer copies, earlier presents) may still use the old textures.
            s_queue->Signal(s_fence.Get(), ++s_fenceValue);
            WaitPresented();
            D3D12_RESOURCE_DESC rd = s_frame->GetDesc();
            rd.Width = w;
            rd.Height = h;
            D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
            ComPtr<ID3D12Resource> frame;
            if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&frame))))
            {
                LOGE("[gpu] game frame %ux%u could not be created", w, h);
                return;
            }
            s_frame = frame;
            for (auto& set : s_queued)
                for (QueuedFrame& q : set)
                    q.texture.Reset(); // recreated at the new size (nothing pending: shown before)
            s_frameCapW = w;
            s_frameCapH = h;
            LOGI("[gpu] game frame now %ux%u", w, h);
        }

        // GPU thread, between frames (after WaitPresented nothing uses the back buffers): follow the
        // window size. Without the post-processing pipelines the swap chain keeps the frame size (plain
        // copy, stretched by DXGI).
        void ApplyResize()
        {
            uint32_t w = s_pendingW.exchange(0), h = s_pendingH.exchange(0);
            if (!w || !h || !postfx::Ready() || (w == s_outW && h == s_outH))
                return;
            WaitPresented();
            for (auto& b : s_backBuffers)
                b.Reset();
            HRESULT hr = s_swapChain->ResizeBuffers(kBufferCount, w, h, DXGI_FORMAT_UNKNOWN, 0);
            if (FAILED(hr))
                LOGW("[gpu] swap chain resize to %ux%u failed (%08X)", w, h, unsigned(hr));
            else
            {
                s_outW = w;
                s_outH = h;
            }
            for (UINT i = 0; i < kBufferCount; i++)
                s_swapChain->GetBuffer(i, IID_PPV_ARGS(&s_backBuffers[i]));
            CreateBackBufferViews();
            LOGI("[gpu] output %ux%u", s_outW, s_outH);
        }

        bool CreateDeviceObjects()
        {
            ComPtr<IDXGIFactory4> factory;
            if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
                return false;
            EnableDred();
            // Diagnostics: BAKUGAN_D3D12_DEBUG=1 turns on the D3D12 debug layer (Windows "Graphics Tools") and sends
            // its warnings and errors to the log (slow; for tests only).
            static const bool debugLayer = getenv("BAKUGAN_D3D12_DEBUG") != nullptr;
            if (debugLayer)
            {
                ComPtr<ID3D12Debug> debug;
                if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))))
                    debug->EnableDebugLayer();
                else
                    LOGW("[gpu] D3D12 debug layer not available");
            }
            if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&s_device))))
                return false;
            if (debugLayer)
            {
                ComPtr<ID3D12InfoQueue1> iq;
                DWORD cookie = 0;
                if (SUCCEEDED(s_device->QueryInterface(IID_PPV_ARGS(&iq))))
                    iq->RegisterMessageCallback(
                        [](D3D12_MESSAGE_CATEGORY, D3D12_MESSAGE_SEVERITY severity, D3D12_MESSAGE_ID id, LPCSTR text, void*) {
                            // Errors and warnings capped separately (a flood of warnings must not hide a later error);
                            // the clear value warnings (820/821: slower clears, harmless) are left out.
                            static std::atomic<int> errors{ 0 }, warnings{ 0 };
                            if (id == D3D12_MESSAGE_ID_CLEARRENDERTARGETVIEW_MISMATCHINGCLEARVALUE ||
                                id == D3D12_MESSAGE_ID_CLEARDEPTHSTENCILVIEW_MISMATCHINGCLEARVALUE)
                                return;
                            if (severity <= D3D12_MESSAGE_SEVERITY_ERROR ? errors++ < 200 : severity <= D3D12_MESSAGE_SEVERITY_WARNING && warnings++ < 100)
                                LOGW("[d3d12] %s %d: %s", severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "error" : "warning", int(id), text);
                        },
                        D3D12_MESSAGE_CALLBACK_FLAG_NONE, nullptr, &cookie);
                else
                    LOGW("[gpu] D3D12 debug layer: no message callback (ID3D12InfoQueue1)");
            }
            D3D12_COMMAND_QUEUE_DESC qd = {};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (FAILED(s_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&s_queue))))
                return false;

            RECT client = {};
            GetClientRect(s_hwnd, &client);
            s_outW = std::max<uint32_t>(uint32_t(client.right - client.left), 1);
            s_outH = std::max<uint32_t>(uint32_t(client.bottom - client.top), 1);
            DXGI_SWAP_CHAIN_DESC1 sd = {};
            sd.Width = s_outW;
            sd.Height = s_outH;
            sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.SampleDesc.Count = 1;
            sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            sd.BufferCount = kBufferCount;
            sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            sd.Scaling = DXGI_SCALING_STRETCH;
            ComPtr<IDXGISwapChain1> sc1;
            if (FAILED(factory->CreateSwapChainForHwnd(s_queue.Get(), s_hwnd, &sd, nullptr, nullptr, &sc1)))
                return false;
            factory->MakeWindowAssociation(s_hwnd, DXGI_MWA_NO_ALT_ENTER);
            sc1.As(&s_swapChain);
            for (UINT i = 0; i < kBufferCount; i++)
                s_swapChain->GetBuffer(i, IID_PPV_ARGS(&s_backBuffers[i]));

            D3D12_DESCRIPTOR_HEAP_DESC hd = {};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = kBufferCount;
            if (FAILED(s_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_rtvHeap))))
                return false;
            s_rtvIncrement = s_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            CreateBackBufferViews();

            s_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_allocator));
            s_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_allocator.Get(), nullptr, IID_PPV_ARGS(&s_list));
            s_list->Close();
            s_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s_fence));
            s_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

            {
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
                D3D12_RESOURCE_DESC rd = {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = s_width;
                rd.Height = s_height;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                rd.SampleDesc.Count = 1;
                if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s_frame))))
                    return false;
            }
            {
                D3D12_QUERY_HEAP_DESC qd2 = {};
                qd2.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
                qd2.Count = 4;
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_READBACK };
                D3D12_RESOURCE_DESC rd = {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = 4 * sizeof(uint64_t);
                rd.Height = 1;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(s_device->CreateQueryHeap(&qd2, IID_PPV_ARGS(&s_queryHeap))) || FAILED(s_queue->GetTimestampFrequency(&s_timestampFrequency)) ||
                    FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s_queryReadback))))
                {
                    s_queryHeap.Reset();
                    LOGW("[gpu] GPU timestamps not available");
                }
            }

            s_uploadPitch = (s_width * 4 + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
            D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_UPLOAD };
            D3D12_RESOURCE_DESC rd = {};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = UINT64(s_uploadPitch) * s_height;
            rd.Height = 1;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&s_upload))))
                return false;
            s_upload->Map(0, nullptr, reinterpret_cast<void**>(&s_uploadMapped));
            return true;
        }

        // Xenos Tiled2D address (xenia/gpu/texture_address.h), in bytes.
        uint32_t Tiled2D(uint32_t x, uint32_t y, uint32_t pitchAligned, uint32_t bppLog2)
        {
            uint32_t outer = (((y >> 5) * (pitchAligned >> 5)) + (x >> 5)) << 6;
            uint32_t inner = (((y >> 1) & 7) << 3) | (x & 7);
            uint32_t oib = (outer | inner) << bppLog2;
            uint32_t bank = (y >> 4) & 1;
            uint32_t pipe = ((x >> 3) & 3) ^ (((y >> 3) & 1) << 1);
            uint32_t yLsb = y & 1;
            return (yLsb << 4) | (pipe << 6) | (bank << 11) | (oib & 0xF) | (((oib >> 4) & 1) << 5) |
                   (((oib >> 5) & 7) << 8) | ((oib >> 8) << 12);
        }
    }

    bool PresenterInit(const char* title, uint32_t width, uint32_t height)
    {
        s_width = width;
        s_height = height;
        std::mutex mutex;
        std::condition_variable cv;
        int state = 0; // 1 ok, -1 failed
        std::string titleCopy = title;
        std::thread([&, titleCopy]() {
            WNDCLASSEXW wc = { sizeof(wc) };
            wc.lpfnWndProc = WndProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.lpszClassName = L"BakuganNative";
            RegisterClassExW(&wc);
            // Windowed size from settings.ini window_scale (the 1280x720 swap chain is stretched),
            // kept inside the work area.
            vestroia::Settings settings = vestroia::LoadSettings();
            s_vsync = settings.vsync;
            RECT work;
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
            float scale = std::clamp(settings.windowScale, 0.5f, 4.0f);
            float fit = std::min(float(work.right - work.left) * 0.95f / (s_width * scale), float(work.bottom - work.top) * 0.92f / (s_height * scale));
            if (fit < 1.0f)
                scale *= fit;
            RECT rc = { 0, 0, LONG(s_width * scale), LONG(s_height * scale) };
            AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
            LOGI("Display options: window %ldx%ld (scale %.2f), fullscreen %s, vsync %s", rc.right - rc.left, rc.bottom - rc.top, scale,
                 settings.fullscreen ? "on" : "off", settings.vsync ? "on" : "off");
            std::wstring wtitle(titleCopy.begin(), titleCopy.end());
            // BAKUGAN_TEST_BACKGROUND (unattended test runs): the window opens behind the others, without the focus.
            const bool background = getenv("BAKUGAN_TEST_BACKGROUND") != nullptr;
            s_hwnd = CreateWindowExW(0, wc.lpszClassName, wtitle.c_str(), WS_OVERLAPPEDWINDOW | (background ? 0 : WS_VISIBLE),
                                     CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                                     nullptr, nullptr, wc.hInstance, nullptr);
            if (s_hwnd && background)
            {
                ShowWindow(s_hwnd, SW_SHOWNOACTIVATE);
                SetWindowPos(s_hwnd, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            }
            bool ok = s_hwnd && CreateDeviceObjects();
            if (ok)
                kbm::AttachWindow(s_hwnd);
            s_scaler = settings.upscaler;
            s_sharpness = settings.sharpness;
            RendererSetAnisotropy(settings.anisotropy);
            RendererSetAntiAliasing(settings.aa);
            RendererSetRenderScale(settings.renderScale);
            RendererSetFpsTarget(settings.fpsTarget);
            hd::SetEnabled(settings.hdTextures);
            s_showFps = settings.fpsCounter;
            if (ok && !postfx::Init(s_device.Get()))
            {
                // No scaling pipelines: plain copy into a frame-sized swap chain (DXGI stretches it).
                for (auto& b : s_backBuffers)
                    b.Reset();
                s_swapChain->ResizeBuffers(kBufferCount, s_width, s_height, DXGI_FORMAT_UNKNOWN, 0);
                s_outW = s_width;
                s_outH = s_height;
                for (UINT i = 0; i < kBufferCount; i++)
                    s_swapChain->GetBuffer(i, IID_PPV_ARGS(&s_backBuffers[i]));
                CreateBackBufferViews();
            }
            if (ok)
                LOGI("Video options: output %ux%u, scaler %s, sharpness %d%%", s_outW, s_outH, settings.upscaler == 1 ? "FSR 1" : "bilinear",
                     settings.sharpness);
            if (ok && settings.fullscreen)
                SetFullscreen(s_hwnd, true, false);
            {
                std::lock_guard lock(mutex);
                state = ok ? 1 : -1;
                cv.notify_all();
            }
            if (!ok)
                return;
            MSG msg;
            while (GetMessageW(&msg, nullptr, 0, 0) > 0)
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }).detach();
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return state != 0; });
        if (state < 0)
            LOGE("[gpu] native presenter initialization failed");
        else
            LOGI("[gpu] native presenter ready (%ux%u)", s_width, s_height);
        return state > 0;
    }

    // Live option changes (in-game menu).
    void PresenterSetVsync(bool on)
    {
        s_vsync = on;
        LOGI("Display: vsync %s", on ? "on" : "off");
    }
    void PresenterSetFpsCounter(bool on) { s_showFps = on; }
    void PresenterSetScaler(int scaler, int sharpness)
    {
        s_scaler = scaler;
        s_sharpness = sharpness;
        LOGI("Video: scaler %s, sharpness %d%%", scaler == 1 ? "FSR 1" : "bilinear", sharpness);
    }
    void GpuTimestamp(ID3D12GraphicsCommandList* list, uint32_t slot)
    {
        if (!s_queryHeap || !list)
            return;
        list->EndQuery(s_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot);
        if (slot == 0)
            s_frameStartStamped = true;
    }
    void PresenterSetFullscreen(bool on)
    {
        if (s_hwnd)
            PostMessageW(s_hwnd, WM_APP_FULLSCREEN, on ? 1 : 0, 0);
    }
    bool PresenterFullscreen() { return s_fullscreen; }
    HWND PresenterWindow() { return s_hwnd; }

    ID3D12Device* PresenterDevice() { return s_device.Get(); }
    ID3D12CommandQueue* PresenterQueue() { return s_queue.Get(); }

    namespace
    {
        // Stall diagnostics: a frame that takes long here is split into Present (DXGI/compositor)
        // and the GPU fence wait, with the process page faults in the same interval (system memory
        // pressure shows up as a burst of faults and slows everything at once).
        uint64_t ProcessPageFaults()
        {
            PROCESS_MEMORY_COUNTERS pmc = { sizeof(pmc) };
            return GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)) ? pmc.PageFaultCount : 0;
        }

        // Frame pacing (diagnostics, phase 0 of the interpolation plan), logged every 10 s: intervals between Present
        // calls as a histogram + mean / spread / 95th percentile, and from DXGI how many screen refreshes the
        // frames that reached the screen covered (a frame held for 2 refreshes at 60 fps is a stutter).
        void RecordPacing(LARGE_INTEGER t, LARGE_INTEGER freq)
        {
            static LARGE_INTEGER last = {}, windowStart = {};
            static std::vector<double> intervals;
            static DXGI_FRAME_STATISTICS stats0 = {};
            static bool haveStats0 = false;
            if (!windowStart.QuadPart)
                windowStart = t;
            if (last.QuadPart)
                intervals.push_back(double(t.QuadPart - last.QuadPart) * 1000.0 / double(freq.QuadPart));
            last = t;
            if (double(t.QuadPart - windowStart.QuadPart) / double(freq.QuadPart) < 10.0)
                return;
            windowStart = t;
            DXGI_FRAME_STATISTICS stats = {};
            bool haveStats = SUCCEEDED(s_swapChain->GetFrameStatistics(&stats));
            if (intervals.size() >= 2)
            {
                static const double edges[] = { 4, 10, 14, 19, 25, 30, 36, 50 }; // ms
                uint32_t buckets[std::size(edges) + 1] = {};
                double sum = 0, sumSq = 0;
                for (double v : intervals)
                {
                    sum += v;
                    sumSq += v * v;
                    size_t b = 0;
                    while (b < std::size(edges) && v >= edges[b])
                        b++;
                    buckets[b]++;
                }
                double count = double(intervals.size()), mean = sum / count;
                double sd = std::sqrt(std::max(sumSq / count - mean * mean, 0.0));
                std::sort(intervals.begin(), intervals.end());
                double p95 = intervals[std::min(intervals.size() - 1, size_t(count * 0.95))];
                char shown[96] = "n/a";
                if (haveStats && haveStats0 && stats.SyncRefreshCount > stats0.SyncRefreshCount && stats.PresentCount >= stats0.PresentCount)
                    snprintf(shown, sizeof(shown), "%u frames over %u refreshes",
                             stats.PresentCount - stats0.PresentCount, stats.SyncRefreshCount - stats0.SyncRefreshCount);
                LOGI("[gpu] present pacing: %zu intervals, mean %.1f ms, spread %.1f, 95%% under %.1f; <4 %u, 4-10 %u, 10-14 %u, 14-19 %u, 19-25 %u, 25-30 %u, 30-36 %u, 36-50 %u, >=50 %u; on screen %s",
                     intervals.size(), mean, sd, p95, buckets[0], buckets[1], buckets[2], buckets[3], buckets[4], buckets[5], buckets[6], buckets[7], buckets[8], shown);
            }
            intervals.clear();
            stats0 = stats;
            haveStats0 = haveStats;
        }

        void SubmitAndPresent(bool wait = true)
        {
            LARGE_INTEGER freq, t0, t1;
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&t0);
            s_list->Close();
            ID3D12CommandList* lists[] = { s_list.Get() };
            s_queue->ExecuteCommandLists(1, lists);
            s_swapChain->Present(s_vsync ? 1 : 0, 0); // without VSync the guest paces itself on the emulated vblank
            QueryPerformanceCounter(&t1);
            RecordPacing(t1, freq);
            {
                static LARGE_INTEGER fpsStart = t1;
                static uint64_t fpsPresents = 0, fpsGameStart = 0;
                fpsPresents++;
                double fpsSeconds = double(t1.QuadPart - fpsStart.QuadPart) / double(freq.QuadPart);
                if (fpsSeconds >= 0.5)
                {
                    s_fpsScreen = double(fpsPresents) / fpsSeconds;
                    s_fpsGame = double(s_gameFrames - fpsGameStart) / fpsSeconds;
                    fpsStart = t1;
                    fpsPresents = 0;
                    fpsGameStart = s_gameFrames;
                }
                static LARGE_INTEGER windowStart = t1;
                static uint64_t windowPresents = 0;
                windowPresents++;
                s_presents++;
                double seconds = double(t1.QuadPart - windowStart.QuadPart) / double(freq.QuadPart);
                if (seconds >= 10.0)
                {
                    LOGI("[gpu] presents per second: %.1f (game frames %.1f)", double(windowPresents) / seconds, s_fpsGame);
                    windowStart = t1;
                    windowPresents = 0;
                }
            }
            s_queue->Signal(s_fence.Get(), ++s_fenceValue);
            s_statsPending = true;
            s_statsT0 = t0;
            s_statsT1 = t1;
            if (wait)
                WaitPresented(); // otherwise the next BeginList waits (and logs the frame statistics)
        }

        // Frame statistics once the GPU finished the frame: GPU time (timestamps), slow frames.
        void PresentStats(LARGE_INTEGER t0, LARGE_INTEGER t1)
        {
            LARGE_INTEGER freq, t2;
            QueryPerformanceFrequency(&freq);
            static uint64_t lastFaults = ProcessPageFaults();
            static LARGE_INTEGER lastEnd = t0;
            QueryPerformanceCounter(&t2);
            auto ms = [&](LARGE_INTEGER a, LARGE_INTEGER b) { return double(b.QuadPart - a.QuadPart) * 1000.0 / double(freq.QuadPart); };
            if (FAILED(s_device->GetDeviceRemovedReason()))
                ReportDeviceRemoved("frame fence");
            double frame = ms(lastEnd, t2);
            uint64_t faults = ProcessPageFaults();
            // GPU time (timestamps written by Compose and the renderer's BeginFrame), logged every 60 frames.
            if (s_queryHeap && s_timestampFrequency)
            {
                static double frameSum = 0, scaleSum = 0;
                static int samples = 0, frameSamples = 0;
                uint64_t* t = nullptr;
                D3D12_RANGE range = { 0, 3 * sizeof(uint64_t) };
                if (SUCCEEDED(s_queryReadback->Map(0, &range, reinterpret_cast<void**>(&t))))
                {
                    double tick = 1000.0 / double(s_timestampFrequency);
                    if (t[2] >= t[1])
                        scaleSum += double(t[2] - t[1]) * tick, samples++;
                    if (s_frameStartStamped && t[2] >= t[0])
                        frameSum += double(t[2] - t[0]) * tick, frameSamples++;
                    D3D12_RANGE none = { 0, 0 };
                    s_queryReadback->Unmap(0, &none);
                }
                s_frameStartStamped = false;
                if (samples >= 60)
                {
                    LOGI("[gpu] gpu ms per frame: frame %.2f (recording start to presented, incl. CPU waits), scale %.3f (%s, %ux%u -> %ux%u)",
                         frameSamples ? frameSum / frameSamples : 0.0, scaleSum / samples,
                         s_frameW > s_outW || s_frameH > s_outH ? "supersampling" : s_scaler == 1 && postfx::FsrAvailable() ? "FSR 1" : "bilinear", s_frameW, s_frameH, s_outW,
                         s_outH);
                    frameSum = scaleSum = 0;
                    samples = frameSamples = 0;
                }
            }
            if (frame > 150.0 && !menu::OpenWithin(frame + 100.0)) // time spent in the pause menu is not a slow frame
            {
                PROCESS_MEMORY_COUNTERS pmc = { sizeof(pmc) };
                GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc));
                MEMORYSTATUSEX ms2 = { sizeof(ms2) };
                GlobalMemoryStatusEx(&ms2);
                LOGW("[gpu] slow frame %.0f ms: recording %.0f, present %.0f, gpu wait %.0f; page faults %llu, working set %.0f MB, system free %.0f MB",
                     frame, ms(lastEnd, t0), ms(t0, t1), ms(t1, t2), (unsigned long long)(faults - lastFaults),
                     pmc.WorkingSetSize / 1048576.0, ms2.ullAvailPhys / 1048576.0);
            }
            lastFaults = faults;
            lastEnd = t2;
        }
    }

    namespace
    {
        void SrvAlloc(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE* cpu, D3D12_GPU_DESCRIPTOR_HANDLE* gpu)
        {
            // Dear ImGui recreates its font texture as it grows: freed slots are used again.
            UINT i;
            if (s_srvFree.empty())
                i = std::min<UINT>(s_srvNext++, kSrvCount - 1);
            else
                i = s_srvFree.back(), s_srvFree.pop_back();
            cpu->ptr = s_srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * s_srvIncrement;
            gpu->ptr = s_srvHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * s_srvIncrement;
        }
        void SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE)
        {
            s_srvFree.push_back(UINT((cpu.ptr - s_srvHeap->GetCPUDescriptorHandleForHeapStart().ptr) / s_srvIncrement));
        }

        // Created the first time the menu opens.
        bool EnsureImGui()
        {
            if (s_imguiReady)
                return true;
            static bool failed = false;
            if (failed)
                return false;
            failed = true;
            D3D12_DESCRIPTOR_HEAP_DESC hd = {};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = kSrvCount;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(s_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_srvHeap))))
                return false;
            s_srvIncrement = s_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            std::lock_guard lock(s_imguiMutex);
            IMGUI_CHECKVERSION();
            ImGui::CreateContext();
            menu::Setup();
            ImGui_ImplWin32_Init(s_hwnd);
            ImGui_ImplDX12_InitInfo info;
            info.Device = s_device.Get();
            info.CommandQueue = s_queue.Get();
            info.NumFramesInFlight = kBufferCount;
            info.RTVFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
            info.DSVFormat = DXGI_FORMAT_UNKNOWN;
            info.SrvDescriptorHeap = s_srvHeap.Get();
            info.SrvDescriptorAllocFn = SrvAlloc;
            info.SrvDescriptorFreeFn = SrvFree;
            if (!ImGui_ImplDX12_Init(&info))
                return false;
            s_imguiReady = true;
            failed = false;
            LOGI("[gpu] in-game menu ready (Dear ImGui %s)", IMGUI_VERSION);
            return true;
        }

        void Barrier(ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = r;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = before;
            b.Transition.StateAfter = after;
            s_list->ResourceBarrier(1, &b);
        }

        void BeginList()
        {
            WaitPresented();
            s_allocator->Reset();
            s_list->Reset(s_allocator.Get(), nullptr);
        }

        // Over the game (Dear ImGui, same context as the menu): frame rate in the top-left corner of the window
        // and, over the picture, the subtitles and the "achievement unlocked" notice.
        void DrawOverlay(D3D12_CPU_DESCRIPTOR_HANDLE rtv, bool fps, bool notice, bool subtitles)
        {
            std::lock_guard lock(s_imguiMutex);
            ImGuiIO& io = ImGui::GetIO();
            ImGuiConfigFlags flags = io.ConfigFlags;
            io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange; // may run on the pacing thread
            ImGui_ImplDX12_NewFrame();
            ImGui_ImplWin32_NewFrame();
            RECT rc;
            GetClientRect(s_hwnd, &rc);
            float cw = float(std::max<LONG>(rc.right - rc.left, 1)), ch = float(std::max<LONG>(rc.bottom - rc.top, 1));
            io.DisplaySize = ImVec2(cw, ch);
            io.DisplayFramebufferScale = ImVec2(float(s_outW) / cw, float(s_outH) / ch);
            ImGui::NewFrame();
            if (fps)
            {
                ImGui::SetNextWindowPos(ImVec2(8, 8));
                ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.05f, 0.05f, 0.08f, 0.70f));
                ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
                ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0, 0, 0, 0));
                ImGui::Begin("##fps", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                                               ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
                ImGui::Text("%s %2.0f fps", vestroia::T("Jogo", "Game"), s_fpsGame);
                ImGui::Text("%s %2.0f fps", vestroia::T("Tela", "Screen"), s_fpsScreen);
                ImGui::End();
                ImGui::PopStyleColor(3);
            }
            if (notice || subtitles)
            {
                float pw = std::min(cw, ch * s_frameW / s_frameH), ph = std::min(ch, cw * s_frameH / s_frameW); // the picture, without the bars
                if (subtitles)
                    subtitle::Draw((cw - pw) / 2, (ch - ph) / 2, pw, ph);
                if (notice)
                    toast::Draw((cw - pw) / 2, (ch - ph) / 2, pw, ph, menu::BodyFont(), menu::BoldFont());
            }
            ImGui::Render();
            io.ConfigFlags = flags;
            s_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            ID3D12DescriptorHeap* heaps[] = { s_srvHeap.Get() };
            s_list->SetDescriptorHeaps(1, heaps);
            ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), s_list.Get());
        }

        // s_frame holds the picture (COPY_DEST): scale it into the current back buffer (16:9 inside the
        // window, black bars around), the menu on top when `menu`, and leave the back buffer ready to present.
        void Compose(bool menu)
        {
            UINT index = s_swapChain->GetCurrentBackBufferIndex();
            ID3D12Resource* back = s_backBuffers[index].Get();
            D3D12_CPU_DESCRIPTOR_HANDLE rtv = s_rtvHeap->GetCPUDescriptorHandleForHeapStart();
            rtv.ptr += SIZE_T(index) * s_rtvIncrement;
            if (postfx::Ready())
            {
                Barrier(s_frame.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                Barrier(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
                // Largest 16:9 (frame aspect) rectangle inside the output.
                int w = int(s_outW), h = int(s_outH);
                if (uint64_t(s_outW) * s_frameH > uint64_t(s_outH) * s_frameW)
                    w = int(std::lround(double(s_outH) * s_frameW / s_frameH));
                else
                    h = int(std::lround(double(s_outW) * s_frameH / s_frameW));
                int x = (int(s_outW) - w) / 2, y = (int(s_outH) - h) / 2;
                if (w != int(s_outW) || h != int(s_outH))
                {
                    const float black[4] = { 0, 0, 0, 1 };
                    s_list->ClearRenderTargetView(rtv, black, 0, nullptr);
                }
                if (!menu)
                    GpuTimestamp(s_list.Get(), 1);
                postfx::Scale(s_list.Get(), s_frame.Get(), s_frameW, s_frameH, rtv, x, y, w, h, postfx::Scaler(s_scaler.load()), s_sharpness);
                if (!menu)
                    GpuTimestamp(s_list.Get(), 2);
                Barrier(s_frame.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            else
            {
                // Plain copy (swap chain = frame size).
                Barrier(s_frame.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                Barrier(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION dst = {};
                dst.pResource = back;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION src = {};
                src.pResource = s_frame.Get();
                src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_BOX box = { 0, 0, 0, std::min(s_frameW, s_outW), std::min(s_frameH, s_outH), 1 };
                s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                Barrier(back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
                Barrier(s_frame.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            if (menu)
            {
                s_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                ID3D12DescriptorHeap* heaps[] = { s_srvHeap.Get() };
                s_list->SetDescriptorHeaps(1, heaps);
                std::lock_guard lock(s_imguiMutex);
                ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), s_list.Get());
            }
            else
            {
                bool fps = s_showFps, notice = toast::Active(), subtitles = subtitle::Active();
                if ((fps || notice || subtitles) && EnsureImGui())
                    DrawOverlay(rtv, fps, notice, subtitles);
                if (s_queryHeap)
                    s_list->ResolveQueryData(s_queryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 3, s_queryReadback.Get(), 0);
            }
            Barrier(back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        }

        // The menu loop: runs on the GPU thread (the game waits for it), ~60 Hz with VSync. s_frame keeps
        // the last game frame underneath.
        void RunMenu()
        {
            menu::OnOpen();
            bool keep = true;
            while (keep)
            {
                ApplyResize();
                {
                    std::lock_guard lock(s_imguiMutex);
                    ImGui_ImplDX12_NewFrame();
                    ImGui_ImplWin32_NewFrame();
                    ImGuiIO& io = ImGui::GetIO();
                    RECT rc;
                    GetClientRect(s_hwnd, &rc);
                    float cw = float(std::max<LONG>(rc.right - rc.left, 1)), ch = float(std::max<LONG>(rc.bottom - rc.top, 1));
                    io.DisplaySize = ImVec2(cw, ch);
                    io.DisplayFramebufferScale = ImVec2(float(s_outW) / cw, float(s_outH) / ch); // window -> swap chain
                    menu::FeedGamepad();
                    ImGui::NewFrame();
                    keep = menu::Frame();
                    ImGui::Render();
                }
                BeginList();
                Compose(true);
                s_list->Close();
                ID3D12CommandList* lists[] = { s_list.Get() };
                s_queue->ExecuteCommandLists(1, lists);
                s_swapChain->Present(1, 0); // paces the menu at the display rate
                s_queue->Signal(s_fence.Get(), ++s_fenceValue);
                if (s_fence->GetCompletedValue() < s_fenceValue)
                {
                    s_fence->SetEventOnCompletion(s_fenceValue, s_fenceEvent);
                    WaitForSingleObject(s_fenceEvent, INFINITE);
                }
            }
            menu::OnClose();
        }
    }

    namespace
    {
        // Diagnostics: BAKUGAN_PRESENT_DUMP=<seconds>:<count> writes the next <count> presented game
        // frames after <seconds> to userdata/present_dump/<n>_<kind>_<ms>.bmp (kind R = real frame shown
        // by the 60 fps pacing thread, P = frame given by the renderer: the in-between one when 60 fps is
        // interpolating). Used to check the in-between frames.
        struct PresentDump
        {
            double atSeconds = -1;
            int count = 0, written = 0;
            LARGE_INTEGER start = {};
            ComPtr<ID3D12Resource> buffer;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp = {};
            bool recorded = false;
        } s_dump;

        // Records a copy of s_frame (COPY_DEST) into the dump buffer, if a dump is due.
        void DumpRecord()
        {
            static bool parsed = false;
            if (!parsed)
            {
                parsed = true;
                QueryPerformanceCounter(&s_dump.start);
                if (const char* v = getenv("BAKUGAN_PRESENT_DUMP"))
                    if (sscanf(v, "%lf:%d", &s_dump.atSeconds, &s_dump.count) != 2)
                        s_dump.atSeconds = -1;
            }
            if (s_dump.atSeconds < 0 || s_dump.written >= s_dump.count)
                return;
            LARGE_INTEGER now, f;
            QueryPerformanceCounter(&now);
            QueryPerformanceFrequency(&f);
            if (double(now.QuadPart - s_dump.start.QuadPart) / double(f.QuadPart) < s_dump.atSeconds)
                return;
            D3D12_RESOURCE_DESC desc = s_frame->GetDesc();
            if (!s_dump.buffer)
            {
                UINT64 total = 0;
                s_device->GetCopyableFootprints(&desc, 0, 1, 0, &s_dump.fp, nullptr, nullptr, &total);
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_READBACK };
                D3D12_RESOURCE_DESC bd = {};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = total;
                bd.Height = 1;
                bd.DepthOrArraySize = 1;
                bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s_dump.buffer))))
                {
                    s_dump.atSeconds = -1;
                    return;
                }
                CreateDirectoryW(L"userdata/present_dump", nullptr);
            }
            Barrier(s_frame.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst = {};
            dst.pResource = s_dump.buffer.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            dst.PlacedFootprint = s_dump.fp;
            D3D12_TEXTURE_COPY_LOCATION src = {};
            src.pResource = s_frame.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            Barrier(s_frame.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            s_dump.recorded = true;
        }

        // After the submission: waits for the GPU and writes the recorded frame as a BMP.
        void DumpWrite(char kind)
        {
            if (!s_dump.recorded)
                return;
            s_dump.recorded = false;
            WaitPresented();
            uint8_t* data = nullptr;
            if (FAILED(s_dump.buffer->Map(0, nullptr, reinterpret_cast<void**>(&data))))
                return;
            uint32_t w = s_frameW, h = s_frameH, pitch = s_dump.fp.Footprint.RowPitch;
            std::vector<uint8_t> bmp(54 + size_t(w) * h * 4);
            auto put32 = [&](size_t o, uint32_t v) { memcpy(&bmp[o], &v, 4); };
            bmp[0] = 'B'; bmp[1] = 'M';
            put32(2, uint32_t(bmp.size())); put32(10, 54); put32(14, 40); put32(18, w); put32(22, uint32_t(-int32_t(h)));
            bmp[26] = 1; bmp[28] = 32; put32(34, w * h * 4);
            for (uint32_t y = 0; y < h; y++)
                for (uint32_t x = 0; x < w; x++)
                {
                    const uint8_t* px = data + size_t(y) * pitch + x * 4;
                    uint8_t* o = &bmp[54 + (size_t(y) * w + x) * 4];
                    o[0] = px[2]; o[1] = px[1]; o[2] = px[0]; o[3] = 255;
                }
            s_dump.buffer->Unmap(0, nullptr);
            LARGE_INTEGER now, f;
            QueryPerformanceCounter(&now);
            QueryPerformanceFrequency(&f);
            char name[96];
            snprintf(name, sizeof(name), "userdata/present_dump/%03d_%c_%07.0f.bmp", s_dump.written, kind,
                     double(now.QuadPart - s_dump.start.QuadPart) * 1000.0 / double(f.QuadPart));
            if (FILE* file = fopen(name, "wb"))
            {
                fwrite(bmp.data(), 1, bmp.size(), file);
                fclose(file);
            }
            s_dump.written++;
        }

        // The next queued picture to show (lowest order), or nullptr. Called with s_presentMutex held.
        QueuedFrame* NextQueued()
        {
            QueuedFrame* next = nullptr;
            for (auto& set : s_queued)
                for (QueuedFrame& q : set)
                    if (q.pending && (!next || q.order < next->order))
                        next = &q;
            return next;
        }

        // Presents a queued picture (60 fps). Called with s_presentMutex held.
        void ShowQueued(QueuedFrame& q)
        {
            q.pending = false;
            ApplyResize();
            BeginList();
            Barrier(q.texture.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dst = {};
            dst.pResource = s_frame.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION src = {};
            src.pResource = q.texture.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_BOX box = { 0, 0, 0, q.w, q.h, 1 };
            s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
            Barrier(q.texture.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
            s_frameW = q.w;
            s_frameH = q.h;
            DumpRecord();
            Compose(false);
            SubmitAndPresent(false); // without waiting: the next BeginList waits (the pacing thread before locking)
            DumpWrite(q.kind);
        }

        // Presents every queued picture up to `order` (all by default) right away, in order. Called with
        // s_presentMutex held.
        void ShowPendingFrame(uint64_t order = UINT64_MAX)
        {
            while (QueuedFrame* q = NextQueued())
            {
                if (q->order > order)
                    break;
                ShowQueued(*q);
            }
        }

        // Presents the queued pictures at their due times (high resolution timer: ~0.5 ms precision).
        void PacingThread()
        {
            HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
            if (!timer)
                timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
            HANDLE gpuDone = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            for (;;)
            {
                LARGE_INTEGER due;
                uint64_t order, fenceValue;
                {
                    std::unique_lock lock(s_presentMutex);
                    s_pacingCv.wait(lock, [] { return NextQueued() != nullptr; });
                    QueuedFrame* q = NextQueued();
                    due = q->due;
                    order = q->order;
                    fenceValue = s_fenceValue;
                }
                // The previous present must be done with the presenter's list before it is used again: wait for it
                // here, without the lock, or the game's GPU thread (queueing its next pictures) would wait as well.
                if (gpuDone && s_fence && s_fence->GetCompletedValue() < fenceValue &&
                    SUCCEEDED(s_fence->SetEventOnCompletion(fenceValue, gpuDone)))
                    WaitForSingleObject(gpuDone, 200);
                LARGE_INTEGER now, freq;
                QueryPerformanceCounter(&now);
                QueryPerformanceFrequency(&freq);
                int64_t wait100ns = (due.QuadPart - now.QuadPart) * 10000000 / freq.QuadPart;
                if (wait100ns > 0 && timer)
                {
                    LARGE_INTEGER rel;
                    rel.QuadPart = -wait100ns;
                    if (SetWaitableTimer(timer, &rel, 0, nullptr, nullptr, FALSE))
                        WaitForSingleObject(timer, 100);
                }
                std::lock_guard lock(s_presentMutex);
                QueuedFrame* q = NextQueued();
                if (q && q->order == order) // else it was shown already (a newer frame flushed it)
                    ShowQueued(*q);
            }
        }
    }

    bool PresenterVsync() { return s_vsync; }

    // The display's last vblank and refresh period, from the desktop compositor (IDXGIOutput::WaitForVBlank
    // returns at once on some systems). Cheap: called once per game frame.
    bool PresenterDisplayVblank(int64_t& qpc, double& periodTicks)
    {
        DWM_TIMING_INFO ti = {};
        ti.cbSize = sizeof(ti);
        if (FAILED(DwmGetCompositionTimingInfo(nullptr, &ti)) || !ti.qpcVBlank || !ti.qpcRefreshPeriod)
            return false;
        LARGE_INTEGER freq;
        QueryPerformanceFrequency(&freq);
        double period = double(ti.qpcRefreshPeriod);
        if (period < double(freq.QuadPart) / 500.0 || period > double(freq.QuadPart) / 20.0) // 20..500 Hz
            return false;
        qpc = int64_t(ti.qpcVBlank);
        periodTicks = period;
        return true;
    }

    // 60 fps: the texture slot `slot` of the next game frame's pictures (COPY_DEST), for the renderer to copy a
    // picture into. Pictures of that set still waiting (two game frames old) are shown first.
    ID3D12Resource* PresenterQueueTarget(uint32_t slot, uint32_t width, uint32_t height)
    {
        if (!s_swapChain || slot >= kQueueSlots)
            return nullptr;
        std::lock_guard lock(s_presentMutex);
        uint64_t last = 0;
        for (QueuedFrame& q : s_queued[s_queueSet])
            if (q.pending)
                last = std::max(last, q.order);
        if (last)
            ShowPendingFrame(last);
        EnsureFrameSize(width, height);
        QueuedFrame& q = s_queued[s_queueSet][slot];
        if (!q.texture)
        {
            D3D12_RESOURCE_DESC rd = s_frame->GetDesc();
            D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
            if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&q.texture))))
                return nullptr;
        }
        q.w = std::min(width, s_frameCapW);
        q.h = std::min(height, s_frameCapH);
        return q.texture.Get();
    }

    // 60 fps: the first `count` slots of the set hold the game frame's pictures (copies queued on the GPU); each is
    // presented at its due time (QueryPerformanceCounter ticks; 0 = not shown), in slot order.
    void PresenterQueueFrames(uint32_t count, const int64_t* due, const char* kinds)
    {
        if (!s_swapChain)
            return;
        static std::once_flag started;
        std::call_once(started, [] { std::thread(PacingThread).detach(); });
        std::lock_guard lock(s_presentMutex);
        s_gameFrames++;
        for (uint32_t i = 0; i < count && i < kQueueSlots; i++)
        {
            if (!due[i])
                continue; // not shown (dropped in-between picture)
            QueuedFrame& q = s_queued[s_queueSet][i];
            q.due.QuadPart = due[i];
            q.kind = kinds[i];
            q.order = ++s_queueOrder;
            q.pending = true;
        }
        s_queueSet = (s_queueSet + 1) % kQueueSets;
        s_pacingCv.notify_one();
        if (menu::ShouldOpen() && EnsureImGui())
        {
            ShowPendingFrame(); // the menu draws over the last picture
            RunMenu();
        }
    }

    void PresentTexture(ID3D12Resource* texture, uint32_t width, uint32_t height, bool wait)
    {
        if (!s_swapChain)
            return;
        std::lock_guard presentLock(s_presentMutex);
        ShowPendingFrame();
        s_gameFrames++;
        bool openMenu = menu::ShouldOpen() && EnsureImGui();
        ApplyResize();
        EnsureFrameSize(width, height);
        BeginList();
        s_frameW = std::min(width, s_frameCapW);
        s_frameH = std::min(height, s_frameCapH);
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = s_frame.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = texture;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_BOX box = { 0, 0, 0, s_frameW, s_frameH, 1 };
        s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        DumpRecord();
        Compose(false);
        SubmitAndPresent(wait);
        DumpWrite('P');
        if (openMenu)
            RunMenu();
    }

    void Present(uint32_t frontBuffer, uint32_t width, uint32_t height)
    {
        if (!s_swapChain)
            return;
        std::lock_guard presentLock(s_presentMutex);
        ShowPendingFrame();
        s_gameFrames++;
        bool openMenu = menu::ShouldOpen() && EnsureImGui();
        ApplyResize();
        uint32_t w = std::min(width, s_width), h = std::min(height, s_height);
        // Untile the front buffer (32 bpp; R,G,B,A byte order with no endian swap).
        if (frontBuffer)
        {
            const uint8_t* src = Physical(frontBuffer);
            uint32_t pitchAligned = (width + 31) & ~31u;
            for (uint32_t y = 0; y < h; y++)
            {
                uint32_t* row = reinterpret_cast<uint32_t*>(s_uploadMapped + size_t(y) * s_uploadPitch);
                for (uint32_t x = 0; x < w; x++)
                {
                    uint32_t v;
                    memcpy(&v, src + Tiled2D(x, y, pitchAligned, 2), 4);
                    row[x] = v | 0xFF000000u; // opaque
                }
            }
        }
        else
        {
            for (uint32_t y = 0; y < h; y++)
                memset(s_uploadMapped + size_t(y) * s_uploadPitch, 0, size_t(w) * 4);
        }
        BeginList();
        s_frameW = std::max<uint32_t>(w, 1);
        s_frameH = std::max<uint32_t>(h, 1);
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = s_frame.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
        srcLoc.pResource = s_upload.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srcLoc.PlacedFootprint.Footprint.Width = s_width;
        srcLoc.PlacedFootprint.Footprint.Height = s_height;
        srcLoc.PlacedFootprint.Footprint.Depth = 1;
        srcLoc.PlacedFootprint.Footprint.RowPitch = s_uploadPitch;
        s_list->CopyTextureRegion(&dst, 0, 0, 0, &srcLoc, nullptr);
        Compose(false);
        // Simple full sync (the upload buffer is reused next frame).
        SubmitAndPresent();
        if (openMenu)
            RunMenu();
    }
}