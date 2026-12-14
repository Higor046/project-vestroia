// Native presenter: Win32 window + D3D12 flip swap chain. Each VdSwap shows the title's front
// buffer (a tiled k_8_8_8_8 texture in guest physical memory, written by resolves), untiled on
// the CPU into an upload buffer and copied to the back buffer.
#include "gpu.h"
#include "../common.h"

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

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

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

        // Player settings next to the executable (settings.ini, [display] fullscreen=0/1).
        std::wstring SettingsPath()
        {
            wchar_t exe[MAX_PATH];
            DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
            std::wstring path(exe, n);
            return path.substr(0, path.find_last_of(L"\\/") + 1) + L"settings.ini";
        }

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
                    static int marks = 0;
                    LOGW("==== PLAYER MARK #%d (F12): problem reported here", ++marks);
                    LogFlush();
                    FlashWindow(hwnd, FALSE);
                    return 0;
                }
                break;
            case WM_SETCURSOR:
                if (s_fullscreen && LOWORD(lp) == HTCLIENT)
                {
                    SetCursor(nullptr);
                    return TRUE;
                }
                break;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        }

        bool CreateDeviceObjects()
        {
            ComPtr<IDXGIFactory4> factory;
            if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory))))
                return false;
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
            RECT rc = { 0, 0, LONG(s_width), LONG(s_height) };
            AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
            std::wstring wtitle(titleCopy.begin(), titleCopy.end());
            s_hwnd = CreateWindowExW(0, wc.lpszClassName, wtitle.c_str(), WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                     CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
                                     nullptr, nullptr, wc.hInstance, nullptr);
            bool ok = s_hwnd && CreateDeviceObjects();
            if (ok && GetPrivateProfileIntW(L"display", L"fullscreen", 0, SettingsPath().c_str()))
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
            s_swapChain->Present(0, 0); // the guest paces itself on the emulated vblank
            QueryPerformanceCounter(&t1);
            s_queue->Signal(s_fence.Get(), ++s_fenceValue);
            if (s_fence->GetCompletedValue() < s_fenceValue)
            {
                s_fence->SetEventOnCompletion(s_fenceValue, s_fenceEvent);
                WaitForSingleObject(s_fenceEvent, INFINITE);
            }
            QueryPerformanceCounter(&t2);
            auto ms = [&](LARGE_INTEGER a, LARGE_INTEGER b) { return double(b.QuadPart - a.QuadPart) * 1000.0 / double(freq.QuadPart); };
            double frame = ms(lastEnd, t2);
            uint64_t faults = ProcessPageFaults();
            if (frame > 150.0)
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

    void PresentTexture(ID3D12Resource* texture, uint32_t width, uint32_t height)
    {
        if (!s_swapChain)
            return;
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
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        s_list->ResourceBarrier(1, &b);
        SubmitAndPresent();
    }

    void Present(uint32_t frontBuffer, uint32_t width, uint32_t height)
    {
        if (!s_swapChain)
            return;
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
        std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
        s_list->ResourceBarrier(1, &b);
        s_list->Close();
        ID3D12CommandList* lists[] = { s_list.Get() };
        s_queue->ExecuteCommandLists(1, lists);
        s_swapChain->Present(0, 0);
        // Simple full sync (the upload buffer is reused next frame).
        s_queue->Signal(s_fence.Get(), ++s_fenceValue);
        if (s_fence->GetCompletedValue() < s_fenceValue)
        {
            s_fence->SetEventOnCompletion(s_fenceValue, s_fenceEvent);
            WaitForSingleObject(s_fenceEvent, INFINITE);
        }
    }
}
