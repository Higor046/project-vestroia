// Native presenter: Win32 window + D3D12 flip swap chain. Each VdSwap shows the title's front
// buffer (a tiled k_8_8_8_8 texture in guest physical memory, written by resolves), untiled on
// the CPU into an upload buffer and copied to the back buffer.
#include "gpu.h"
#include "../common.h"
#include "pause_menu.h"
#include "vestroia.h"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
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
        constexpr UINT kBufferCount = 2;
        HWND s_hwnd = nullptr;
        uint32_t s_width = 1280, s_height = 720;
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
        std::mutex s_imguiMutex;
        bool s_imguiReady = false;
        ComPtr<ID3D12DescriptorHeap> s_rtvHeap, s_srvHeap;
        UINT s_rtvIncrement = 0, s_srvIncrement = 0, s_srvNext = 0;
        ComPtr<ID3D12Resource> s_lastFrame; // copy of the frame shown when the menu opened
        constexpr UINT WM_APP_FULLSCREEN = WM_APP + 1; // wParam = on (from other threads)

        // Borderless fullscreen on the window's monitor (Alt+Enter / F11). The swap chain stays
        // 1280x720 and is stretched by the flip model.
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
            if (menu::IsOpen())
            {
                std::lock_guard lock(s_imguiMutex);
                if (s_imguiReady && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp))
                    return 1;
            }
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

        bool CreateDeviceObjects()
        {
            ComPtr<IDXGIFactory4> factory;
            if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
                return false;
            EnableDred();
            if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&s_device))))
                return false;
            D3D12_COMMAND_QUEUE_DESC qd = {};
            qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
            if (FAILED(s_device->CreateCommandQueue(&qd, IID_PPV_ARGS(&s_queue))))
                return false;

            DXGI_SWAP_CHAIN_DESC1 sd = {};
            sd.Width = s_width;
            sd.Height = s_height;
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

            s_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_allocator));
            s_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_allocator.Get(), nullptr, IID_PPV_ARGS(&s_list));
            s_list->Close();
            s_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s_fence));
            s_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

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
            s_hwnd = CreateWindowExW(0, wc.lpszClassName, wtitle.c_str(), WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                     CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                                     nullptr, nullptr, wc.hInstance, nullptr);
            bool ok = s_hwnd && CreateDeviceObjects();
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

        void SubmitAndPresent()
        {
            LARGE_INTEGER freq, t0, t1, t2;
            QueryPerformanceFrequency(&freq);
            QueryPerformanceCounter(&t0);
            static uint64_t lastFaults = ProcessPageFaults();
            static LARGE_INTEGER lastEnd = t0;
            s_list->Close();
            ID3D12CommandList* lists[] = { s_list.Get() };
            s_queue->ExecuteCommandLists(1, lists);
            s_swapChain->Present(s_vsync ? 1 : 0, 0); // without VSync the guest paces itself on the emulated vblank
            QueryPerformanceCounter(&t1);
            s_queue->Signal(s_fence.Get(), ++s_fenceValue);
            if (s_fence->GetCompletedValue() < s_fenceValue)
            {
                s_fence->SetEventOnCompletion(s_fenceValue, s_fenceEvent);
                WaitForSingleObject(s_fenceEvent, INFINITE);
            }
            QueryPerformanceCounter(&t2);
            auto ms = [&](LARGE_INTEGER a, LARGE_INTEGER b) { return double(b.QuadPart - a.QuadPart) * 1000.0 / double(freq.QuadPart); };
            if (FAILED(s_device->GetDeviceRemovedReason()))
                ReportDeviceRemoved("frame fence");
            double frame = ms(lastEnd, t2);
            uint64_t faults = ProcessPageFaults();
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
            UINT i = s_srvNext++;
            cpu->ptr = s_srvHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(i) * s_srvIncrement;
            gpu->ptr = s_srvHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(i) * s_srvIncrement;
        }
        void SrvFree(ImGui_ImplDX12_InitInfo*, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_GPU_DESCRIPTOR_HANDLE) {}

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
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
            hd.NumDescriptors = kBufferCount;
            if (FAILED(s_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_rtvHeap))))
                return false;
            s_rtvIncrement = s_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
            for (UINT i = 0; i < kBufferCount; i++)
            {
                D3D12_CPU_DESCRIPTOR_HANDLE h = s_rtvHeap->GetCPUDescriptorHandleForHeapStart();
                h.ptr += SIZE_T(i) * s_rtvIncrement;
                s_device->CreateRenderTargetView(s_backBuffers[i].Get(), nullptr, h);
            }
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = 64;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(s_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_srvHeap))))
                return false;
            s_srvIncrement = s_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd = {};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = s_width;
            rd.Height = s_height;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rd.SampleDesc.Count = 1;
            if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s_lastFrame))))
                return false;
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

        // The menu loop: runs on the GPU thread (the game waits for it), ~60 Hz with VSync.
        void RunMenu()
        {
            menu::OnOpen();
            bool keep = true, first = true;
            while (keep)
            {
                {
                    std::lock_guard lock(s_imguiMutex);
                    ImGui_ImplDX12_NewFrame();
                    ImGui_ImplWin32_NewFrame();
                    ImGuiIO& io = ImGui::GetIO();
                    RECT rc;
                    GetClientRect(s_hwnd, &rc);
                    float cw = float(std::max<LONG>(rc.right - rc.left, 1)), ch = float(std::max<LONG>(rc.bottom - rc.top, 1));
                    io.DisplaySize = ImVec2(cw, ch);
                    io.DisplayFramebufferScale = ImVec2(float(s_width) / cw, float(s_height) / ch); // window -> 1280x720 swap chain
                    menu::FeedGamepad();
                    ImGui::NewFrame();
                    keep = menu::Frame();
                    ImGui::Render();
                }
                UINT index = s_swapChain->GetCurrentBackBufferIndex();
                ID3D12Resource* back = s_backBuffers[index].Get();
                s_allocator->Reset();
                s_list->Reset(s_allocator.Get(), nullptr);
                Barrier(back, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
                if (first)
                    Barrier(s_lastFrame.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
                first = false;
                s_list->CopyResource(back, s_lastFrame.Get());
                Barrier(back, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_RENDER_TARGET);
                D3D12_CPU_DESCRIPTOR_HANDLE rtv = s_rtvHeap->GetCPUDescriptorHandleForHeapStart();
                rtv.ptr += SIZE_T(index) * s_rtvIncrement;
                s_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                ID3D12DescriptorHeap* heaps[] = { s_srvHeap.Get() };
                s_list->SetDescriptorHeaps(1, heaps);
                {
                    std::lock_guard lock(s_imguiMutex);
                    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), s_list.Get());
                }
                Barrier(back, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
                if (!keep)
                    Barrier(s_lastFrame.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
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

    void PresentTexture(ID3D12Resource* texture, uint32_t width, uint32_t height)
    {
        if (!s_swapChain)
            return;
        bool openMenu = menu::ShouldOpen() && EnsureImGui();
        UINT index = s_swapChain->GetCurrentBackBufferIndex();
        ID3D12Resource* back = s_backBuffers[index].Get();
        s_allocator->Reset();
        s_list->Reset(s_allocator.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = back;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        s_list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = back;
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = texture;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        D3D12_BOX box = { 0, 0, 0, std::min(width, s_width), std::min(height, s_height), 1 };
        s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
        if (openMenu)
        {
            D3D12_TEXTURE_COPY_LOCATION keep = {};
            keep.pResource = s_lastFrame.Get();
            keep.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            s_list->CopyTextureRegion(&keep, 0, 0, 0, &src, &box);
        }
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        s_list->ResourceBarrier(1, &b);
        SubmitAndPresent();
        if (openMenu)
            RunMenu();
    }

    void Present(uint32_t frontBuffer, uint32_t width, uint32_t height)
    {
        if (!s_swapChain)
            return;
        bool openMenu = menu::ShouldOpen() && EnsureImGui();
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

        UINT index = s_swapChain->GetCurrentBackBufferIndex();
        ID3D12Resource* back = s_backBuffers[index].Get();
        s_allocator->Reset();
        s_list->Reset(s_allocator.Get(), nullptr);
        D3D12_RESOURCE_BARRIER b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = back;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        s_list->ResourceBarrier(1, &b);
        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = back;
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
        if (openMenu)
        {
            D3D12_TEXTURE_COPY_LOCATION keep = {};
            keep.pResource = s_lastFrame.Get();
            keep.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            s_list->CopyTextureRegion(&keep, 0, 0, 0, &srcLoc, nullptr);
        }
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        s_list->ResourceBarrier(1, &b);
        s_list->Close();
        ID3D12CommandList* lists[] = { s_list.Get() };
        s_queue->ExecuteCommandLists(1, lists);
        s_swapChain->Present(s_vsync ? 1 : 0, 0);
        // Simple full sync (the upload buffer is reused next frame).
        s_queue->Signal(s_fence.Get(), ++s_fenceValue);
        if (s_fence->GetCompletedValue() < s_fenceValue)
        {
            s_fence->SetEventOnCompletion(s_fenceValue, s_fenceEvent);
            WaitForSingleObject(s_fenceEvent, INFINITE);
        }
        if (openMenu)
            RunMenu();
    }
}
