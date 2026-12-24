// Native D3D12 renderer: executes Xenos draws from the command processor's register state with
// shaders translated by XenosRecomp (container shaders offline, raw microcode at runtime).
//
// Model (simplified compared to a full EDRAM emulation):
//  * render targets: one host texture per (EDRAM base, pitch, format); MSAA is rendered at 1x;
//  * resolves copy the host render target into a GPU texture keyed by the destination address;
//    texture fetches of that address sample it directly (no round trip through guest memory);
//  * other textures are untiled/endian-swapped from guest memory (base level only for now) and
//    re-uploaded when their contents change;
//  * the Xenos viewport (PA_CL_VPORT_*, window offset, D3D9 half-pixel) is applied in the vertex
//    shader through g_NdcScale/g_NdcOffset (see shader_compiler.cpp) with a full-target D3D12
//    viewport, so screen-space (VTE disabled) vertices work too;
//  * rectangle lists are expanded by a geometry shader, quads/fans by index conversion.
#include "renderer.h"
#include "gpu.h"
#include "button_icons.h"
#include "sharp_words.h"
#include "hd_textures.h"
#include "raw_shaders.h"
#include "shader_compiler.h"
#include "shader_registry.h"
#include "../common.h"

#include <algorithm>
#include <bit>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <unordered_set>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#define XXH_INLINE_ALL
#include "../../tools/XenosRecomp/thirdparty/xxHash/xxhash.h"
#include "../../third_party/smaa/AreaTex.h"   // SMAA lookup tables (MIT)
#include "../../third_party/smaa/SearchTex.h"

namespace rt::gpu::embedded
{
    extern const char smaa_hlsl[]; // third_party/smaa/SMAA.hlsl (CMake embed step)
}

#pragma comment(lib, "d3d12.lib")

using Microsoft::WRL::ComPtr;

namespace rt::gpu::render
{
    namespace
    {
        // ---- registers ----
        enum : uint32_t
        {
            REG_RB_SURFACE_INFO = 0x2000, REG_RB_COLOR_INFO = 0x2001, REG_RB_DEPTH_INFO = 0x2002,
            REG_RB_COLOR1_INFO = 0x2003, REG_RB_COLOR2_INFO = 0x2004, REG_RB_COLOR3_INFO = 0x2005,
            REG_PA_SC_WINDOW_OFFSET = 0x2080, REG_PA_SC_WINDOW_SCISSOR_TL = 0x2081, REG_PA_SC_WINDOW_SCISSOR_BR = 0x2082,
            REG_VGT_MAX_VTX_INDX = 0x2100, REG_VGT_INDX_OFFSET = 0x2102, REG_VGT_MULTI_PRIM_IB_RESET_INDX = 0x2103,
            REG_RB_COLOR_MASK = 0x2104, REG_RB_BLEND_RED = 0x2105,
            REG_RB_ALPHA_REF = 0x210E,
            REG_PA_CL_VPORT_XSCALE = 0x210F, REG_PA_CL_VPORT_XOFFSET = 0x2110, REG_PA_CL_VPORT_YSCALE = 0x2111,
            REG_PA_CL_VPORT_YOFFSET = 0x2112, REG_PA_CL_VPORT_ZSCALE = 0x2113, REG_PA_CL_VPORT_ZOFFSET = 0x2114,
            REG_RB_DEPTHCONTROL = 0x2200, REG_RB_BLENDCONTROL0 = 0x2201, REG_RB_COLORCONTROL = 0x2202,
            REG_SQ_PROGRAM_CNTL = 0x2180, REG_SQ_CONTEXT_MISC = 0x2181, REG_PA_CL_CLIP_CNTL = 0x2204, REG_PA_SU_SC_MODE_CNTL = 0x2205, REG_PA_CL_VTE_CNTL = 0x2206,
            REG_RB_MODECONTROL = 0x2208,
            REG_PA_SU_VTX_CNTL = 0x2302,
            REG_RB_COPY_CONTROL = 0x2318, REG_RB_COPY_DEST_BASE = 0x2319, REG_RB_COPY_DEST_PITCH = 0x231A,
            REG_RB_COPY_DEST_INFO = 0x231B, REG_RB_DEPTH_CLEAR = 0x231D, REG_RB_COLOR_CLEAR = 0x231E,
            REG_FETCH = 0x4800, REG_BOOL = 0x4900,
            REG_VS_CONST = 0x4000, REG_PS_CONST = 0x4400,
        };

        float F(const uint32_t* regs, uint32_t index)
        {
            float f;
            memcpy(&f, &regs[index], 4);
            return f;
        }

        // ---- device / frame ----
        ID3D12Device* s_device = nullptr;
        ID3D12CommandQueue* s_queue = nullptr;
        ComPtr<ID3D12CommandAllocator> s_allocator;
        bool s_listOpen = false;
        // Every command list of the frame is kept (closed) until the end-of-frame wait: with 60 fps on,
        // Swap executes them a second time to draw the in-between frame (see "60 fps" below).
        std::vector<ComPtr<ID3D12GraphicsCommandList>> s_listPool;
        size_t s_listUsed = 0;
        std::vector<ID3D12CommandList*> s_frameLists;
        ComPtr<ID3D12GraphicsCommandList> NextList()
        {
            if (s_listUsed == s_listPool.size())
            {
                ComPtr<ID3D12GraphicsCommandList> list;
                if (FAILED(s_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_allocator.Get(), nullptr, IID_PPV_ARGS(&list))))
                    return nullptr;
                list->Close();
                s_listPool.push_back(list);
            }
            return s_listPool[s_listUsed++];
        }

        // 60 fps: the in-between frame(s) are recorded while the real frame is recorded, into lists of their own
        // (one stream per in-between frame, each with its own allocator and pool). D3D12 does not allow executing a
        // command list again while its last execution is still running (debug layer error 553), so re-executing the
        // real lists needed a wait for the GPU; separate lists can be queued right behind the real frame. Every
        // command goes to all the lists (Recorder below) except the draw's vertex shader constants: each in-between
        // list reads its own copy, rewritten with the blended values once the frame is complete.
        constexpr uint32_t kMaxReplays = 3;
        struct ReplayStream
        {
            ComPtr<ID3D12CommandAllocator> allocator;
            std::vector<ComPtr<ID3D12GraphicsCommandList>> pool;
            size_t used = 0;
            std::vector<ID3D12CommandList*> lists; // closed lists of this frame, in order
        };
        ReplayStream s_replay[kMaxReplays];
        bool s_replayBroken = false; // an in-between list or constant copy could not be made: plain frame
        ID3D12GraphicsCommandList* NextReplayList(uint32_t k)
        {
            ReplayStream& r = s_replay[k];
            if (!r.allocator && FAILED(s_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&r.allocator))))
                return nullptr;
            if (r.used == r.pool.size())
            {
                ComPtr<ID3D12GraphicsCommandList> list;
                if (FAILED(s_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, r.allocator.Get(), nullptr, IID_PPV_ARGS(&list))))
                    return nullptr;
                list->Close();
                r.pool.push_back(list);
            }
            ID3D12GraphicsCommandList* list = r.pool[r.used++].Get();
            list->Reset(r.allocator.Get(), nullptr);
            return list;
        }

        // The frame's command recording: the real list and the in-between lists of the frame.
        struct Recorder
        {
            ID3D12GraphicsCommandList* real = nullptr;
            ID3D12GraphicsCommandList* replay[kMaxReplays] = {};
            uint32_t replays = 0;
            Recorder* operator->() { return this; }
            template <class F> void Each(F&& f)
            {
                f(real);
                for (uint32_t k = 0; k < replays; k++)
                    f(replay[k]);
            }
            // The draw's VS constants: the real ones, and each in-between list its own copy.
            void SetVsConstants(UINT param, D3D12_GPU_VIRTUAL_ADDRESS realAddress, const D3D12_GPU_VIRTUAL_ADDRESS* replayAddress)
            {
                real->SetGraphicsRootConstantBufferView(param, realAddress);
                for (uint32_t k = 0; k < replays; k++)
                    replay[k]->SetGraphicsRootConstantBufferView(param, replayAddress ? replayAddress[k] : realAddress);
            }
            void Close() { Each([&](ID3D12GraphicsCommandList* l) { l->Close(); }); }
            void ResourceBarrier(UINT n, const D3D12_RESOURCE_BARRIER* b) { Each([&](ID3D12GraphicsCommandList* l) { l->ResourceBarrier(n, b); }); }
            void SetGraphicsRootDescriptorTable(UINT p, D3D12_GPU_DESCRIPTOR_HANDLE h) { Each([&](ID3D12GraphicsCommandList* l) { l->SetGraphicsRootDescriptorTable(p, h); }); }
            void SetGraphicsRootSignature(ID3D12RootSignature* r) { Each([&](ID3D12GraphicsCommandList* l) { l->SetGraphicsRootSignature(r); }); }
            void SetPipelineState(ID3D12PipelineState* pso) { Each([&](ID3D12GraphicsCommandList* l) { l->SetPipelineState(pso); }); }
            void OMSetRenderTargets(UINT n, const D3D12_CPU_DESCRIPTOR_HANDLE* rt, BOOL single, const D3D12_CPU_DESCRIPTOR_HANDLE* ds)
            {
                Each([&](ID3D12GraphicsCommandList* l) { l->OMSetRenderTargets(n, rt, single, ds); });
            }
            void DrawInstanced(UINT a, UINT b, UINT c, UINT d) { Each([&](ID3D12GraphicsCommandList* l) { l->DrawInstanced(a, b, c, d); }); }
            void DrawIndexedInstanced(UINT a, UINT b, UINT c, INT d, UINT e) { Each([&](ID3D12GraphicsCommandList* l) { l->DrawIndexedInstanced(a, b, c, d, e); }); }
            void CopyTextureRegion(const D3D12_TEXTURE_COPY_LOCATION* dst, UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION* src, const D3D12_BOX* box)
            {
                Each([&](ID3D12GraphicsCommandList* l) { l->CopyTextureRegion(dst, x, y, z, src, box); });
            }
            void ClearRenderTargetView(D3D12_CPU_DESCRIPTOR_HANDLE rt, const FLOAT color[4], UINT n, const D3D12_RECT* rects)
            {
                Each([&](ID3D12GraphicsCommandList* l) { l->ClearRenderTargetView(rt, color, n, rects); });
            }
            void ClearDepthStencilView(D3D12_CPU_DESCRIPTOR_HANDLE ds, D3D12_CLEAR_FLAGS f, FLOAT d, UINT8 st, UINT n, const D3D12_RECT* rects)
            {
                Each([&](ID3D12GraphicsCommandList* l) { l->ClearDepthStencilView(ds, f, d, st, n, rects); });
            }
            void SetGraphicsRootConstantBufferView(UINT p, D3D12_GPU_VIRTUAL_ADDRESS a) { Each([&](ID3D12GraphicsCommandList* l) { l->SetGraphicsRootConstantBufferView(p, a); }); }
            void SetGraphicsRoot32BitConstants(UINT p, UINT n, const void* data, UINT offset)
            {
                Each([&](ID3D12GraphicsCommandList* l) { l->SetGraphicsRoot32BitConstants(p, n, data, offset); });
            }
            void RSSetViewports(UINT n, const D3D12_VIEWPORT* v) { Each([&](ID3D12GraphicsCommandList* l) { l->RSSetViewports(n, v); }); }
            void RSSetScissorRects(UINT n, const D3D12_RECT* r) { Each([&](ID3D12GraphicsCommandList* l) { l->RSSetScissorRects(n, r); }); }
            void IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY t) { Each([&](ID3D12GraphicsCommandList* l) { l->IASetPrimitiveTopology(t); }); }
            void IASetVertexBuffers(UINT s, UINT n, const D3D12_VERTEX_BUFFER_VIEW* v) { Each([&](ID3D12GraphicsCommandList* l) { l->IASetVertexBuffers(s, n, v); }); }
            void IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW* v) { Each([&](ID3D12GraphicsCommandList* l) { l->IASetIndexBuffer(v); }); }
            void SetDescriptorHeaps(UINT n, ID3D12DescriptorHeap* const* h) { Each([&](ID3D12GraphicsCommandList* l) { l->SetDescriptorHeaps(n, h); }); }
            void EndQuery(ID3D12QueryHeap* h, D3D12_QUERY_TYPE t, UINT i) { Each([&](ID3D12GraphicsCommandList* l) { l->EndQuery(h, t, i); }); }
            // Frame timestamps, a pair per list: the real list 0 (start) / 1 (end), in-between list k 2 + 2k / 3 + 2k.
            void Timestamp(ID3D12QueryHeap* h, UINT end)
            {
                real->EndQuery(h, D3D12_QUERY_TYPE_TIMESTAMP, end);
                for (uint32_t k = 0; k < replays; k++)
                    replay[k]->EndQuery(h, D3D12_QUERY_TYPE_TIMESTAMP, 2 + 2 * k + end);
            }
            void OMSetStencilRef(UINT r) { Each([&](ID3D12GraphicsCommandList* l) { l->OMSetStencilRef(r); }); }
            void OMSetBlendFactor(const FLOAT f[4]) { Each([&](ID3D12GraphicsCommandList* l) { l->OMSetBlendFactor(f); }); }
        };
        Recorder s_list;

        // Opens the in-between lists that go with a freshly opened real list (0 = none). All or none: on failure
        // the frame is marked broken (no in-between frame) and the opened ones are closed.
        void OpenReplayLists(uint32_t count)
        {
            s_list.replays = 0;
            for (uint32_t k = 0; k < count; k++)
            {
                ID3D12GraphicsCommandList* l = NextReplayList(k);
                if (!l)
                {
                    for (uint32_t j = 0; j < k; j++)
                        s_list.replay[j]->Close();
                    s_replayBroken = true;
                    LOGE("[gpu] 60 fps: could not create an in-between command list");
                    return;
                }
                s_list.replay[k] = l;
            }
            s_list.replays = count;
        }
        // 60 fps by interpolation (video option): live switch, and the resource states at the start of the
        // frame (first state seen by Transition) to put every resource back before the second execution.
        std::atomic<bool> s_fps60{ false };
        std::atomic<int> s_fpsTarget{ 30 }; // 30 (off), 60 or 120: in-between pictures per game frame 0, 1 or 3
        // GPU timestamps of the frame lists (0 = start, 1 = end), resolved after the real execution
        // (readback 0-1) and after the in-between one (readback 2-3).
        ComPtr<ID3D12QueryHeap> s_ipQueries;
        ComPtr<ID3D12Resource> s_ipReadback;
        bool s_ipQueryStarted = false; // this frame wrote timestamp 0 (the query heap is created on the first in-between frame)
        std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> s_frameStartStates;
        // Per draw of the frame: match key and its vertex shader constants in the upload ring (4 KB).
        // altKey: the same without the vertex fetch address (diagnostics: would a match without the address find a pair?).
        // replay[k]: the copy of the draw's VS constants read by in-between list k (upload ring; starts as the real
        // values, the blended ones are written over it); s_frameVs[index * 1024] holds a CPU copy of the real values
        // (reading the write-combined ring back is slow: ~5 ms a frame in the arena).
        struct DrawConstants { uint64_t key; uint64_t altKey; float* replay[kMaxReplays]; };
        std::vector<DrawConstants> s_drawConstants;
        std::vector<float> s_frameVs;
        bool s_failed = false;
        ComPtr<ID3D12RootSignature> s_rootSignature;
        ComPtr<ID3D12DescriptorHeap> s_srvHeap, s_samplerHeap, s_rtvHeap, s_dsvHeap;
        UINT s_srvIncrement = 0, s_samplerIncrement = 0, s_rtvIncrement = 0, s_dsvIncrement = 0;
        uint32_t s_srvNext = 3, s_samplerNext = 0, s_rtvNext = 0, s_dsvNext = 0;
        constexpr uint32_t kSrvHeapSize = 32768, kSamplerHeapSize = 2048, kRtvHeapSize = 1024, kDsvHeapSize = 256;
        // Upload ring (per frame; the frame is fully synchronized at Swap).
        ComPtr<ID3D12Resource> s_upload;
        uint8_t* s_uploadMapped = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS s_uploadGpu = 0;
        constexpr uint64_t kUploadSize = 192ull << 20;
        uint64_t s_uploadCursor = 0;
        std::unordered_map<uint64_t, D3D12_GPU_VIRTUAL_ADDRESS> s_vertexCache; // per frame
        // Persistent (upload-heap) copies of guest vertex buffers and converted streams. Frames are
        // fully synchronized, so a buffer can be rewritten in place when its contents change.
        struct PersistentBuffer
        {
            ComPtr<ID3D12Resource> resource; // own resource (buffers over kSlabMaxBlock only)
            int32_t sizeClass = -1;          // >= 0: a block of a shared slab (see SlabAlloc)
            bool Valid() const { return mapped != nullptr; }
            uint8_t* mapped = nullptr;
            D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
            uint64_t size = 0;
            uint64_t hash = 0;
            uint64_t frame = UINT64_MAX;
            // Buffers seen for the first time live in the per-frame upload ring; only buffers that
            // come back in a later frame get a committed resource (creating one costs ~1 ms, and
            // dynamic geometry lands at a new address every frame).
            bool seen = false;
            uint8_t* tmpCpu = nullptr;
            D3D12_GPU_VIRTUAL_ADDRESS tmpGpu = 0;
        };
        std::unordered_map<uint64_t, PersistentBuffer> s_persistent;
        uint64_t s_buffersCreated = 0; // statistics: committed buffers created since the last report

        ComPtr<ID3D12Resource> CreateUploadBuffer(uint64_t size, uint8_t*& mapped)
        {
            ComPtr<ID3D12Resource> r;
            D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_UPLOAD };
            D3D12_RESOURCE_DESC rd = {};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
            rd.Width = size;
            rd.Height = 1;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.SampleDesc.Count = 1;
            rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&r))))
                return nullptr;
            s_buffersCreated++;
            r->Map(0, nullptr, reinterpret_cast<void**>(&mapped));
            return r;
        }

        // Slab sub-allocator for persistent buffers: a committed resource per buffer cost ~0.8 ms
        // each and menus/arenas create 300-1500 small ones at once (1+ s stalls). Blocks are power-of-
        // two size classes (256 B .. 1 MB) carved from 8 MB slabs and recycled through per-class free
        // lists; a freed block is reusable from the next frame on (frames are fully synchronized, so
        // the GPU is done with it by then).
        constexpr uint64_t kSlabSize = 8ull << 20, kSlabMinBlock = 256, kSlabMaxBlock = 1ull << 20;
        constexpr int kSlabClasses = 13; // 256 << 12 = 1 MB
        struct SlabBlock { uint8_t* cpu; D3D12_GPU_VIRTUAL_ADDRESS gpu; };
        std::vector<ComPtr<ID3D12Resource>> s_slabs;
        uint8_t* s_slabCpu = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS s_slabGpu = 0;
        uint64_t s_slabCursor = kSlabSize;
        std::vector<SlabBlock> s_slabFree[kSlabClasses], s_slabPending[kSlabClasses];
        bool SlabAlloc(int sizeClass, SlabBlock& out)
        {
            if (!s_slabFree[sizeClass].empty())
            {
                out = s_slabFree[sizeClass].back();
                s_slabFree[sizeClass].pop_back();
                return true;
            }
            uint64_t blockSize = kSlabMinBlock << sizeClass;
            if (s_slabCursor + blockSize > kSlabSize)
            {
                uint8_t* cpu = nullptr;
                ComPtr<ID3D12Resource> slab = CreateUploadBuffer(kSlabSize, cpu);
                if (!slab)
                    return false;
                s_slabCpu = cpu;
                s_slabGpu = slab->GetGPUVirtualAddress();
                s_slabs.push_back(std::move(slab));
                s_slabCursor = 0;
            }
            out = { s_slabCpu + s_slabCursor, s_slabGpu + s_slabCursor };
            s_slabCursor += blockSize;
            return true;
        }
        // Gives back the storage of `b` (contents/hash kept). Own resources go to `dead` (released
        // off-thread) or are dropped right away.
        void ReleasePersistent(PersistentBuffer& b, std::vector<ComPtr<ID3D12Resource>>* dead = nullptr)
        {
            if (b.sizeClass >= 0)
                s_slabPending[b.sizeClass].push_back({ b.mapped, b.gpu });
            else if (b.resource && dead)
                dead->push_back(std::move(b.resource));
            b.resource.Reset();
            b.sizeClass = -1;
            b.mapped = nullptr;
            b.gpu = 0;
            b.size = 0;
        }
        void SlabEndFrame()
        {
            for (int c = 0; c < kSlabClasses; c++)
            {
                s_slabFree[c].insert(s_slabFree[c].end(), s_slabPending[c].begin(), s_slabPending[c].end());
                s_slabPending[c].clear();
            }
        }

        bool EnsurePersistent(PersistentBuffer& b, uint64_t size)
        {
            if (b.Valid() && b.size >= size)
                return true;
            ReleasePersistent(b);
            b = {};
            size = std::max<uint64_t>((size + 255) & ~uint64_t(255), kSlabMinBlock);
            if (size <= kSlabMaxBlock)
            {
                int sizeClass = 0;
                while ((kSlabMinBlock << sizeClass) < size)
                    sizeClass++;
                SlabBlock block;
                if (!SlabAlloc(sizeClass, block))
                    return false;
                b.sizeClass = sizeClass;
                b.mapped = block.cpu;
                b.gpu = block.gpu;
                b.size = kSlabMinBlock << sizeClass;
                return true;
            }
            b.resource = CreateUploadBuffer(size, b.mapped);
            if (!b.resource)
                return false;
            b.gpu = b.resource->GetGPUVirtualAddress();
            b.size = size;
            return true;
        }
        uint64_t s_frame = 0;
        std::shared_ptr<const std::vector<uint8_t>> s_rectGs;

        // Statistics
        struct Stats { uint64_t draws, drawn, noShader, noTarget, noPipeline, resolves, clears, textures, uploads; } s_stats{};

        // Profiling (milliseconds accumulated per category, logged with the frame statistics).
        double s_time[10] = {};
        uint64_t s_count[4] = {};
        const char* kTimeNames[6] = { "draw", "shaders", "textures", "vertices", "pipeline", "swap" };
        struct ScopedTimer
        {
            int category;
            LARGE_INTEGER start;
            explicit ScopedTimer(int c) : category(c) { QueryPerformanceCounter(&start); }
            ~ScopedTimer()
            {
                LARGE_INTEGER end, freq;
                QueryPerformanceCounter(&end);
                QueryPerformanceFrequency(&freq);
                s_time[category] += double(end.QuadPart - start.QuadPart) * 1000.0 / double(freq.QuadPart);
            }
        };

        // Diagnostics: BAKUGAN_NATIVE_LOG_FRAMES="a-b" logs every draw of frames a..b.
        uint64_t s_logFrom = UINT64_MAX, s_logTo = 0;
        bool s_logFrame = false;
        double s_logAtSeconds = -1.0; // BAKUGAN_NATIVE_LOG_AT=<seconds since start>: log one frame
        ULONGLONG s_startTick = GetTickCount64();
        void InitLogRange()
        {
            if (const char* at = getenv("BAKUGAN_NATIVE_LOG_AT"))
                s_logAtSeconds = atof(at);
            if (const char* v = getenv("BAKUGAN_NATIVE_LOG_FRAMES"))
            {
                unsigned long long a = 0, b = 0;
                if (sscanf(v, "%llu-%llu", &a, &b) == 2) { s_logFrom = a; s_logTo = b; }
            }
        }
#define DLOG(...) do { if (s_logFrame) LOGI(__VA_ARGS__); } while (0)

        struct Alloc { uint8_t* cpu; D3D12_GPU_VIRTUAL_ADDRESS gpu; uint64_t offset; };
        bool UploadAlloc(uint64_t size, uint64_t alignment, Alloc& out)
        {
            uint64_t start = (s_uploadCursor + alignment - 1) & ~(alignment - 1);
            if (start + size > kUploadSize)
                return false;
            s_uploadCursor = start + size;
            out = { s_uploadMapped + start, s_uploadGpu + start, start };
            return true;
        }

        D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle(ID3D12DescriptorHeap* heap, UINT increment, uint32_t index)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += SIZE_T(index) * increment;
            return h;
        }

        // ---- resource state tracking ----
        std::unordered_map<ID3D12Resource*, D3D12_RESOURCE_STATES> s_states;
        void Transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES state)
        {
            auto it = s_states.find(resource);
            D3D12_RESOURCE_STATES before = it == s_states.end() ? D3D12_RESOURCE_STATE_COMMON : it->second;
            if (before == state)
                return;
            s_frameStartStates.try_emplace(resource, before);
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = resource;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = before;
            b.Transition.StateAfter = state;
            s_list->ResourceBarrier(1, &b);
            s_states[resource] = state;
        }

        bool CreateRootSignature()
        {
            D3D12_DESCRIPTOR_RANGE ranges[4] = {};
            for (int i = 0; i < 3; i++)
            {
                ranges[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                ranges[i].NumDescriptors = UINT_MAX;
                ranges[i].BaseShaderRegister = 0;
                ranges[i].RegisterSpace = UINT(i);
                ranges[i].OffsetInDescriptorsFromTableStart = 0;
            }
            ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
            ranges[3].NumDescriptors = UINT_MAX;
            ranges[3].RegisterSpace = 3;
            D3D12_ROOT_PARAMETER params[7] = {};
            for (int i = 0; i < 3; i++)
            {
                params[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
                params[i].Descriptor.ShaderRegister = UINT(i);
                params[i].Descriptor.RegisterSpace = 4;
                params[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            }
            for (int i = 0; i < 4; i++)
            {
                params[3 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[3 + i].DescriptorTable.NumDescriptorRanges = 1;
                params[3 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
                params[3 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
            }
            D3D12_ROOT_SIGNATURE_DESC desc = {};
            desc.NumParameters = 7;
            desc.pParameters = params;
            desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
            ComPtr<ID3DBlob> blob, error;
            if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
            {
                LOGE("[gpu] root signature: %s", error ? (const char*)error->GetBufferPointer() : "?");
                return false;
            }
            return SUCCEEDED(s_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&s_rootSignature)));
        }

        // Geometry shader expanding Xenos rectangle lists (3 vertices -> parallelogram).
        const char* kRectGs = R"(
struct V
{
    float4 pos : SV_Position;
    float4 t0 : TEXCOORD0; float4 t1 : TEXCOORD1; float4 t2 : TEXCOORD2; float4 t3 : TEXCOORD3;
    float4 t4 : TEXCOORD4; float4 t5 : TEXCOORD5; float4 t6 : TEXCOORD6; float4 t7 : TEXCOORD7;
    float4 t8 : TEXCOORD8; float4 t9 : TEXCOORD9; float4 t10 : TEXCOORD10; float4 t11 : TEXCOORD11;
    float4 t12 : TEXCOORD12; float4 t13 : TEXCOORD13; float4 t14 : TEXCOORD14; float4 t15 : TEXCOORD15;
    float4 c0 : COLOR0; float4 c1 : COLOR1; float4 f0 : FOG0; float4 d0 : DEPTH0; float4 p0 : POSITION0;
};
V Combine(V a, V b, V c) // a + b - c
{
    V r;
    r.pos = a.pos + b.pos - c.pos;
    r.t0 = a.t0 + b.t0 - c.t0; r.t1 = a.t1 + b.t1 - c.t1; r.t2 = a.t2 + b.t2 - c.t2; r.t3 = a.t3 + b.t3 - c.t3;
    r.t4 = a.t4 + b.t4 - c.t4; r.t5 = a.t5 + b.t5 - c.t5; r.t6 = a.t6 + b.t6 - c.t6; r.t7 = a.t7 + b.t7 - c.t7;
    r.t8 = a.t8 + b.t8 - c.t8; r.t9 = a.t9 + b.t9 - c.t9; r.t10 = a.t10 + b.t10 - c.t10; r.t11 = a.t11 + b.t11 - c.t11;
    r.t12 = a.t12 + b.t12 - c.t12; r.t13 = a.t13 + b.t13 - c.t13; r.t14 = a.t14 + b.t14 - c.t14; r.t15 = a.t15 + b.t15 - c.t15;
    r.c0 = a.c0 + b.c0 - c.c0; r.c1 = a.c1 + b.c1 - c.c1; r.f0 = a.f0 + b.f0 - c.f0; r.d0 = a.d0 + b.d0 - c.d0; r.p0 = a.p0 + b.p0 - c.p0;
    return r;
}
[maxvertexcount(4)]
void main(triangle V v[3], inout TriangleStream<V> s)
{
    // The corner with the right angle is the one opposite the 4th vertex.
    float2 p0 = v[0].pos.xy / v[0].pos.w, p1 = v[1].pos.xy / v[1].pos.w, p2 = v[2].pos.xy / v[2].pos.w;
    float d0 = abs(dot(p1 - p0, p2 - p0)), d1 = abs(dot(p0 - p1, p2 - p1)), d2 = abs(dot(p0 - p2, p1 - p2));
    uint i = d0 <= d1 && d0 <= d2 ? 0 : (d1 <= d2 ? 1 : 2);
    uint j = (i + 1) % 3, k = (i + 2) % 3;
    s.Append(v[j]);
    s.Append(v[i]);
    s.Append(v[k]);
    s.Append(Combine(v[j], v[k], v[i]));
}
)";

        void PipelineLibraryInit(); // pipelines section below

        bool Initialize()
        {
            static bool done = false;
            if (done)
                return !s_failed;
            done = true;
            InitLogRange();
            s_device = detail::PresenterDevice();
            s_queue = detail::PresenterQueue();
            if (!s_device || !s_queue)
            {
                s_failed = true;
                return false;
            }
            PipelineLibraryInit();
            bool ok = SUCCEEDED(s_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_allocator)));
            if (ok)
            {
                ComPtr<ID3D12GraphicsCommandList> first = NextList();
                s_list.real = first.Get(); // owned by s_listPool
                ok = s_list.real != nullptr;
            }
            auto heap = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count, bool visible, ComPtr<ID3D12DescriptorHeap>& out) {
                D3D12_DESCRIPTOR_HEAP_DESC d = {};
                d.Type = type;
                d.NumDescriptors = count;
                d.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
                return SUCCEEDED(s_device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&out)));
            };
            ok = ok && heap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvHeapSize, true, s_srvHeap) &&
                 heap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerHeapSize, true, s_samplerHeap) &&
                 heap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvHeapSize, false, s_rtvHeap) &&
                 heap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvHeapSize, false, s_dsvHeap);
            if (ok)
            {
                s_srvIncrement = s_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
                s_samplerIncrement = s_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
                s_rtvIncrement = s_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
                s_dsvIncrement = s_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
                // Null descriptors: 0 = 2D, 1 = 3D, 2 = cube.
                D3D12_SHADER_RESOURCE_VIEW_DESC nd = {};
                nd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
                nd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                nd.Texture2D.MipLevels = 1;
                s_device->CreateShaderResourceView(nullptr, &nd, CpuHandle(s_srvHeap.Get(), s_srvIncrement, 0));
                nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
                nd.Texture3D.MipLevels = 1;
                s_device->CreateShaderResourceView(nullptr, &nd, CpuHandle(s_srvHeap.Get(), s_srvIncrement, 1));
                nd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                nd.TextureCube.MipLevels = 1;
                s_device->CreateShaderResourceView(nullptr, &nd, CpuHandle(s_srvHeap.Get(), s_srvIncrement, 2));
            }
            ok = ok && CreateRootSignature();
            if (ok)
            {
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_UPLOAD };
                D3D12_RESOURCE_DESC rd = {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                rd.Width = kUploadSize;
                rd.Height = 1;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.SampleDesc.Count = 1;
                rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                ok = SUCCEEDED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&s_upload)));
                if (ok)
                {
                    s_upload->Map(0, nullptr, reinterpret_cast<void**>(&s_uploadMapped));
                    s_uploadGpu = s_upload->GetGPUVirtualAddress();
                }
            }
            if (ok)
            {
                s_rectGs = CompileHlslProfile(kRectGs, L"gs_6_0");
                if (!s_rectGs)
                    LOGE("[gpu] rectangle list geometry shader failed to compile");
            }
            if (!ok)
            {
                LOGE("[gpu] native renderer initialization failed");
                s_failed = true;
            }
            else
                LOGI("[gpu] native renderer ready");
            return ok;
        }

        // Resources dropped mid-frame stay alive until the end-of-frame GPU wait.
        std::vector<ComPtr<ID3D12Resource>> s_retired;

        // Submits what was recorded so far so the GPU works while the rest of the frame is recorded.
        // Safe within a frame: the upload ring only grows and persistent buffers are updated before
        // their first use in the frame; the allocator is reset only after the end-of-frame wait.
        uint32_t s_drawsSinceFlush = 0;
        void FlushMidFrame()
        {
            if (!s_listOpen)
                return;
            s_list->Close();
            ID3D12CommandList* lists[] = { s_list.real };
            s_queue->ExecuteCommandLists(1, lists);
            s_frameLists.push_back(s_list.real);
            uint32_t replays = s_list.replays;
            for (uint32_t k = 0; k < replays; k++)
                s_replay[k].lists.push_back(s_list.replay[k]);
            ComPtr<ID3D12GraphicsCommandList> next = NextList();
            if (next)
                s_list.real = next.Get();
            else
            {
                // Out of memory for a new list: reuse this one (the frame can no longer be re-executed).
                s_frameLists.clear();
                s_frameLists.push_back(nullptr);
            }
            s_list.real->Reset(s_allocator.Get(), nullptr);
            OpenReplayLists(replays);
            ID3D12DescriptorHeap* heaps[] = { s_srvHeap.Get(), s_samplerHeap.Get() };
            s_list->SetDescriptorHeaps(2, heaps);
            s_list->SetGraphicsRootSignature(s_rootSignature.Get());
            s_drawsSinceFlush = 0;
        }

        void WaitReplayDone(); // the last frame may still be on the GPU (presented without waiting; defined with InterpolatedFrame)
        uint32_t ReplaysWanted(); // in-between frames to record this frame (defined with InterpolatedFrame)

        void ApplyRenderScale();

        void BeginFrame()
        {
            if (s_listOpen)
                return;
            WaitReplayDone(); // its lists, constants and retired resources are reused below
            s_retired.clear(); // the previous frame is done on the GPU (WaitReplayDone)
            ApplyRenderScale();
            s_allocator->Reset();
            s_listUsed = 0;
            s_frameLists.clear();
            s_frameStartStates.clear();
            s_drawConstants.clear();
            s_frameVs.clear();
            if (ComPtr<ID3D12GraphicsCommandList> first = NextList())
                s_list.real = first.Get();
            s_list.real->Reset(s_allocator.Get(), nullptr);
            s_replayBroken = false;
            uint32_t replays = ReplaysWanted();
            for (uint32_t k = 0; k < kMaxReplays; k++)
            {
                s_replay[k].lists.clear();
                s_replay[k].used = 0;
                if (k < replays && s_replay[k].allocator)
                    s_replay[k].allocator->Reset(); // the GPU is done with the last frame (WaitReplayDone)
            }
            OpenReplayLists(replays);
            ID3D12DescriptorHeap* heaps[] = { s_srvHeap.Get(), s_samplerHeap.Get() };
            s_list->SetDescriptorHeaps(2, heaps);
            s_list->SetGraphicsRootSignature(s_rootSignature.Get());
            s_listOpen = true;
            detail::GpuTimestamp(s_list.real, 0); // GPU frame time: start of the title's frame
            s_ipQueryStarted = s_ipQueries && s_fps60.load(std::memory_order_relaxed);
            if (s_ipQueryStarted)
                s_list.Timestamp(s_ipQueries.Get(), 0);
        }

        // ---- render targets ----
        struct RenderTarget
        {
            ComPtr<ID3D12Resource> resource;
            uint32_t width = 0, height = 0;           // host texture (guest size x internal scale)
            uint32_t guestWidth = 0, guestRows = 0;   // EDRAM sample grid: pitch and rows the surface can span
            uint32_t allocatedRows = 0;               // guest rows backed by the texture (scaled: grown on demand)
            uint32_t scale4 = 4;
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            uint32_t view = 0;     // RTV or DSV index
            uint32_t depthSrv = 0; // SRV used by resolve blits (depth plane for depth targets; 0 = not created)
            bool depth = false;
            uint64_t lastUse = 0;
        };

        // ---- internal resolution ([graphics] render_scale) ----
        // Every EDRAM render target, viewport, scissor and resolve is S times the console's size (x4 units:
        // 4 = 1x, 6 = 1.5x, 8 = 2x, 12 = 3x, 16 = 4x). Resolved textures keep their scale and hand it to the
        // shaders in the descriptor index (bits 20+), so texel offsets stay in console texels. A new scale takes
        // effect at the next frame start (render targets are recreated).
        std::atomic<uint32_t> s_scaleRequest{ 4 };
        uint32_t s_scale4 = 4;
        constexpr uint32_t kMaxTextureSize = 16384; // D3D12 limit
        uint32_t Scaled(uint32_t v, uint32_t scale4) { return (v * scale4 + 2) / 4; }
        LONG ScaledEdge(LONG v, uint32_t scale4) { return LONG((int64_t(v) * scale4 + 2) / 4); }
        std::map<uint64_t, std::unique_ptr<RenderTarget>> s_targets; // (base, pitch, format, depth)
        // Most recent target written per EDRAM base (resolves pick it regardless of format/pitch).
        std::unordered_map<uint32_t, RenderTarget*> s_lastByBase;

        DXGI_FORMAT ColorTargetFormat(uint32_t format)
        {
            switch (format)
            {
            case 0: case 1: return DXGI_FORMAT_R8G8B8A8_UNORM;
            case 2: case 10: return DXGI_FORMAT_R10G10B10A2_UNORM;
            case 3: case 12: case 5: case 7: return DXGI_FORMAT_R16G16B16A16_FLOAT;
            case 4: case 6: return DXGI_FORMAT_R16G16_FLOAT;
            case 14: return DXGI_FORMAT_R32_FLOAT;
            case 15: return DXGI_FORMAT_R32G32_FLOAT;
            default: return DXGI_FORMAT_R8G8B8A8_UNORM;
            }
        }

        bool AllocateTarget(RenderTarget& rt, uint32_t rows);
        std::vector<uint32_t> s_freeRtv, s_freeDsv, s_freeSrv; // views of render targets dropped by a scale change

        RenderTarget* GetTarget(uint32_t base, uint32_t pitch, DXGI_FORMAT format, bool depth)
        {
            if (!pitch)
                return nullptr;
            pitch = std::min<uint32_t>(pitch, 4096);
            uint64_t key = uint64_t(base) | (uint64_t(pitch) << 13) | (uint64_t(format) << 27) | (uint64_t(depth) << 40);
            auto it = s_targets.find(key);
            if (it != s_targets.end())
                return it->second.get();
            auto rt = std::make_unique<RenderTarget>();
            uint32_t tilesPerRow = (pitch + 79) / 80;
            rt->guestWidth = pitch;
            rt->guestRows = std::min<uint32_t>(4096, (2048 / std::max<uint32_t>(tilesPerRow, 1)) * 16);
            rt->scale4 = s_scale4;
            rt->format = format;
            rt->depth = depth;
            std::vector<uint32_t>& freeViews = depth ? s_freeDsv : s_freeRtv;
            if (!freeViews.empty())
            {
                rt->view = freeViews.back();
                freeViews.pop_back();
            }
            else if (depth ? s_dsvNext >= kDsvHeapSize : s_rtvNext >= kRtvHeapSize)
                return nullptr;
            else
                rt->view = depth ? s_dsvNext++ : s_rtvNext++;
            if (!s_freeSrv.empty())
            {
                rt->depthSrv = s_freeSrv.back(); // written by AllocateTarget
                s_freeSrv.pop_back();
            }
            // 1x: the whole EDRAM span at once (as always). Scaled: only the rows in use, grown on demand
            // (EnsureRows), since the full span at 4x would take gigabytes.
            if (!AllocateTarget(*rt, s_scale4 == 4 ? rt->guestRows : std::min<uint32_t>(rt->guestRows, 256)))
                return nullptr;
            LOGI("[gpu] render target %s base=%u pitch=%u %ux%u format=%u", depth ? "depth" : "color", base, pitch, rt->width, rt->height, uint32_t(format));
            RenderTarget* result = rt.get();
            s_targets[key] = std::move(rt);
            return result;
        }

        // (Re)creates the texture of `rt` for `rows` guest rows; the old texture's contents are copied over
        // (color; depth starts cleared: D3D12 copies depth only as whole subresources).
        bool AllocateTarget(RenderTarget& rt, uint32_t rows)
        {
            uint32_t width = std::min(Scaled(rt.guestWidth, rt.scale4), kMaxTextureSize);
            uint32_t height = std::min(Scaled(rows, rt.scale4), kMaxTextureSize);
            D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd = {};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = width;
            rd.Height = height;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = rt.depth ? DXGI_FORMAT_R32G8X24_TYPELESS : rt.format; // depth: also sampled by depth resolves
            rd.SampleDesc.Count = 1;
            rd.Flags = rt.depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            D3D12_CLEAR_VALUE clear = {};
            clear.Format = rt.format;
            if (rt.depth)
                clear.DepthStencil.Depth = 1.0f;
            D3D12_RESOURCE_STATES initial = rt.depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET;
            ComPtr<ID3D12Resource> resource;
            if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, initial, &clear, IID_PPV_ARGS(&resource))))
            {
                LOGE("[gpu] render target %ux%u could not be created (video memory?)", width, height);
                return false;
            }
            s_states[resource.Get()] = initial;
            if (rt.depth)
            {
                D3D12_DEPTH_STENCIL_VIEW_DESC dsvDesc = {};
                dsvDesc.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
                dsvDesc.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
                s_device->CreateDepthStencilView(resource.Get(), &dsvDesc, CpuHandle(s_dsvHeap.Get(), s_dsvIncrement, rt.view));
                if (rt.resource) // grown
                    s_list->ClearDepthStencilView(CpuHandle(s_dsvHeap.Get(), s_dsvIncrement, rt.view), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
            }
            else
            {
                s_device->CreateRenderTargetView(resource.Get(), nullptr, CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, rt.view));
                // New color targets start black (EDRAM contents are undefined anyway).
                float black[4] = { 0, 0, 0, 0 };
                s_list->ClearRenderTargetView(CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, rt.view), black, 0, nullptr);
                if (rt.resource)
                {
                    Transition(rt.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
                    Transition(resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
                    D3D12_TEXTURE_COPY_LOCATION dst = {};
                    dst.pResource = resource.Get();
                    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    D3D12_TEXTURE_COPY_LOCATION src = {};
                    src.pResource = rt.resource.Get();
                    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    D3D12_BOX box = { 0, 0, 0, std::min(rt.width, width), std::min(rt.height, height), 1 };
                    s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                }
            }
            if (rt.resource)
            {
                s_retired.push_back(rt.resource);
                // Grown: shader-visible descriptors are read when the GPU executes, so commands already recorded
                // this frame keep the old SRV (old texture) and later ones get a new one.
                if (rt.depthSrv)
                    rt.depthSrv = s_srvNext < kSrvHeapSize ? s_srvNext++ : 0;
            }
            rt.resource = resource;
            rt.width = width;
            rt.height = height;
            rt.allocatedRows = rows;
            if (rt.depthSrv)
            {
                D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
                sd.Format = rt.depth ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : rt.format;
                sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                sd.Texture2D.MipLevels = 1;
                s_device->CreateShaderResourceView(resource.Get(), &sd, CpuHandle(s_srvHeap.Get(), s_srvIncrement, rt.depthSrv));
            }
            return true;
        }

        // At the start of a frame: a new internal resolution drops every render target (recreated at the new
        // size by the next draws; the title clears and redraws its surfaces every frame). Resolved textures keep
        // their own scale until resolved again.
        void ApplyRenderScale()
        {
            uint32_t want = s_scaleRequest.load(std::memory_order_relaxed);
            if (want == s_scale4)
                return;
            LOGI("[gpu] internal resolution %.1fx -> %.1fx", s_scale4 / 4.0, want / 4.0);
            s_scale4 = want;
            for (auto& [key, rt] : s_targets)
            {
                s_retired.push_back(rt->resource);
                s_states.erase(rt->resource.Get());
                (rt->depth ? s_freeDsv : s_freeRtv).push_back(rt->view);
                if (rt->depthSrv)
                    s_freeSrv.push_back(rt->depthSrv);
            }
            s_targets.clear();
            s_lastByBase.clear();
        }

        // Scaled targets: makes sure the texture backs guest rows [0, rows) (grown in steps of 256 rows).
        void EnsureRows(RenderTarget* rt, uint32_t rows)
        {
            if (!rt)
                return;
            rows = std::min(rows, rt->guestRows);
            if (rows <= rt->allocatedRows)
                return;
            uint32_t grown = std::min(rt->guestRows, (rows + 255) & ~255u);
            uint32_t oldW = rt->width, oldH = rt->height;
            if (AllocateTarget(*rt, grown))
                LOGI("[gpu] render target %s pitch=%u grows %ux%u -> %ux%u", rt->depth ? "depth" : "color", rt->guestWidth, oldW, oldH, rt->width, rt->height);
        }

        // ---- resolve blit: destination pixel (x, y) <- source sample (x * sx, y * sy) ----
        // Host render targets are laid out on the EDRAM sample grid; resolving an MSAA surface
        // reads one sample per pixel (2x: 1x2 samples per pixel, 4x: 2x2).
        ComPtr<ID3D12RootSignature> s_blitRoot;
        std::shared_ptr<const std::vector<uint8_t>> s_blitVs, s_blitPs;
        std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>> s_blitPso; // by RTV format
        const char* kBlitVs = "float4 main(uint id : SV_VertexID) : SV_Position { float2 uv = float2((id << 1) & 2, id & 2); return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); }";
        // Scaled resolve: pixel <- sample grid (x*s.x + o.x .. + n.x-1, y*s.y + o.y .. + n.y-1), averaged
        // (RB_COPY_CONTROL copy_sample_select: one sample, or the mean of 2 or 4 like the hardware).
        const char* kBlitPs = "Texture2D<float4> t : register(t0); cbuffer C : register(b0) { uint2 s; uint2 o; uint2 n; };"
                              "float4 main(float4 p : SV_Position) : SV_Target { int2 b = int2(p.xy) * int2(s) + int2(o); float4 c = 0;"
                              "for (uint y = 0; y < n.y; y++) for (uint x = 0; x < n.x; x++) c += t.Load(int3(b + int2(x, y), 0));"
                              "return c / float(n.x * n.y); }";

        ID3D12PipelineState* BlitPso(std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>>& cache,
                                     const std::shared_ptr<const std::vector<uint8_t>>& ps, DXGI_FORMAT format);

        ID3D12PipelineState* GetBlitPso(DXGI_FORMAT format)
        {
            auto it = s_blitPso.find(uint32_t(format));
            if (it != s_blitPso.end())
                return it->second.Get();
            if (!s_blitRoot)
            {
                D3D12_DESCRIPTOR_RANGE range = {};
                range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                range.NumDescriptors = 1;
                D3D12_ROOT_PARAMETER params[2] = {};
                params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[0].DescriptorTable.NumDescriptorRanges = 1;
                params[0].DescriptorTable.pDescriptorRanges = &range;
                params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
                params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                params[1].Constants.Num32BitValues = 6;
                params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
                D3D12_STATIC_SAMPLER_DESC linear = {};
                linear.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR; // s0: anti-aliasing pass
                linear.AddressU = linear.AddressV = linear.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                linear.MaxLOD = D3D12_FLOAT32_MAX;
                linear.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
                D3D12_ROOT_SIGNATURE_DESC desc = {};
                desc.NumParameters = 2;
                desc.pParameters = params;
                desc.NumStaticSamplers = 1;
                desc.pStaticSamplers = &linear;
                ComPtr<ID3DBlob> blob, error;
                if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
                    FAILED(s_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&s_blitRoot))))
                    return nullptr;
                s_blitVs = CompileHlslProfile(kBlitVs, L"vs_6_0");
                s_blitPs = CompileHlslProfile(kBlitPs, L"ps_6_0");
            }
            return BlitPso(s_blitPso, s_blitPs, format);
        }

        // Builds (once per RTV format) a fullscreen-triangle PSO with the blit root signature.
        ID3D12PipelineState* BlitPso(std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>>& cache,
                                     const std::shared_ptr<const std::vector<uint8_t>>& ps, DXGI_FORMAT format)
        {
            auto it = cache.find(uint32_t(format));
            if (it != cache.end())
                return it->second.Get();
            if (!s_blitRoot || !s_blitVs || !ps)
                return nullptr;
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = s_blitRoot.Get();
            d.VS = { s_blitVs->data(), s_blitVs->size() };
            d.PS = { ps->data(), ps->size() };
            d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            d.SampleMask = UINT_MAX;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            d.NumRenderTargets = 1;
            d.RTVFormats[0] = format;
            d.SampleDesc.Count = 1;
            ComPtr<ID3D12PipelineState> pso;
            if (FAILED(s_device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso))))
                return nullptr;
            cache[uint32_t(format)] = pso;
            return pso.Get();
        }

        // ---- 3D scene anti-aliasing ([graphics] aa = 1: FXAA, 2: SMAA) ----
        // Post-process on the resolved 3D scene, before the title draws its HUD on top (text stays sharp).
        // Edge-directed filter: luma edges, search along the edge for its ends, blend across it by the
        // pixel's position on the edge, plus a sub-pixel term for thin features.
        std::atomic<int> s_aaMode{ 0 };
        const char* kFxaaPs = R"(
Texture2D<float4> t : register(t0);
SamplerState s : register(s0);
cbuffer C : register(b0) { float2 rcp; float threshold; float thresholdMin; float subpixel; float unused; };
float Luma(float2 uv) { return dot(t.SampleLevel(s, uv, 0).rgb, float3(0.299, 0.587, 0.114)); }
float4 main(float4 p : SV_Position) : SV_Target
{
    float2 uv = p.xy * rcp;
    float4 center = t.SampleLevel(s, uv, 0);
    float lM = dot(center.rgb, float3(0.299, 0.587, 0.114));
    float lN = Luma(uv + float2(0, -rcp.y)), lS = Luma(uv + float2(0, rcp.y));
    float lW = Luma(uv + float2(-rcp.x, 0)), lE = Luma(uv + float2(rcp.x, 0));
    float lMax = max(lM, max(max(lN, lS), max(lW, lE)));
    float lMin = min(lM, min(min(lN, lS), min(lW, lE)));
    float range = lMax - lMin;
    if (range < max(thresholdMin, lMax * threshold))
        return center;
    if (unused > 0.5)
        return float4(1, 0, 1, center.a); // BAKUGAN_AA_DEBUG: pixels the filter works on
    float lNW = Luma(uv - rcp), lSE = Luma(uv + rcp);
    float lNE = Luma(uv + float2(rcp.x, -rcp.y)), lSW = Luma(uv + float2(-rcp.x, rcp.y));
    // Sub-pixel aliasing: how much the pixel differs from its neighbourhood.
    float average = (2.0 * (lN + lS + lW + lE) + lNW + lNE + lSW + lSE) / 12.0;
    float sub = smoothstep(0.0, 1.0, saturate(abs(average - lM) / range));
    sub = sub * sub * subpixel;
    // Edge direction.
    float horizontalEdge = abs(lNW + lNE - 2.0 * lN) + 2.0 * abs(lW + lE - 2.0 * lM) + abs(lSW + lSE - 2.0 * lS);
    float verticalEdge = abs(lNW + lSW - 2.0 * lW) + 2.0 * abs(lN + lS - 2.0 * lM) + abs(lNE + lSE - 2.0 * lE);
    bool horizontal = horizontalEdge >= verticalEdge;
    float l1 = horizontal ? lN : lW, l2 = horizontal ? lS : lE;
    float g1 = abs(l1 - lM), g2 = abs(l2 - lM);
    float stepLength = horizontal ? rcp.y : rcp.x;
    float edgeLuma;
    if (g1 >= g2) { stepLength = -stepLength; edgeLuma = 0.5 * (l1 + lM); }
    else edgeLuma = 0.5 * (l2 + lM);
    float gradient = 0.25 * max(g1, g2);
    float2 edgeUv = uv;
    if (horizontal) edgeUv.y += 0.5 * stepLength; else edgeUv.x += 0.5 * stepLength;
    // Walk both ways along the edge until the luma leaves it.
    float2 dir = horizontal ? float2(rcp.x, 0) : float2(0, rcp.y);
    float2 uv1 = edgeUv - dir, uv2 = edgeUv + dir;
    float e1 = Luma(uv1) - edgeLuma, e2 = Luma(uv2) - edgeLuma;
    bool done1 = abs(e1) >= gradient, done2 = abs(e2) >= gradient;
    const float steps[10] = { 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0 };
    [unroll] for (int i = 0; i < 10; i++)
    {
        if (done1 && done2) break;
        if (!done1) { uv1 -= dir * steps[i]; e1 = Luma(uv1) - edgeLuma; done1 = abs(e1) >= gradient; }
        if (!done2) { uv2 += dir * steps[i]; e2 = Luma(uv2) - edgeLuma; done2 = abs(e2) >= gradient; }
    }
    float d1 = horizontal ? uv.x - uv1.x : uv.y - uv1.y;
    float d2 = horizontal ? uv2.x - uv.x : uv2.y - uv.y;
    bool nearer1 = d1 < d2;
    float edgeLength = max(d1 + d2, 1e-6);
    float offset = 0.5 - min(d1, d2) / edgeLength;
    // Blend only on the side where the luma variation is consistent with this pixel.
    bool centerSmaller = lM < edgeLuma;
    bool good = ((nearer1 ? e1 : e2) < 0.0) != centerSmaller;
    offset = max(good ? offset : 0.0, sub);
    float2 finalUv = uv;
    if (horizontal) finalUv.y += offset * stepLength; else finalUv.x += offset * stepLength;
    return float4(t.SampleLevel(s, finalUv, 0).rgb, center.a);
}
)";
        std::shared_ptr<const std::vector<uint8_t>> s_fxaaPs;
        std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>> s_fxaaPso;
        struct AaTemp { ComPtr<ID3D12Resource> resource; uint32_t width = 0, height = 0; DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN; uint32_t srv = 0; };
        AaTemp s_aaTemp;
        uint64_t s_aaFrame = ~0ull; // frame of the last anti-aliased resolve (one per frame: the 3D scene)
        uint64_t s_aaApplied = 0;

        // ---- SMAA 1x (third_party/smaa, MIT; [graphics] aa = 2) ----
        // Three passes on the scene copy: luma edges -> blending weights (area/search tables) ->
        // neighborhood blending back into the target. SMAA.hlsl is embedded as text (CMake) and compiled
        // with our own texture macros (SMAA_CUSTOM_SL: its HLSL 4 path declares samplers with Effects syntax).
        const char* kSmaaPrefix = R"(
#define SMAA_CUSTOM_SL 1
#define SMAA_PRESET_HIGH 1
cbuffer C : register(b0) { float4 rtMetrics; };
#define SMAA_RT_METRICS rtMetrics
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAASample(tex, coord) tex.Sample(LinearSampler, coord)
#define SMAASamplePoint(tex, coord) tex.Sample(PointSampler, coord)
#define SMAASampleOffset(tex, coord, offset) tex.Sample(LinearSampler, coord, offset)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
#define SMAATexture2DMS2(tex) Texture2DMS<float4, 2> tex
#define SMAALoad(tex, pos, sample) tex.Load(pos, sample)
#define SMAAGather(tex, coord) tex.Gather(LinearSampler, coord, 0)
)";
        const char* kSmaaPasses = R"(
Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);
#if PASS == 0
float4 main(float4 p : SV_Position) : SV_Target
{
    float2 uv = p.xy * rtMetrics.xy;
    float4 offset[3];
    SMAAEdgeDetectionVS(uv, offset);
    return float4(SMAALumaEdgeDetectionPS(uv, offset, tex0), 0, 0);
}
#elif PASS == 1
float4 main(float4 p : SV_Position) : SV_Target
{
    float2 uv = p.xy * rtMetrics.xy, pixcoord;
    float4 offset[3];
    SMAABlendingWeightCalculationVS(uv, pixcoord, offset);
    return SMAABlendingWeightCalculationPS(uv, pixcoord, offset, tex0, tex1, tex2, float4(0, 0, 0, 0));
}
#else
float4 main(float4 p : SV_Position) : SV_Target
{
    float2 uv = p.xy * rtMetrics.xy;
    float4 offset;
    SMAANeighborhoodBlendingVS(uv, offset);
    return SMAANeighborhoodBlendingPS(uv, offset, tex0, tex1);
}
#endif
)";
        struct Smaa
        {
            bool failed = false;
            ComPtr<ID3D12RootSignature> root;
            std::shared_ptr<const std::vector<uint8_t>> ps[3];
            std::unordered_map<uint32_t, ComPtr<ID3D12PipelineState>> pso[3]; // by RTV format
            ComPtr<ID3D12Resource> area, search, edges, blend;
            bool tablesUploaded = false;
            uint32_t width = 0, height = 0;
            uint32_t srv = 0;                  // 7 SRVs: scene copy, edges, area, search, scene copy, blend, blend
            uint32_t edgesRtv = 0, blendRtv = 0;
        } s_smaa;

        ID3D12PipelineState* SmaaPso(int pass, DXGI_FORMAT format)
        {
            auto it = s_smaa.pso[pass].find(uint32_t(format));
            if (it != s_smaa.pso[pass].end())
                return it->second.Get();
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = s_smaa.root.Get();
            d.VS = { s_blitVs->data(), s_blitVs->size() };
            d.PS = { s_smaa.ps[pass]->data(), s_smaa.ps[pass]->size() };
            d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            d.SampleMask = UINT_MAX;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            d.NumRenderTargets = 1;
            d.RTVFormats[0] = format;
            d.SampleDesc.Count = 1;
            ComPtr<ID3D12PipelineState> pso;
            if (FAILED(s_device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso))))
                return nullptr;
            s_smaa.pso[pass][uint32_t(format)] = pso;
            return pso.Get();
        }

        ComPtr<ID3D12Resource> CreateTexture(uint32_t w, uint32_t h, DXGI_FORMAT format, bool renderTarget, D3D12_RESOURCE_STATES state)
        {
            D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd = {};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = w;
            rd.Height = h;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = format;
            rd.SampleDesc.Count = 1;
            rd.Flags = renderTarget ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
            ComPtr<ID3D12Resource> r;
            if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, state, nullptr, IID_PPV_ARGS(&r))))
                return nullptr;
            s_states[r.Get()] = state;
            return r;
        }

        void WriteSrv(uint32_t index, ID3D12Resource* resource, DXGI_FORMAT format)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = format;
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MipLevels = 1;
            s_device->CreateShaderResourceView(resource, &sd, CpuHandle(s_srvHeap.Get(), s_srvIncrement, index));
        }

        // Uploads one of the SMAA lookup tables (rows padded to the 256-byte copy pitch).
        bool UploadTable(ID3D12Resource* texture, const unsigned char* bytes, uint32_t w, uint32_t h, uint32_t pitch, DXGI_FORMAT format)
        {
            uint32_t rowPitch = (pitch + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
            Alloc a;
            if (!UploadAlloc(uint64_t(rowPitch) * h, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, a))
                return false;
            for (uint32_t y = 0; y < h; y++)
                memcpy(a.cpu + size_t(y) * rowPitch, bytes + size_t(y) * pitch, pitch);
            D3D12_TEXTURE_COPY_LOCATION dst = {};
            dst.pResource = texture;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION src = {};
            src.pResource = s_upload.Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            src.PlacedFootprint.Offset = a.offset;
            src.PlacedFootprint.Footprint = { format, w, h, 1, rowPitch };
            Transition(texture, D3D12_RESOURCE_STATE_COPY_DEST);
            s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
            Transition(texture, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            return true;
        }

        // Shaders, root signature, tables and the work textures (at the scene copy's size).
        bool SmaaReady()
        {
            if (s_smaa.failed)
                return false;
            if (!s_smaa.root)
            {
                s_smaa.failed = true;
                D3D12_DESCRIPTOR_RANGE range = {};
                range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
                range.NumDescriptors = 3;
                D3D12_ROOT_PARAMETER params[2] = {};
                params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
                params[0].DescriptorTable.NumDescriptorRanges = 1;
                params[0].DescriptorTable.pDescriptorRanges = &range;
                params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
                params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
                params[1].Constants.Num32BitValues = 4;
                params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
                D3D12_STATIC_SAMPLER_DESC samplers[2] = {};
                for (int i = 0; i < 2; i++)
                {
                    samplers[i].Filter = i == 0 ? D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT : D3D12_FILTER_MIN_MAG_MIP_POINT;
                    samplers[i].AddressU = samplers[i].AddressV = samplers[i].AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
                    samplers[i].MaxLOD = D3D12_FLOAT32_MAX;
                    samplers[i].ShaderRegister = i;
                    samplers[i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
                }
                D3D12_ROOT_SIGNATURE_DESC desc = {};
                desc.NumParameters = 2;
                desc.pParameters = params;
                desc.NumStaticSamplers = 2;
                desc.pStaticSamplers = samplers;
                ComPtr<ID3DBlob> blob, error;
                if (FAILED(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)) ||
                    FAILED(s_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&s_smaa.root))))
                {
                    LOGE("[gpu] SMAA: root signature failed: anti-aliasing falls back to FXAA");
                    return false;
                }
                for (int pass = 0; pass < 3; pass++)
                {
                    std::string source = "#define PASS " + std::to_string(pass) + "\n" + kSmaaPrefix + embedded::smaa_hlsl + "\n" + kSmaaPasses;
                    s_smaa.ps[pass] = CompileHlslProfile(source.c_str(), L"ps_6_0");
                    if (!s_smaa.ps[pass])
                    {
                        LOGE("[gpu] SMAA: pass %d did not compile: anti-aliasing falls back to FXAA", pass);
                        return false;
                    }
                }
                if (s_srvNext + 7 > kSrvHeapSize || s_rtvNext + 2 > kRtvHeapSize)
                    return false;
                s_smaa.srv = s_srvNext;
                s_srvNext += 7;
                s_smaa.edgesRtv = s_rtvNext++;
                s_smaa.blendRtv = s_rtvNext++;
                s_smaa.area = CreateTexture(AREATEX_WIDTH, AREATEX_HEIGHT, DXGI_FORMAT_R8G8_UNORM, false, D3D12_RESOURCE_STATE_COPY_DEST);
                s_smaa.search = CreateTexture(SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, DXGI_FORMAT_R8_UNORM, false, D3D12_RESOURCE_STATE_COPY_DEST);
                if (!s_smaa.area || !s_smaa.search)
                    return false;
                WriteSrv(s_smaa.srv + 2, s_smaa.area.Get(), DXGI_FORMAT_R8G8_UNORM);
                WriteSrv(s_smaa.srv + 3, s_smaa.search.Get(), DXGI_FORMAT_R8_UNORM);
                s_smaa.failed = false;
                LOGI("[gpu] SMAA ready (preset high)");
            }
            if (!s_smaa.tablesUploaded)
            {
                if (!UploadTable(s_smaa.area.Get(), areaTexBytes, AREATEX_WIDTH, AREATEX_HEIGHT, AREATEX_PITCH, DXGI_FORMAT_R8G8_UNORM) ||
                    !UploadTable(s_smaa.search.Get(), searchTexBytes, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, SEARCHTEX_PITCH, DXGI_FORMAT_R8_UNORM))
                    return false;
                s_smaa.tablesUploaded = true;
            }
            if (s_smaa.width != s_aaTemp.width || s_smaa.height != s_aaTemp.height)
            {
                if (s_smaa.edges)
                    s_retired.push_back(s_smaa.edges);
                if (s_smaa.blend)
                    s_retired.push_back(s_smaa.blend);
                s_smaa.edges = CreateTexture(s_aaTemp.width, s_aaTemp.height, DXGI_FORMAT_R8G8_UNORM, true, D3D12_RESOURCE_STATE_RENDER_TARGET);
                s_smaa.blend = CreateTexture(s_aaTemp.width, s_aaTemp.height, DXGI_FORMAT_R8G8B8A8_UNORM, true, D3D12_RESOURCE_STATE_RENDER_TARGET);
                if (!s_smaa.edges || !s_smaa.blend)
                {
                    s_smaa.width = s_smaa.height = 0;
                    return false;
                }
                s_device->CreateRenderTargetView(s_smaa.edges.Get(), nullptr, CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, s_smaa.edgesRtv));
                s_device->CreateRenderTargetView(s_smaa.blend.Get(), nullptr, CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, s_smaa.blendRtv));
                WriteSrv(s_smaa.srv + 1, s_smaa.edges.Get(), DXGI_FORMAT_R8G8_UNORM);
                WriteSrv(s_smaa.srv + 5, s_smaa.blend.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
                WriteSrv(s_smaa.srv + 6, s_smaa.blend.Get(), DXGI_FORMAT_R8G8B8A8_UNORM);
                s_smaa.width = s_aaTemp.width;
                s_smaa.height = s_aaTemp.height;
            }
            // The scene copy (recreated when it grows) at slots 0 and 4.
            static ID3D12Resource* viewed = nullptr;
            if (viewed != s_aaTemp.resource.Get())
            {
                viewed = s_aaTemp.resource.Get();
                WriteSrv(s_smaa.srv + 0, viewed, s_aaTemp.format);
                WriteSrv(s_smaa.srv + 4, viewed, s_aaTemp.format);
            }
            return true;
        }

        // Anti-aliases `target` (w x h, its RTV index `rtv`) in place: copy to a temporary texture, then
        // FXAA (mode 1) or SMAA (mode 2) from it back into the target. False when unavailable.
        bool AntiAlias(int mode, ID3D12Resource* target, uint32_t rtv, uint32_t w, uint32_t h, DXGI_FORMAT format)
        {
            static bool warned = false;
            auto fail = [&](const char* why) { if (!warned) { warned = true; LOGW("[gpu] anti-aliasing unavailable: %s", why); } return false; };
            if (!GetBlitPso(format)) // creates the blit root signature and vertex shader
                return fail("blit pipeline");
            if (!s_fxaaPs)
            {
                static bool failed = false;
                if (failed)
                    return false;
                s_fxaaPs = CompileHlslProfile(kFxaaPs, L"ps_6_0");
                if (!s_fxaaPs)
                {
                    failed = true;
                    LOGE("[gpu] anti-aliasing shader did not compile: anti-aliasing off");
                    return false;
                }
            }
            ID3D12PipelineState* pso = BlitPso(s_fxaaPso, s_fxaaPs, format);
            if (!pso)
                return fail("pipeline state");
            if (!s_aaTemp.resource || s_aaTemp.width != w || s_aaTemp.height != h || s_aaTemp.format != format) // exact: edge taps clamp at the scene border
            {
                if (s_aaTemp.resource)
                    s_retired.push_back(s_aaTemp.resource);
                if (!s_aaTemp.srv)
                {
                    if (s_srvNext >= kSrvHeapSize)
                        return false;
                    s_aaTemp.srv = s_srvNext++;
                }
                uint32_t tw = w, th = h;
                s_aaTemp.resource = CreateTexture(tw, th, format, false, D3D12_RESOURCE_STATE_COPY_DEST);
                if (!s_aaTemp.resource)
                {
                    s_aaTemp.width = s_aaTemp.height = 0;
                    return false;
                }
                s_aaTemp.width = tw;
                s_aaTemp.height = th;
                s_aaTemp.format = format;
                WriteSrv(s_aaTemp.srv, s_aaTemp.resource.Get(), format);
            }
            if (mode == 2 && !SmaaReady())
                mode = 1; // SMAA unavailable: FXAA
            Transition(target, D3D12_RESOURCE_STATE_COPY_SOURCE);
            Transition(s_aaTemp.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
            D3D12_TEXTURE_COPY_LOCATION dst = {};
            dst.pResource = s_aaTemp.resource.Get();
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION src = {};
            src.pResource = target;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_BOX box = { 0, 0, 0, w, h, 1 };
            s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
            Transition(s_aaTemp.resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            D3D12_VIEWPORT vp = { 0, 0, float(w), float(h), 0, 1 };
            D3D12_RECT sr = { 0, 0, LONG(w), LONG(h) };
            s_list->RSSetViewports(1, &vp);
            s_list->RSSetScissorRects(1, &sr);
            s_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            static const bool debug = getenv("BAKUGAN_AA_DEBUG") != nullptr;
            D3D12_GPU_DESCRIPTOR_HANDLE heapStart = s_srvHeap->GetGPUDescriptorHandleForHeapStart();
            auto table = [&](uint32_t index) { D3D12_GPU_DESCRIPTOR_HANDLE h0 = heapStart; h0.ptr += UINT64(index) * s_srvIncrement; return h0; };
            if (mode == 1)
            {
                Transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET);
                D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, rtv);
                s_list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
                s_list->SetGraphicsRootSignature(s_blitRoot.Get());
                s_list->SetPipelineState(pso);
                s_list->SetGraphicsRootDescriptorTable(0, table(s_aaTemp.srv));
                // rcp of the temporary texture size (it may be larger than the scene), edge thresholds
                // (conservative: the textures are noisy), sub-pixel amount, debug view.
                float consts[6] = { 1.0f / float(s_aaTemp.width), 1.0f / float(s_aaTemp.height), 0.166f, 0.0833f, 0.5f, debug ? 1.0f : 0.0f };
                s_list->SetGraphicsRoot32BitConstants(1, 6, consts, 0);
                s_list->DrawInstanced(3, 1, 0, 0);
            }
            else
            {
                ID3D12PipelineState* p0 = SmaaPso(0, DXGI_FORMAT_R8G8_UNORM);
                ID3D12PipelineState* p1 = SmaaPso(1, DXGI_FORMAT_R8G8B8A8_UNORM);
                ID3D12PipelineState* p2 = SmaaPso(2, format);
                if (!p0 || !p1 || !p2)
                {
                    s_smaa.failed = true;
                    return fail("SMAA pipeline state");
                }
                float metrics[4] = { 1.0f / float(s_aaTemp.width), 1.0f / float(s_aaTemp.height), float(s_aaTemp.width), float(s_aaTemp.height) };
                const float zero[4] = {};
                s_list->SetGraphicsRootSignature(s_smaa.root.Get());
                s_list->SetGraphicsRoot32BitConstants(1, 4, metrics, 0);
                // 1: edges (cleared: the pass discards pixels without edges).
                Transition(s_smaa.edges.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                D3D12_CPU_DESCRIPTOR_HANDLE edgesRtv = CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, s_smaa.edgesRtv);
                s_list->ClearRenderTargetView(edgesRtv, zero, 0, nullptr);
                s_list->OMSetRenderTargets(1, &edgesRtv, FALSE, nullptr);
                s_list->SetPipelineState(p0);
                s_list->SetGraphicsRootDescriptorTable(0, table(s_smaa.srv + 0));
                s_list->DrawInstanced(3, 1, 0, 0);
                // 2: blending weights.
                Transition(s_smaa.edges.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                Transition(s_smaa.blend.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                D3D12_CPU_DESCRIPTOR_HANDLE blendRtv = CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, s_smaa.blendRtv);
                s_list->ClearRenderTargetView(blendRtv, zero, 0, nullptr);
                s_list->OMSetRenderTargets(1, &blendRtv, FALSE, nullptr);
                s_list->SetPipelineState(p1);
                s_list->SetGraphicsRootDescriptorTable(0, table(s_smaa.srv + 1));
                s_list->DrawInstanced(3, 1, 0, 0);
                // 3: neighborhood blending into the target.
                Transition(s_smaa.blend.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                Transition(target, D3D12_RESOURCE_STATE_RENDER_TARGET);
                D3D12_CPU_DESCRIPTOR_HANDLE rtvHandle = CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, rtv);
                s_list->OMSetRenderTargets(1, &rtvHandle, FALSE, nullptr);
                s_list->SetPipelineState(p2);
                s_list->SetGraphicsRootDescriptorTable(0, table(debug ? s_smaa.srv + 5 : s_smaa.srv + 4)); // debug: weights as colours
                s_list->DrawInstanced(3, 1, 0, 0);
            }
            s_list->SetGraphicsRootSignature(s_rootSignature.Get());
            if (s_aaApplied++ == 0)
                LOGI("[gpu] anti-aliasing: %s on the 3D scene (%ux%u, format %d)", mode == 2 ? "SMAA" : "FXAA", w, h, int(format));
            return true;
        }

        // ---- textures ----
        struct Texture
        {
            ComPtr<ID3D12Resource> resource;
            uint32_t width = 0, height = 0;
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            uint32_t descriptor = 0;
            uint64_t contentHash = 0;
            uint64_t checkedFrame = UINT64_MAX;
            uint32_t swizzle = 0;
            uint32_t levels = 1;
            uint64_t atlasOf = 0, atlas = 0; // content known to be this icon atlas under another layout
            uint32_t pixelChecks = 0; // icon-atlas pixel comparisons that failed (stops at 3)
            uint32_t scale = 1;       // host pixels per guest pixel (sharp_words.h)
            // Like the scaled copies: the scale (x 4) rides in bits 20+ (shader_compiler.cpp TexDims).
            uint32_t Index() const { return descriptor && scale != 1 ? descriptor | (scale * 4) << 20 : descriptor; }
        };
        std::unordered_map<uint64_t, std::unique_ptr<Texture>> s_textures;
        // Resolve destinations (GPU-only textures), by guest physical base address.
        struct Resolved
        {
            ComPtr<ID3D12Resource> resource;
            uint32_t width = 0, height = 0;           // host texture
            uint32_t guestWidth = 0, guestHeight = 0; // console size of the copy
            uint32_t scale4 = 4;                      // internal resolution it was rendered at (x4)
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            std::unordered_map<uint32_t, uint32_t> descriptors; // swizzle -> SRV index
            uint32_t rtv = UINT32_MAX; // depth resolves are rendered into the texture
            bool swapRB = false; // RB_COPY_DEST_INFO.copy_dest_swap: memory holds X = blue
            // Our resolves stay on the GPU (guest memory is not written), so guest memory at the
            // destination keeps whatever it held. If the CPU later loads something else there (the
            // title reuses the space for card art / attribute icons), the hash changes and the entry
            // is dropped so the fetch reads the new texture from memory.
            uint64_t memHash = 0;
            uint64_t checkedFrame = UINT64_MAX;
        };
        std::unordered_map<uint32_t, std::unique_ptr<Resolved>> s_resolved;

        uint64_t ResolvedMemoryHash(uint32_t base, uint32_t width, uint32_t height)
        {
            uint32_t bytes = std::min<uint32_t>(width * height * 4, 32768);
            return bytes ? XXH3_64bits(detail::Physical(base), bytes) : 0;
        }

        struct FormatInfo { DXGI_FORMAT dxgi; uint32_t blockSize; uint32_t bytesPerBlock; uint32_t convert; };
        bool TextureFormat(uint32_t format, FormatInfo& out)
        {
            switch (format)
            {
            case 2: out = { DXGI_FORMAT_R8_UNORM, 1, 1 }; return true;
            case 10: out = { DXGI_FORMAT_R8G8_UNORM, 1, 2 }; return true;
            case 6: case 14: case 50: out = { DXGI_FORMAT_R8G8B8A8_UNORM, 1, 4 }; return true;
            // Xenos packs X (red) in the low bits; the DXGI B* formats have blue there, so swap.
            case 4: out = { DXGI_FORMAT_B5G6R5_UNORM, 1, 2, 2 }; return true;
            case 3: out = { DXGI_FORMAT_B5G5R5A1_UNORM, 1, 2, 3 }; return true;
            case 15: out = { DXGI_FORMAT_R8G8B8A8_UNORM, 1, 2, 1 }; return true;
            case 7: case 54: out = { DXGI_FORMAT_R10G10B10A2_UNORM, 1, 4 }; return true;
            case 18: case 51: out = { DXGI_FORMAT_BC1_UNORM, 4, 8 }; return true;
            case 19: case 52: out = { DXGI_FORMAT_BC2_UNORM, 4, 16 }; return true;
            case 20: case 53: out = { DXGI_FORMAT_BC3_UNORM, 4, 16 }; return true;
            case 59: out = { DXGI_FORMAT_BC4_UNORM, 4, 8 }; return true; // DXT5A
            case 49: out = { DXGI_FORMAT_BC5_UNORM, 4, 16 }; return true;
            case 24: out = { DXGI_FORMAT_R16_UNORM, 1, 2 }; return true;
            case 25: out = { DXGI_FORMAT_R16G16_UNORM, 1, 4 }; return true;
            case 26: out = { DXGI_FORMAT_R16G16B16A16_UNORM, 1, 8 }; return true;
            case 30: out = { DXGI_FORMAT_R16_FLOAT, 1, 2 }; return true;
            case 31: out = { DXGI_FORMAT_R16G16_FLOAT, 1, 4 }; return true;
            case 32: out = { DXGI_FORMAT_R16G16B16A16_FLOAT, 1, 8 }; return true;
            case 36: out = { DXGI_FORMAT_R32_FLOAT, 1, 4 }; return true;
            case 37: out = { DXGI_FORMAT_R32G32_FLOAT, 1, 8 }; return true;
            case 38: out = { DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 16 }; return true;
            case 22: case 23: out = { DXGI_FORMAT_R32_FLOAT, 1, 4 }; return true; // depth as data
            default: return false;
            }
        }

        uint32_t Tiled2D(uint32_t x, uint32_t y, uint32_t pitchAligned, uint32_t bppLog2)
        {
            uint32_t outer = (((y >> 5) * (pitchAligned >> 5)) + (x >> 5)) << 6;
            uint32_t inner = (((y >> 1) & 7) << 3) | (x & 7);
            uint32_t oib = (outer | inner) << bppLog2;
            uint32_t bank = (y >> 4) & 1;
            uint32_t pipe = ((x >> 3) & 3) ^ (((y >> 3) & 1) << 1);
            return ((y & 1) << 4) | (pipe << 6) | (bank << 11) | (oib & 0xF) | (((oib >> 4) & 1) << 5) |
                   (((oib >> 5) & 7) << 8) | ((oib >> 8) << 12);
        }

        void SwapBytes(uint8_t* data, size_t size, uint32_t endian)
        {
            switch (endian & 3)
            {
            case 1:
                for (size_t i = 0; i + 1 < size; i += 2) std::swap(data[i], data[i + 1]);
                break;
            case 2:
                for (size_t i = 0; i + 3 < size; i += 4)
                {
                    uint32_t v;
                    memcpy(&v, data + i, 4);
                    v = __builtin_bswap32(v);
                    memcpy(data + i, &v, 4);
                }
                break;
            case 3:
                for (size_t i = 0; i + 3 < size; i += 4) { std::swap(data[i], data[i + 2]); std::swap(data[i + 1], data[i + 3]); }
                break;
            }
        }

        // memcpy + SwapBytes into upload-heap memory (write-combined: reading it back is ~50x
        // slower than cached memory, so `dst` is only ever written, in 16 KB swapped chunks).
        void CopySwapped(uint8_t* dst, const uint8_t* src, size_t size, uint32_t endian)
        {
            if (!(endian & 3))
            {
                memcpy(dst, src, size);
                return;
            }
            alignas(64) uint8_t chunk[16384];
            for (size_t done = 0; done < size;)
            {
                size_t n = std::min(size - done, sizeof(chunk));
                memcpy(chunk, src + done, n);
                SwapBytes(chunk, n, endian);
                memcpy(dst + done, chunk, n);
                done += n;
            }
        }

        // One row of blocks of a level (formats without conversion) from guest memory into `dst`,
        // endian-swapped. In Tiled2D memory runs of min(8, 16 / bytesPerBlock) blocks starting at a
        // multiple of the run length are contiguous (16 bytes), so whole runs are copied at once and
        // the row is swapped in one pass: ~10x faster than per block (video frames, big textures).
        template <uint32_t BPB>
        void CopyRowFast(uint8_t* dst, const uint8_t* src, uint32_t blocks, uint32_t y, uint32_t offX, bool tiled,
                         uint32_t pitchAligned, uint32_t linearRow, uint32_t endian)
        {
            constexpr uint32_t bppLog2 = BPB == 1 ? 0 : BPB == 2 ? 1 : BPB == 4 ? 2 : BPB == 8 ? 3 : 4;
            constexpr uint32_t run = BPB >= 16 ? 1 : std::min<uint32_t>(8, 16 / BPB);
            // Same result as swapping each block: units of 2 (endian 1) or 4 bytes never straddle
            // blocks; blocks smaller than the unit are left as they are (as SwapBytes does).
            uint32_t unit = endian == 1 ? 2 : (endian >= 2 ? 4 : 1);
            bool swap = unit > 1 && BPB >= unit;
            size_t bytes = size_t(blocks) * BPB;
            if (!tiled && !swap)
            {
                memcpy(dst, src + size_t(y) * linearRow + size_t(offX) * BPB, bytes);
                return;
            }
            // `dst` is the upload heap (write-combined): never read it back. The row is gathered and
            // swapped in a cached scratch buffer, then written once (in-place swapping there cost
            // ~1 s per big texture).
            thread_local std::vector<uint8_t> scratch;
            if (scratch.size() < bytes)
                scratch.resize(bytes);
            uint8_t* row = scratch.data();
            if (!tiled)
                memcpy(row, src + size_t(y) * linearRow + size_t(offX) * BPB, bytes);
            else
                for (uint32_t x = 0; x < blocks;)
                {
                    uint32_t gx = x + offX;
                    uint32_t n = ((gx & (run - 1)) == 0 && x + run <= blocks) ? run : 1;
                    memcpy(row + size_t(x) * BPB, src + Tiled2D(gx, y, pitchAligned, bppLog2), size_t(n) * BPB);
                    x += n;
                }
            if (swap)
                SwapBytes(row, bytes, endian);
            memcpy(dst, row, bytes);
        }

        // Xenos swizzle (3 bits per component: 0-3 = X-W, 4 = 0, 5 = 1) -> D3D12 component mapping.
        UINT ComponentMapping(uint32_t swizzle)
        {
            UINT m[4];
            for (int i = 0; i < 4; i++)
            {
                uint32_t s = (swizzle >> (3 * i)) & 7;
                m[i] = s < 4 ? s : (s == 4 ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0 : D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
            }
            return D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(m[0], m[1], m[2], m[3]);
        }

        uint32_t ResolvedDescriptor(Resolved& r, uint32_t swizzle)
        {
            // The resolve swapped red and blue on the way to memory (the guest then fetches with a
            // ZYXW-style swizzle); our copy kept the render target order, so remap X <-> Z here.
            if (r.swapRB)
            {
                uint32_t out = 0;
                for (int c = 0; c < 4; c++)
                {
                    uint32_t v = (swizzle >> (3 * c)) & 7;
                    v = v == 0 ? 2 : (v == 2 ? 0 : v);
                    out |= v << (3 * c);
                }
                swizzle = out;
            }
            auto it = r.descriptors.find(swizzle);
            if (it != r.descriptors.end())
                return it->second;
            if (s_srvNext >= kSrvHeapSize)
                return 0;
            uint32_t index = s_srvNext++;
            D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
            d.Format = r.format;
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = ComponentMapping(swizzle);
            d.Texture2D.MipLevels = 1;
            s_device->CreateShaderResourceView(r.resource.Get(), &d, CpuHandle(s_srvHeap.Get(), s_srvIncrement, index));
            r.descriptors[swizzle] = index;
            return index;
        }

        // Returns the SRV index for texture fetch constant `slot` (0 = null 2D).
        uint32_t GetTexture(const uint32_t* regs, uint32_t slot, uint32_t& dimension)
        {
            const uint32_t* f = &regs[REG_FETCH + slot * 6];
            dimension = (f[5] >> 9) & 3; // 0 1D, 1 2D, 2 3D, 3 cube
            if ((f[0] & 3) != 2)
                return dimension == 2 ? 1 : (dimension == 3 ? 2 : 0);
            if (dimension == 2)
            {
                static bool reported = false;
                if (!reported)
                {
                    reported = true;
                    LOGI("[native] first 3D texture fetch (slot %u, frame %llu) - 3D textures not implemented", slot, (unsigned long long)s_frame);
                }
                return 1; // TODO 3D textures
            }
            static const bool noCube = getenv("BAKUGAN_NATIVE_NO_CUBE") != nullptr; // diagnostics
            if (dimension == 3 && noCube)
                return 2;
            uint32_t faces = dimension == 3 ? 6 : 1;
            uint32_t format = f[1] & 0x3F;
            uint32_t endian = (f[1] >> 6) & 3;
            uint32_t base = (f[1] >> 12) << 12;
            bool tiled = (f[0] >> 31) & 1;
            uint32_t pitchTexels = ((f[0] >> 22) & 0x1FF) << 5;
            uint32_t width, height;
            if (dimension == 0)
            {
                width = (f[2] & 0xFFFFFF) + 1;
                height = 1;
            }
            else
            {
                width = (f[2] & 0x1FFF) + 1;
                height = ((f[2] >> 13) & 0x1FFF) + 1;
            }
            uint32_t swizzle = (f[3] >> 1) & 0xFFF;

            // Render-to-texture result?
            auto resolved = s_resolved.find(base & 0x1FFFFFFF);
            // Diagnostics: BAKUGAN_TEX_LOG=1 logs every distinct texture fetch constant once.
            static const bool texLog = getenv("BAKUGAN_TEX_LOG") != nullptr;
            if (texLog)
            {
                static std::unordered_set<uint64_t> seen;
                if (seen.size() < 50000 && seen.insert(XXH3_64bits(f, 24)).second)
                    LOGI("[tex] fetch base=%08X %ux%u fmt=%u dim=%u tiled=%d pitch=%u packed=%u mips=%u mipaddr=%08X swz=%03X endian=%u%s",
                         base, width, height, format, dimension, tiled, pitchTexels, (f[5] >> 11) & 1, (f[4] >> 6) & 0xF, (f[5] >> 12) << 12,
                         swizzle, endian, resolved != s_resolved.end() ? " RESOLVED" : "");
            }
            DLOG("[draw]   tex base=%08X %ux%u fmt=%u tiled=%d pitch=%u swz=%03X %s", base, width, height, format, tiled,
                 pitchTexels, swizzle, resolved != s_resolved.end() ? "RESOLVED" : "memory");
            if (resolved != s_resolved.end() && resolved->second && resolved->second->checkedFrame != s_frame)
            {
                Resolved& r = *resolved->second;
                r.checkedFrame = s_frame;
                if (ResolvedMemoryHash(base & 0x1FFFFFFF, r.guestWidth, r.guestHeight) != r.memHash)
                {
                    static uint32_t dropped = 0;
                    if (dropped++ < 16)
                        LOGI("[native] resolve at %08X (%ux%u) overwritten by the CPU - using memory texture", base & 0x1FFFFFFF, r.width, r.height);
                    s_retired.push_back(r.resource);
                    s_resolved.erase(resolved);
                    resolved = s_resolved.end();
                }
            }
            if (resolved != s_resolved.end() && !resolved->second)
            {
                s_resolved.erase(resolved);
                resolved = s_resolved.end();
            }
            if (resolved != s_resolved.end())
            {
                Transition(resolved->second->resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                uint32_t index = ResolvedDescriptor(*resolved->second, swizzle);
                // Scaled copies: the scale rides in bits 20+ of the index (shader_compiler.cpp TexDims).
                return index && resolved->second->scale4 != 4 ? index | (resolved->second->scale4 << 20) : index;
            }

            FormatInfo fi;
            if (!TextureFormat(format, fi))
            {
                static uint64_t reported = 0;
                if (!(reported & (1ull << format)))
                {
                    reported |= 1ull << format;
                    LOGI("[native] unsupported texture format %u (%ux%u)", format, width, height);
                }
                return 0;
            }
            if (width > 8192 || height > 8192 || !base)
                return 0;
            uint64_t key = XXH3_64bits(f, 12) ^ (uint64_t(swizzle) << 52);
            auto& slotTexture = s_textures[key];
            if (!slotTexture)
                slotTexture = std::make_unique<Texture>();
            Texture& t = *slotTexture;
            if (t.checkedFrame == s_frame && t.resource)
                return t.Index();
            t.checkedFrame = s_frame;

            uint32_t bw = (width + fi.blockSize - 1) / fi.blockSize, bh = (height + fi.blockSize - 1) / fi.blockSize;
            auto log2ceil = [](uint32_t v) { uint32_t l = 0; while ((1u << l) < v) l++; return l; };
            auto log2floor = [](uint32_t v) { uint32_t l = 0; while ((2u << l) <= v) l++; return l; };
            auto nextPow2 = [&](uint32_t v) { return 1u << log2ceil(v); };
            bool packedMips = (f[5] >> 11) & 1;
            uint32_t blockShift = fi.blockSize == 4 ? 2 : 0;
            // Packed mip tail (xenia texture_util GetPackedMipLevel / GetPackedMipOffset): levels whose
            // shorter side is <= 16 texels share one 32x32 tile, at these block offsets.
            uint32_t shortLog2 = std::min(log2ceil(width), log2ceil(height));
            uint32_t packedLevel = packedMips ? (shortLog2 > 4 ? shortLog2 - 4 : 0) : UINT32_MAX;
            auto packedOffset = [&](uint32_t level, uint32_t& ox, uint32_t& oy)
            {
                ox = oy = 0;
                if (level < packedLevel)
                    return;
                uint32_t log2w = log2ceil(width), log2h = log2ceil(height);
                uint32_t packedMip = level - packedLevel;
                bool wide = log2w > std::max<uint32_t>(log2h, 1);
                if (packedMip < 3)
                {
                    if (wide)
                        oy = 16u >> packedMip;
                    else
                        ox = 16u >> packedMip;
                }
                else
                {
                    uint32_t baseLog2 = wide ? log2w : log2h;
                    uint32_t o = (1u << (baseLog2 - packedLevel)) >> (packedMip - 2);
                    if (wide)
                        ox = o;
                    else
                        oy = o;
                }
                ox >>= blockShift;
                oy >>= blockShift;
            };
            // Mip range (xenia GetSubresourcesFromFetchConstant). Level 0 is loaded from base, levels
            // >= 1 from mip_address; a packed level 0 keeps the whole tail at base.
            uint32_t mipAddress = (f[5] >> 12) << 12;
            if (packedMips && packedLevel == 0)
                mipAddress = base;
            uint32_t sizeMaxLevel = log2floor(std::max(width, height));
            uint32_t mipMax = 0;
            if (mipAddress && dimension != 0)
                mipMax = std::min<uint32_t>((f[4] >> 6) & 0xF, sizeMaxLevel);
            if (((f[3] >> 23) & 3) == 2) // mip filter: base map only
                mipMax = 0;
            uint32_t levels = mipMax + 1;

            // Base level: pitch from the fetch constant.
            uint32_t packedX = 0, packedY = 0;
            packedOffset(0, packedX, packedY);
            uint32_t pitchBlocks = std::max<uint32_t>(pitchTexels / fi.blockSize, bw);
            uint32_t bppLog2 = fi.bytesPerBlock == 1 ? 0 : fi.bytesPerBlock == 2 ? 1 : fi.bytesPerBlock == 4 ? 2 : fi.bytesPerBlock == 8 ? 3 : 4;
            size_t srcSize;
            uint32_t pitchAligned = (pitchBlocks + 31) & ~31u;
            uint32_t linearRowBytes = (pitchBlocks * fi.bytesPerBlock + 255) & ~255u;
            if (tiled)
                srcSize = size_t(std::max(pitchAligned, (bw + packedX + 31) & ~31u)) * ((bh + packedY + 31) & ~31u) * fi.bytesPerBlock;
            else
                srcSize = size_t(linearRowBytes) * (bh + packedY);
            // Cube faces are consecutive slices, each aligned to 4 KB.
            size_t faceStride = (srcSize + 4095) & ~size_t(4095);
            size_t totalSize = faceStride * (faces - 1) + srcSize;
            if ((base & 0x1FFFFFFF) + totalSize > 0x20000000)
                return 0;

            // Mip storage (xenia GetGuestTextureLayout): levels 1.. (or the packed tail as "level 0")
            // use power-of-two dimensions aligned to 32 blocks (linear rows: 256 bytes), each face
            // slice aligned to 4 KB; levels past the packed level live inside the packed level.
            struct MipStorage { uint32_t pitchBlocks; uint32_t sliceBytes; uint32_t offset; };
            MipStorage mipStorage[16] = {};
            uint32_t storedMax = std::min(mipMax, packedLevel);
            size_t mipBytes = 0;
            if (mipMax)
            {
                uint32_t offset = 0;
                for (uint32_t level = packedLevel == 0 ? 0 : 1; level <= storedMax; level++)
                {
                    uint32_t pitchT = std::max(nextPow2(width) >> level, 1u), rowsT = std::max(nextPow2(height) >> level, 1u);
                    uint32_t align = tiled ? 32u : std::max(256u / fi.bytesPerBlock, 32u);
                    uint32_t pb = (((pitchT + fi.blockSize - 1) / fi.blockSize) + align - 1) / align * align;
                    uint32_t rows = (((rowsT + fi.blockSize - 1) / fi.blockSize) + 31) & ~31u;
                    uint32_t slice = (pb * fi.bytesPerBlock * rows + 4095) & ~4095u;
                    mipStorage[level] = { pb, slice, offset };
                    offset += slice * faces;
                }
                mipBytes = offset;
                if ((mipAddress & 0x1FFFFFFF) + mipBytes > 0x20000000)
                {
                    levels = 1;
                    mipBytes = 0;
                }
            }
            const uint8_t* src = detail::Physical(base);
            uint64_t hash = XXH3_64bits(src, totalSize);
            if (mipBytes)
                hash ^= XXH3_64bits(detail::Physical(mipAddress), mipBytes) * 0x9E3779B97F4A7C15ull;
            // Controller button icons (button_icons.cpp): textures holding the game's Xbox glyphs get
            // PlayStation ones painted over them; the icon style is part of the cache key.
            uint64_t contentId = hash; // game data: the same in every run
            bool plain2D = dimension == 1 && faces == 1;
            bool iconTexture = plain2D && icons::IsIconTexture(contentId);
            // Same size as an icon atlas: maybe the atlas under another fetch layout (different raw
            // hash, same pixels) - decided below from the decoded pixels.
            // At most 3 tries per texture slot: textures rewritten every frame never pay for this.
            bool atlasSized = plain2D && fi.convert == 0 && !iconTexture && t.pixelChecks < 3 &&
                              icons::IsAtlasSize(bw * fi.blockSize, bh * fi.blockSize, format);
            const sharp::Image* sharpImage = plain2D && format == 20 ? sharp::Find(contentId) : nullptr;
            if (sharpImage)
            {
                atlasSized = false;
                iconTexture = sharpImage->icons != 0;
                if (iconTexture)
                    contentId = sharpImage->icons;
            }
            if (iconTexture || (atlasSized && t.atlasOf == contentId)) // the atlas found below in an earlier frame
                hash ^= icons::ModeSalt(iconTexture ? contentId : t.atlas);
            // HD pictures (hd_textures.cpp): textures the size of a picture in the pack are matched by pixels below.
            const bool hdWanted = plain2D && fi.convert == 0 && !sharpImage && !iconTexture && !atlasSized &&
                                  hd::Wanted(bw * fi.blockSize, bh * fi.blockSize);
            if (hdWanted)
                hash ^= hd::Salt();
            if (t.resource && hash == t.contentHash)
                return t.Index();
            if (texLog)
            {
                static std::unordered_set<uint64_t> seenContent;
                if (seenContent.size() < 50000 && seenContent.insert(contentId).second)
                    LOGI("[tex] content %016llX base=%08X %ux%u fmt=%u convert=%u icon=%d atlasSized=%d mipBytes=%zu", (unsigned long long)contentId, base,
                         width, height, format, fi.convert, int(iconTexture), int(atlasSized), mipBytes);
            }
            std::vector<std::vector<uint8_t>> patched; // RGBA8 levels replacing the guest texture
            uint32_t scale = 1;
            if (plain2D && fi.convert == 0 && (sharpImage || iconTexture || atlasSized || hdWanted || (icons::Dumping() && width * height <= 1024 * 1024)))
            {
                uint32_t hostW = bw * fi.blockSize, hostH = bh * fi.blockSize, rowBytes = bw * fi.bytesPerBlock;
                std::vector<uint8_t> host(size_t(rowBytes) * bh), blockData(fi.bytesPerBlock);
                for (uint32_t y = 0; y < bh; y++)
                    for (uint32_t x = 0; x < bw; x++)
                    {
                        size_t offset = tiled ? Tiled2D(x + packedX, y + packedY, pitchAligned, bppLog2)
                                              : size_t(y + packedY) * linearRowBytes + size_t(x + packedX) * fi.bytesPerBlock;
                        memcpy(blockData.data(), src + offset, fi.bytesPerBlock);
                        SwapBytes(blockData.data(), fi.bytesPerBlock, endian);
                        memcpy(&host[size_t(y) * rowBytes + size_t(x) * fi.bytesPerBlock], blockData.data(), fi.bytesPerBlock);
                    }
                std::vector<uint8_t> rgba;
                if (icons::DecodeRGBA(fi.dxgi, host.data(), hostW, hostH, rowBytes, rgba))
                {
                    icons::Dump(contentId, hostW, hostH, format, swizzle, rgba);
                    uint64_t pixels = XXH3_64bits(rgba.data(), rgba.size());
                    if (sharpImage)
                        ;
                    else if (iconTexture)
                        icons::NotePixels(contentId, pixels);
                    else if (uint64_t atlas = atlasSized ? icons::FindByPixels(pixels) : 0; !atlas)
                    {
                        if (atlasSized)
                            t.pixelChecks++;
                    }
                    else
                    {
                        static std::atomic<int> logged{ 0 };
                        if (logged.fetch_add(1) < 32)
                            LOGI("[icons] texture %016llX has the pixels of %016llX (other fetch layout)", (unsigned long long)contentId,
                                 (unsigned long long)atlas);
                        t.atlasOf = contentId;
                        t.atlas = atlas;
                        hash ^= icons::ModeSalt(atlas);
                        contentId = atlas;
                        iconTexture = true;
                    }
                    if (iconTexture && icons::Patch(contentId, hostW, hostH, swizzle, rgba))
                    {
                        icons::Dump(contentId ^ 1, hostW, hostH, format, swizzle, rgba); // the painted version
                        if (!sharpImage)
                            patched.push_back(std::move(rgba));
                    }
                    if (hdWanted)
                        if (auto big = hd::Find(contentId, rgba, hostW, hostH))
                        {
                            patched = big->levels;
                            scale = big->scale;
                        }
                    std::vector<sharp::Rect> keyRects;
                    if (iconTexture)
                        keyRects = icons::KeyRects(contentId, hostW, hostH, swizzle, rgba);
                    if (sharpImage || !keyRects.empty())
                    {
                        sharp::Image image;
                        if (sharpImage)
                            image.words = sharpImage->words;
                        image.words.insert(image.words.end(), std::make_move_iterator(keyRects.begin()), std::make_move_iterator(keyRects.end()));
                        patched = sharp::Build(image, rgba, hostW, hostH);
                        scale = sharp::kScale;
                    }
                }
            }
            if (!patched.empty())
            {
                bw *= fi.blockSize * scale;
                bh *= fi.blockSize * scale;
                fi = { DXGI_FORMAT_R8G8B8A8_UNORM, 1, 4, 0 };
                levels = uint32_t(patched.size());
            }

            // (Re)create and upload.
            if (!t.resource || t.width != width || t.height != height || t.format != fi.dxgi || t.levels != levels || t.scale != scale)
            {
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
                D3D12_RESOURCE_DESC rd = {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = bw * fi.blockSize;
                rd.Height = bh * fi.blockSize;
                rd.DepthOrArraySize = UINT16(faces);
                rd.MipLevels = UINT16(levels);
                rd.Format = fi.dxgi;
                rd.SampleDesc.Count = 1;
                t.resource.Reset();
                if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&t.resource))))
                    return 0;
                s_states[t.resource.Get()] = D3D12_RESOURCE_STATE_COPY_DEST;
                t.width = width;
                t.height = height;
                t.format = fi.dxgi;
                t.levels = levels;
                t.scale = scale;
                if (!t.descriptor)
                {
                    if (s_srvNext >= kSrvHeapSize)
                        return 0;
                    t.descriptor = s_srvNext++;
                }
                D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
                d.Format = fi.dxgi;
                d.Shader4ComponentMapping = ComponentMapping(swizzle);
                if (faces == 6)
                {
                    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
                    d.TextureCube.MipLevels = levels;
                }
                else
                {
                    d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    d.Texture2D.MipLevels = levels;
                }
                s_device->CreateShaderResourceView(t.resource.Get(), &d, CpuHandle(s_srvHeap.Get(), s_srvIncrement, t.descriptor));
                s_stats.textures++;
            }
            uint32_t dstBytesPerBlock = fi.convert == 1 ? 4 : fi.bytesPerBlock;
            Transition(t.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
            std::vector<uint8_t> block(fi.bytesPerBlock);
            for (uint32_t level = 0; level < levels; level++)
            {
                // Host level size (D3D12 derives it from the block-aligned base size).
                uint32_t hostW = std::max((bw * fi.blockSize) >> level, 1u), hostH = std::max((bh * fi.blockSize) >> level, 1u);
                uint32_t lbw = (hostW + fi.blockSize - 1) / fi.blockSize, lbh = (hostH + fi.blockSize - 1) / fi.blockSize;
                uint32_t rowPitch = (lbw * dstBytesPerBlock + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
                // Guest storage of this level.
                const uint8_t* levelSrc;
                uint32_t levelPitchAligned, levelLinearRow, offX, offY;
                size_t levelFaceStride;
                if (level == 0)
                {
                    levelSrc = src;
                    levelPitchAligned = pitchAligned;
                    levelLinearRow = linearRowBytes;
                    offX = packedX;
                    offY = packedY;
                    levelFaceStride = faceStride;
                }
                else
                {
                    uint32_t stored = std::min(level, packedLevel);
                    const MipStorage& ms = mipStorage[stored];
                    levelSrc = detail::Physical(mipAddress) + ms.offset;
                    levelPitchAligned = ms.pitchBlocks;
                    levelLinearRow = ms.pitchBlocks * fi.bytesPerBlock;
                    packedOffset(level, offX, offY);
                    levelFaceStride = ms.sliceBytes;
                }
                for (uint32_t face = 0; face < faces; face++)
                {
                    const uint8_t* faceSrc = levelSrc + face * levelFaceStride;
                    Alloc a;
                    if (!UploadAlloc(uint64_t(rowPitch) * lbh, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, a))
                        return t.Index();
                    if (!patched.empty())
                    {
                        for (uint32_t y = 0; y < lbh; y++)
                            memcpy(a.cpu + size_t(y) * rowPitch, &patched[level][size_t(y) * lbw * 4], size_t(lbw) * 4);
                    }
                    else if (fi.convert == 0 && (fi.bytesPerBlock == 1 || fi.bytesPerBlock == 2 || fi.bytesPerBlock == 4 ||
                                            fi.bytesPerBlock == 8 || fi.bytesPerBlock == 16))
                    {
                        auto copy = fi.bytesPerBlock == 1 ? CopyRowFast<1> : fi.bytesPerBlock == 2 ? CopyRowFast<2>
                                  : fi.bytesPerBlock == 4 ? CopyRowFast<4> : fi.bytesPerBlock == 8 ? CopyRowFast<8> : CopyRowFast<16>;
                        for (uint32_t y = 0; y < lbh; y++)
                            copy(a.cpu + size_t(y) * rowPitch, faceSrc, lbw, y + offY, offX, tiled, levelPitchAligned, levelLinearRow, endian);
                        // Diagnostics: BAKUGAN_TEX_VERIFY=1 compares with the per-block reference path.
                        static const bool verify = getenv("BAKUGAN_TEX_VERIFY") != nullptr;
                        if (verify)
                        {
                            static uint64_t checked = 0, mismatched = 0;
                            bool same = true;
                            for (uint32_t y = 0; y < lbh && same; y++)
                                for (uint32_t x = 0; x < lbw && same; x++)
                                {
                                    size_t offset = tiled ? Tiled2D(x + offX, y + offY, levelPitchAligned, bppLog2)
                                                          : size_t(y + offY) * levelLinearRow + size_t(x + offX) * fi.bytesPerBlock;
                                    memcpy(block.data(), faceSrc + offset, fi.bytesPerBlock);
                                    SwapBytes(block.data(), fi.bytesPerBlock, endian);
                                    same = memcmp(block.data(), a.cpu + size_t(y) * rowPitch + size_t(x) * fi.bytesPerBlock, fi.bytesPerBlock) == 0;
                                }
                            checked++;
                            if (!same && mismatched++ < 20)
                                LOGE("[native] texture fast path MISMATCH: fmt %u %ux%u level %u bpb %u tiled %d endian %u", format, width, height,
                                     level, fi.bytesPerBlock, tiled, endian);
                            if ((checked % 500) == 0)
                                LOGI("[native] texture fast path verified %llu uploads, %llu mismatches", (unsigned long long)checked,
                                     (unsigned long long)mismatched);
                        }
                    }
                    else
                    for (uint32_t y = 0; y < lbh; y++)
                    {
                        uint8_t* row = a.cpu + size_t(y) * rowPitch;
                        for (uint32_t x = 0; x < lbw; x++)
                        {
                            size_t offset = tiled ? Tiled2D(x + offX, y + offY, levelPitchAligned, bppLog2)
                                                  : size_t(y + offY) * levelLinearRow + size_t(x + offX) * fi.bytesPerBlock;
                            memcpy(block.data(), faceSrc + offset, fi.bytesPerBlock);
                            SwapBytes(block.data(), fi.bytesPerBlock, endian);
                            if (fi.convert == 1)
                            {
                                uint16_t v = uint16_t(block[0] | (block[1] << 8));
                                uint8_t* o = row + size_t(x) * 4;
                                o[0] = uint8_t((v & 0xF) * 17);         // X
                                o[1] = uint8_t(((v >> 4) & 0xF) * 17);  // Y
                                o[2] = uint8_t(((v >> 8) & 0xF) * 17);  // Z
                                o[3] = uint8_t(((v >> 12) & 0xF) * 17); // W
                            }
                            else if (fi.convert == 2 || fi.convert == 3)
                            {
                                uint16_t v = uint16_t(block[0] | (block[1] << 8));
                                v = fi.convert == 2 ? uint16_t((v & 0x07E0) | ((v & 0x1F) << 11) | (v >> 11))
                                                    : uint16_t((v & 0x83E0) | ((v & 0x1F) << 10) | ((v >> 10) & 0x1F));
                                memcpy(row + size_t(x) * 2, &v, 2);
                            }
                            else
                                memcpy(row + size_t(x) * fi.bytesPerBlock, block.data(), fi.bytesPerBlock);
                        }
                    }
                    D3D12_TEXTURE_COPY_LOCATION dst = {};
                    dst.pResource = t.resource.Get();
                    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                    dst.SubresourceIndex = level + face * levels;
                    D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
                    srcLoc.pResource = s_upload.Get();
                    srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    srcLoc.PlacedFootprint.Offset = a.offset;
                    srcLoc.PlacedFootprint.Footprint.Format = fi.dxgi;
                    srcLoc.PlacedFootprint.Footprint.Width = lbw * fi.blockSize;
                    srcLoc.PlacedFootprint.Footprint.Height = lbh * fi.blockSize;
                    srcLoc.PlacedFootprint.Footprint.Depth = 1;
                    srcLoc.PlacedFootprint.Footprint.RowPitch = rowPitch;
                    s_list->CopyTextureRegion(&dst, 0, 0, 0, &srcLoc, nullptr);
                }
            }
            t.contentHash = hash;
            s_stats.uploads++;
            return t.Index();
        }

        // ---- samplers ----
        std::unordered_map<uint64_t, uint32_t> s_samplers;
        // Anisotropic filtering (video option): 1 = off, else 2/4/8/16 for every linear sampler. Part of the
        // sampler cache key, so a change from the menu simply creates the new samplers on first use.
        std::atomic<int> s_anisotropy{ 1 };
        D3D12_TEXTURE_ADDRESS_MODE AddressMode(uint32_t clamp)
        {
            switch (clamp)
            {
            case 0: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
            case 1: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
            case 2: case 4: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
            default: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
            }
        }
        uint32_t GetSampler(const uint32_t* regs, uint32_t slot)
        {
            const uint32_t* f = &regs[REG_FETCH + slot * 6];
            uint32_t clampX = (f[0] >> 10) & 7, clampY = (f[0] >> 13) & 7, clampZ = (f[0] >> 16) & 7;
            uint32_t mag = (f[3] >> 19) & 3, min = (f[3] >> 21) & 3;
            bool linear = (mag == 1) || (min == 1);
            uint32_t aniso = linear ? uint32_t(s_anisotropy.load(std::memory_order_relaxed)) : 1;
            uint64_t key = clampX | (clampY << 3) | (clampZ << 6) | (uint64_t(linear) << 9) | (uint64_t(aniso) << 10);
            auto it = s_samplers.find(key);
            if (it != s_samplers.end())
                return it->second;
            if (s_samplerNext >= kSamplerHeapSize)
                return 0;
            D3D12_SAMPLER_DESC d = {};
            d.Filter = linear ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
            if (aniso > 1)
            {
                d.Filter = D3D12_FILTER_ANISOTROPIC;
                d.MaxAnisotropy = aniso;
            }
            d.AddressU = AddressMode(clampX);
            d.AddressV = AddressMode(clampY);
            d.AddressW = AddressMode(clampZ);
            d.MaxLOD = D3D12_FLOAT32_MAX;
            d.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            uint32_t index = s_samplerNext++;
            s_device->CreateSampler(&d, CpuHandle(s_samplerHeap.Get(), s_samplerIncrement, index));
            s_samplers[key] = index;
            return index;
        }

        // ---- shaders ----
        struct VertexInput { uint32_t usage, usageIndex, address; uint32_t origFetch = 0; uint32_t remap = 0x688; };

        std::vector<VertexInput> ContainerVertexInputs(uint64_t hash)
        {
            std::vector<VertexInput> out;
            if (const ContainerMeta* meta = GetContainerMeta(hash))
                for (size_t i = 0; i < meta->vertexElements.size(); i++)
                {
                    uint32_t v = meta->vertexElements[i];
                    out.push_back({ (v >> 12) & 0xF, (v >> 16) & 0xF, v & 0xFFF,
                                    i < meta->vertexElementFetch.size() ? meta->vertexElementFetch[i] : 0u });
                }
            return out;
        }

        std::vector<xenosraw::Interpolator> ContainerPixelInterpolators(uint64_t hash)
        {
            std::vector<xenosraw::Interpolator> out;
            if (const ContainerMeta* meta = GetContainerMeta(hash))
                for (uint32_t v : meta->interpolators)
                    out.push_back({ (v >> 4) & 0xF, v & 0xF, (v >> 8) & 0xF });
            return out;
        }

        struct ResolvedShader
        {
            std::shared_ptr<const std::vector<uint8_t>> dxil;
            uint32_t samplerMask = 0;
            std::vector<VertexInput> inputs; // vertex shaders
        };

        // `paramGenReg`: pixel shaders - register receiving the pixel position (0xFF = none).
        ResolvedShader ResolveShader(const ShaderSource& s, bool pixel, uint32_t spec, const ShaderSource* pairedPixel, uint32_t paramGenReg = 0xFF)
        {
            ResolvedShader r;
            if (!s.valid)
                return r;
            if (s.container)
            {
                r.dxil = CompileContainerShader(s.containerHash, pixel, spec);
                r.samplerMask = ContainerSamplerMask(s.containerHash, pixel);
                if (!pixel)
                    r.inputs = ContainerVertexInputs(s.containerHash);
                return r;
            }
            std::vector<xenosraw::Interpolator> interpolators;
            const std::vector<xenosraw::Interpolator>* pi = nullptr;
            uint64_t key = s.codeHash ^ (pixel ? 0x5050505050505050ull : 0);
            if (pixel && paramGenReg != 0xFF)
                key ^= (uint64_t(paramGenReg) + 1) * 0x2545F4914F6CDD1Dull;
            if (!pixel && pairedPixel && pairedPixel->valid && pairedPixel->container)
            {
                interpolators = ContainerPixelInterpolators(pairedPixel->containerHash);
                pi = &interpolators;
                key ^= pairedPixel->containerHash * 0x9E3779B97F4A7C15ull;
            }
            else if (pixel && pairedPixel && pairedPixel->valid && pairedPixel->container)
            {
                // `pairedPixel` is the vertex shader here: its exports, entry i -> register o<i>.
                if (const ContainerMeta* meta = GetContainerMeta(pairedPixel->containerHash))
                    for (size_t i = 0; i < meta->interpolators.size(); i++)
                    {
                        uint32_t v = meta->interpolators[i];
                        interpolators.push_back({ (v >> 4) & 0xF, v & 0xF, uint32_t(i) });
                    }
                pi = &interpolators;
                key ^= pairedPixel->containerHash * 0xC2B2AE3D27D4EB4Full;
            }
            auto raw = GetRawShader(s.code.data(), uint32_t(s.code.size()), pixel, key, pi, pixel ? paramGenReg : 0xFF);
            if (!raw)
                return r;
            r.dxil = raw->dxil;
            r.samplerMask = raw->samplerMask;
            for (size_t i = 0; i < raw->vertexFetchAddresses.size(); i++)
                r.inputs.push_back({ 5 /* TexCoord */, uint32_t(i), raw->vertexFetchAddresses[i] });
            return r;
        }

        // ---- vertex fetch decoding ----
        struct Fetch
        {
            uint32_t constant;   // fetch constant number (0..95)
            uint32_t offset;     // dwords
            uint32_t stride;     // dwords
            uint32_t format;
            bool isSigned, integer;
            uint32_t remap = 0x688; // output component k <- decoded component (3 bits each; 4 = 0, 5 = 1)
            int32_t expAdjust = 0;
        };

        // D3D rewrites the vertex fetches of a shader for the bound declaration, in stream order, so
        // the container's element addresses may name another fetch. Find, among the element
        // addresses, the patched fetch writing the element's original destination register, and the
        // component remap that turns its data into what the original fetch (the HLSL) expects.
        void RelocateFetches(const std::vector<uint32_t>& code, std::vector<VertexInput>& inputs)
        {
            std::vector<uint32_t> candidates;
            for (const VertexInput& in : inputs)
                candidates.push_back(in.address);
            for (VertexInput& in : inputs)
            {
                if (!(in.origFetch >> 31))
                    continue;
                uint32_t dst = in.origFetch & 0x3F, origSwz = (in.origFetch >> 8) & 0xFFF;
                int best = -1;
                for (uint32_t addr : candidates)
                {
                    size_t at = size_t(addr) * 3;
                    if (at + 2 >= code.size() || (code[at] & 0x1F) != 0 || ((code[at] >> 12) & 0x3F) != dst)
                        continue;
                    best = int(addr);
                    if (addr == in.address)
                        break;
                }
                if (best < 0)
                    continue;
                in.address = uint32_t(best);
                uint32_t runSwz = code[size_t(best) * 3 + 1] & 0xFFF;
                // dst.c = V[orig[c]] (HLSL)  ==  D[run[c]] (hardware)  ->  V[orig[c]] = D[run[c]].
                uint32_t v[4] = { 0, 1, 2, 3 };
                for (int c = 0; c < 4; c++)
                {
                    uint32_t o = (origSwz >> (3 * c)) & 7, r = (runSwz >> (3 * c)) & 7;
                    if (o < 4 && r != 7)
                        v[o] = r;
                }
                in.remap = v[0] | (v[1] << 3) | (v[2] << 6) | (v[3] << 9);
            }
        }

        bool DecodeFetches(const std::vector<uint32_t>& code, std::vector<VertexInput>& inputs, std::vector<Fetch>& out)
        {
            std::sort(inputs.begin(), inputs.end(), [](const VertexInput& a, const VertexInput& b) { return a.address < b.address; });
            // Full fetches carry the fetch constant and stride; mini fetches reuse those of the full
            // fetch they belong to - the nearest full fetch (preceding if any, else following).
            struct Full { uint32_t address, constant, stride; };
            std::vector<Full> fulls;
            for (const VertexInput& in : inputs)
            {
                size_t at = size_t(in.address) * 3;
                if (at + 2 >= code.size())
                    return false;
                uint32_t w0 = code[at], w1 = code[at + 1], w2 = code[at + 2];
                if (!((w1 >> 30) & 1))
                    fulls.push_back({ in.address, ((w0 >> 20) & 0x1F) * 3 + ((w0 >> 25) & 3), w2 & 0xFF });
            }
            for (const VertexInput& in : inputs)
            {
                size_t at = size_t(in.address) * 3;
                uint32_t w0 = code[at], w1 = code[at + 1], w2 = code[at + 2];
                bool mini = (w1 >> 30) & 1;
                uint32_t constant = 0, stride = 0;
                if (!mini)
                {
                    constant = ((w0 >> 20) & 0x1F) * 3 + ((w0 >> 25) & 3);
                    stride = w2 & 0xFF;
                }
                else if (!fulls.empty())
                {
                    const Full* best = nullptr;
                    for (const Full& f : fulls)
                        if (f.address < in.address)
                            best = &f;
                    if (!best)
                        best = &fulls.front();
                    constant = best->constant;
                    stride = best->stride;
                }
                int32_t offset = int32_t(w2 << 1) >> 9; // bits 8..30, sign extended
                out.push_back({ constant, uint32_t(offset), stride, (w1 >> 16) & 0x3F, ((w1 >> 12) & 1) != 0, ((w1 >> 13) & 1) != 0,
                                in.remap, int32_t(w1 << 2) >> 26 });
            }
            return true;
        }

        DXGI_FORMAT VertexFormat(uint32_t format, bool isSigned, bool integer, bool uintInput, uint32_t& size)
        {
            if (uintInput)
            {
                switch (format)
                {
                case 6: size = 4; return DXGI_FORMAT_R8G8B8A8_UINT;
                case 25: size = 4; return DXGI_FORMAT_R16G16_UINT;
                case 26: size = 8; return DXGI_FORMAT_R16G16B16A16_UINT;
                case 31: size = 4; return DXGI_FORMAT_R16G16_UINT;
                case 32: size = 8; return DXGI_FORMAT_R16G16B16A16_UINT;
                case 34: case 37: size = 8; return DXGI_FORMAT_R32G32_UINT;
                case 35: case 38: size = 16; return DXGI_FORMAT_R32G32B32A32_UINT;
                case 57: size = 12; return DXGI_FORMAT_R32G32B32_UINT;
                default: size = 4; return DXGI_FORMAT_R32_UINT; // packed 10_11_11, 2_10_10_10, 32
                }
            }
            switch (format)
            {
            case 6: size = 4; return isSigned ? DXGI_FORMAT_R8G8B8A8_SNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
            case 7: size = 4; return DXGI_FORMAT_R10G10B10A2_UNORM;
            case 16: case 17: size = 4; return DXGI_FORMAT_R11G11B10_FLOAT;
            case 25: size = 4; return isSigned ? DXGI_FORMAT_R16G16_SNORM : DXGI_FORMAT_R16G16_UNORM;
            case 26: size = 8; return isSigned ? DXGI_FORMAT_R16G16B16A16_SNORM : DXGI_FORMAT_R16G16B16A16_UNORM;
            case 31: size = 4; return DXGI_FORMAT_R16G16_FLOAT;
            case 32: size = 8; return DXGI_FORMAT_R16G16B16A16_FLOAT;
            case 33: case 36: size = 4; return DXGI_FORMAT_R32_FLOAT;
            case 34: case 37: size = 8; return DXGI_FORMAT_R32G32_FLOAT;
            case 35: case 38: size = 16; return DXGI_FORMAT_R32G32B32A32_FLOAT;
            case 57: size = 12; return DXGI_FORMAT_R32G32B32_FLOAT;
            default: size = 4; return DXGI_FORMAT_R8G8B8A8_UNORM;
            }
        }

        // Vertex element conversion for formats D3D12 cannot express directly: integer (unnormalized)
        // fixed-point data for float inputs, and non-float data for inputs the translated shaders
        // read as raw float bits (NORMAL/TANGENT/BINORMAL as uint4 -> asfloat).
        bool IsFloatVertexFormat(uint32_t f) { return f == 31 || f == 32 || (f >= 36 && f <= 38) || f == 57; }
        bool IsPackedNormalFormat(uint32_t f) { return f == 16 || f == 17; }
        bool NeedsConversion(uint32_t format, bool integer, bool uintInput)
        {
            if (uintInput)
                return !IsFloatVertexFormat(format) && !IsPackedNormalFormat(format) && format != 33 && format != 34 && format != 35;
            return integer && (format == 6 || format == 7 || format == 25 || format == 26);
        }
        float HalfToFloat(uint16_t h)
        {
            uint32_t sign = uint32_t(h >> 15) << 31, exp = (h >> 10) & 0x1F, mant = h & 0x3FF, bits;
            if (exp == 0)
            {
                if (!mant) bits = sign;
                else
                {
                    exp = 127 - 15 + 1;
                    while (!(mant & 0x400)) { mant <<= 1; exp--; }
                    bits = sign | (exp << 23) | ((mant & 0x3FF) << 13);
                }
            }
            else if (exp == 31) bits = sign | 0x7F800000 | (mant << 13);
            else bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
            float f;
            memcpy(&f, &bits, 4);
            return f;
        }
        void DecodeVertexElement(const uint8_t* p, uint32_t format, bool isSigned, bool integer, float out[4])
        {
            out[0] = out[1] = out[2] = 0.0f;
            out[3] = 1.0f;
            auto fixed = [&](int32_t raw, uint32_t bits) -> float {
                if (isSigned)
                {
                    int32_t v = int32_t(uint32_t(raw) << (32 - bits)) >> (32 - bits);
                    return integer ? float(v) : std::max(float(v) / float((1 << (bits - 1)) - 1), -1.0f);
                }
                uint32_t v = uint32_t(raw) & ((bits == 32) ? 0xFFFFFFFFu : ((1u << bits) - 1));
                return integer ? float(v) : float(v) / float((bits == 32) ? 4294967295.0 : double((1u << bits) - 1));
            };
            uint32_t d0, d1;
            memcpy(&d0, p, 4);
            switch (format)
            {
            case 6: for (int i = 0; i < 4; i++) out[i] = fixed(p[i], 8); break;
            case 7: out[0] = fixed(d0 & 0x3FF, 10); out[1] = fixed((d0 >> 10) & 0x3FF, 10); out[2] = fixed((d0 >> 20) & 0x3FF, 10); out[3] = fixed(d0 >> 30, 2); break;
            case 25: out[0] = fixed(d0 & 0xFFFF, 16); out[1] = fixed(d0 >> 16, 16); break;
            case 26: memcpy(&d1, p + 4, 4); out[0] = fixed(d0 & 0xFFFF, 16); out[1] = fixed(d0 >> 16, 16); out[2] = fixed(d1 & 0xFFFF, 16); out[3] = fixed(d1 >> 16, 16); break;
            case 31: out[0] = HalfToFloat(uint16_t(d0)); out[1] = HalfToFloat(uint16_t(d0 >> 16)); break;
            case 32: memcpy(&d1, p + 4, 4); out[0] = HalfToFloat(uint16_t(d0)); out[1] = HalfToFloat(uint16_t(d0 >> 16)); out[2] = HalfToFloat(uint16_t(d1)); out[3] = HalfToFloat(uint16_t(d1 >> 16)); break;
            case 33: out[0] = fixed(int32_t(d0), 32); break;
            case 36: memcpy(&out[0], p, 4); break;
            case 37: memcpy(out, p, 8); break;
            case 57: memcpy(out, p, 12); break;
            case 38: memcpy(out, p, 16); break;
            default: break;
            }
        }
        uint32_t VertexElementBytes(uint32_t format)
        {
            switch (format)
            {
            case 26: case 32: case 34: case 37: return 8;
            case 57: return 12;
            case 35: case 38: return 16;
            default: return 4;
            }
        }

        const char* kSemantics[] = { "POSITION", "BLENDWEIGHT", "BLENDINDICES", "NORMAL", "PSIZE", "TEXCOORD", "TANGENT",
                                     "BINORMAL", "TESSFACTOR", "POSITIONT", "COLOR", "FOG", "DEPTH", "SAMPLE" };
        bool IsUintUsage(uint32_t usage) { return usage == 2 || usage == 3 || usage == 6 || usage == 7; }

        // ---- pipelines ----
        std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> s_pipelines;

        // Disk cache of driver-compiled pipelines (ID3D12PipelineLibrary, cache/pipelines.bin):
        // creating a pipeline the first time costs 5-50 ms in the driver, which made the first
        // seconds of every battle stutter (~0.6 s of pipelines on entry) on every launch. Pipelines
        // are named by a hash of their content (DXIL, input layout, states), stable across runs.
        // Saved every 300 frames when new ones were stored. A driver update or another GPU
        // invalidates the file: it is then recreated empty.
        ComPtr<ID3D12PipelineLibrary> s_pipelineLib;
        std::vector<uint8_t> s_pipelineLibBlob; // must outlive s_pipelineLib
        std::filesystem::path s_pipelineLibPath;
        bool s_pipelineLibDirty = false;
        uint32_t s_pipelinesLoaded = 0, s_pipelinesCreated = 0;

        void PipelineLibraryInit()
        {
            ComPtr<ID3D12Device1> device1;
            if (FAILED(s_device->QueryInterface(IID_PPV_ARGS(&device1))))
                return;
            wchar_t exe[MAX_PATH];
            DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
            std::filesystem::path dir = std::filesystem::path(std::wstring(exe, n)).parent_path() / "cache";
            std::error_code ec;
            std::filesystem::create_directories(dir, ec);
            s_pipelineLibPath = dir / "pipelines.bin";
            if (FILE* f = _wfopen(s_pipelineLibPath.c_str(), L"rb"))
            {
                fseek(f, 0, SEEK_END);
                long size = ftell(f);
                fseek(f, 0, SEEK_SET);
                if (size > 0)
                {
                    s_pipelineLibBlob.resize(size_t(size));
                    if (fread(s_pipelineLibBlob.data(), 1, s_pipelineLibBlob.size(), f) != s_pipelineLibBlob.size())
                        s_pipelineLibBlob.clear();
                }
                fclose(f);
            }
            HRESULT hr = E_FAIL;
            if (!s_pipelineLibBlob.empty())
            {
                hr = device1->CreatePipelineLibrary(s_pipelineLibBlob.data(), s_pipelineLibBlob.size(), IID_PPV_ARGS(&s_pipelineLib));
                if (FAILED(hr))
                    LOGI("[gpu] pipeline cache not usable (0x%08X: driver or GPU changed?), starting a new one", uint32_t(hr));
                else
                    LOGI("[gpu] pipeline cache loaded (%.1f MB)", s_pipelineLibBlob.size() / 1048576.0);
            }
            if (FAILED(hr))
            {
                s_pipelineLibBlob.clear();
                if (FAILED(device1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&s_pipelineLib))))
                    s_pipelineLib.Reset();
            }
        }

        void PipelineLibrarySave()
        {
            if (!s_pipelineLib || !s_pipelineLibDirty)
                return;
            s_pipelineLibDirty = false;
            SIZE_T size = s_pipelineLib->GetSerializedSize();
            std::vector<uint8_t> data(size);
            if (!size || FAILED(s_pipelineLib->Serialize(data.data(), size)))
                return;
            LOGI("[gpu] pipeline cache: %u loaded, %u created this run, saving %.1f MB", s_pipelinesLoaded, s_pipelinesCreated,
                 size / 1048576.0);
            // File I/O off the GPU thread.
            std::thread([path = s_pipelineLibPath, data = std::move(data)]
            {
                std::filesystem::path tmp = path;
                tmp += L".tmp";
                if (FILE* f = _wfopen(tmp.c_str(), L"wb"))
                {
                    bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
                    ok = fclose(f) == 0 && ok;
                    std::error_code ec;
                    if (ok)
                        std::filesystem::rename(tmp, path, ec);
                }
            }).detach();
        }

        // Name of a pipeline in the disk cache: hash of everything that defines it.
        std::wstring PipelineName(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, uint64_t keyHash)
        {
            uint64_t h = XXH3_64bits_withSeed(d.VS.pShaderBytecode, d.VS.BytecodeLength, keyHash);
            h = XXH3_64bits_withSeed(d.PS.pShaderBytecode, d.PS.BytecodeLength, h);
            if (d.GS.BytecodeLength)
                h = XXH3_64bits_withSeed(d.GS.pShaderBytecode, d.GS.BytecodeLength, h);
            for (UINT i = 0; i < d.InputLayout.NumElements; i++)
            {
                D3D12_INPUT_ELEMENT_DESC e = d.InputLayout.pInputElementDescs[i];
                h = XXH3_64bits_withSeed(e.SemanticName, strlen(e.SemanticName), h);
                e.SemanticName = nullptr;
                h = XXH3_64bits_withSeed(&e, sizeof(e), h);
            }
            wchar_t name[24];
            swprintf(name, 24, L"P%016llX", (unsigned long long)h);
            return name;
        }

        D3D12_BLEND Blend(uint32_t f, bool alpha)
        {
            switch (f)
            {
            case 0: return D3D12_BLEND_ZERO;
            case 1: return D3D12_BLEND_ONE;
            case 4: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
            case 5: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
            case 6: return D3D12_BLEND_SRC_ALPHA;
            case 7: return D3D12_BLEND_INV_SRC_ALPHA;
            case 8: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
            case 9: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
            case 10: return D3D12_BLEND_DEST_ALPHA;
            case 11: return D3D12_BLEND_INV_DEST_ALPHA;
            case 12: case 14: return D3D12_BLEND_BLEND_FACTOR;
            case 13: case 15: return D3D12_BLEND_INV_BLEND_FACTOR;
            case 16: return D3D12_BLEND_SRC_ALPHA_SAT;
            default: return D3D12_BLEND_ONE;
            }
        }
        D3D12_BLEND_OP BlendOp(uint32_t op)
        {
            switch (op)
            {
            case 1: return D3D12_BLEND_OP_SUBTRACT;
            case 2: return D3D12_BLEND_OP_MIN;
            case 3: return D3D12_BLEND_OP_MAX;
            case 4: return D3D12_BLEND_OP_REV_SUBTRACT;
            default: return D3D12_BLEND_OP_ADD;
            }
        }
        D3D12_COMPARISON_FUNC Compare(uint32_t f)
        {
            static const D3D12_COMPARISON_FUNC map[8] = { D3D12_COMPARISON_FUNC_NEVER, D3D12_COMPARISON_FUNC_LESS, D3D12_COMPARISON_FUNC_EQUAL,
                D3D12_COMPARISON_FUNC_LESS_EQUAL, D3D12_COMPARISON_FUNC_GREATER, D3D12_COMPARISON_FUNC_NOT_EQUAL,
                D3D12_COMPARISON_FUNC_GREATER_EQUAL, D3D12_COMPARISON_FUNC_ALWAYS };
            return map[f & 7];
        }

        struct PipelineKey
        {
            const void* vs; const void* ps;
            uint32_t blend, colorMask, depthControl, topology, rtFormat, dsFormat, cutIndex;
            uint32_t raster; // bit 0 cull front, bit 1 cull back, bit 2 front face is clockwise
            uint32_t layoutHash;
        };

        ID3D12PipelineState* GetPipeline(const ResolvedShader& vs, const ResolvedShader& ps, const std::vector<D3D12_INPUT_ELEMENT_DESC>& layout,
                                         const PipelineKey& k, bool rectList, D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType)
        {
            uint64_t hash = XXH3_64bits(&k, sizeof(k)) ^ (rectList ? 0x123456789ull : 0);
            auto it = s_pipelines.find(hash);
            if (it != s_pipelines.end())
                return it->second.Get();
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = s_rootSignature.Get();
            d.VS = { vs.dxil->data(), vs.dxil->size() };
            d.PS = { ps.dxil->data(), ps.dxil->size() };
            if (rectList && s_rectGs)
                d.GS = { s_rectGs->data(), s_rectGs->size() };
            auto& rt = d.BlendState.RenderTarget[0];
            uint32_t b = k.blend;
            bool opaque = (b & 0x1F) == 1 && ((b >> 5) & 7) == 0 && ((b >> 8) & 0x1F) == 0 &&
                          ((b >> 16) & 0x1F) == 1 && ((b >> 21) & 7) == 0 && ((b >> 24) & 0x1F) == 0;
            rt.BlendEnable = !opaque;
            rt.SrcBlend = Blend(b & 0x1F, false);
            rt.BlendOp = BlendOp((b >> 5) & 7);
            rt.DestBlend = Blend((b >> 8) & 0x1F, false);
            rt.SrcBlendAlpha = Blend((b >> 16) & 0x1F, true);
            rt.BlendOpAlpha = BlendOp((b >> 21) & 7);
            rt.DestBlendAlpha = Blend((b >> 24) & 0x1F, true);
            rt.RenderTargetWriteMask = UINT8(k.colorMask & 0xF);
            d.SampleMask = UINT_MAX;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            // PA_SU_SC_MODE_CNTL culling (as Xenia: face == 0 -> front faces are counter-clockwise).
            d.RasterizerState.CullMode = (k.raster & 1) ? D3D12_CULL_MODE_FRONT : ((k.raster & 2) ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE);
            d.RasterizerState.FrontCounterClockwise = (k.raster & 4) ? FALSE : TRUE;
            d.RasterizerState.DepthClipEnable = TRUE;
            uint32_t dc = k.depthControl;
            if (k.dsFormat)
            {
                d.DepthStencilState.DepthEnable = (dc >> 1) & 1;
                d.DepthStencilState.DepthWriteMask = ((dc >> 2) & 1) ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
                d.DepthStencilState.DepthFunc = Compare((dc >> 4) & 7);
                d.DSVFormat = DXGI_FORMAT(k.dsFormat);
            }
            d.InputLayout = { layout.data(), UINT(layout.size()) };
            d.IBStripCutValue = k.cutIndex == 0 ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED
                              : (k.cutIndex == 1 ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF);
            d.PrimitiveTopologyType = topologyType;
            d.NumRenderTargets = k.rtFormat ? 1 : 0;
            d.RTVFormats[0] = DXGI_FORMAT(k.rtFormat);
            d.SampleDesc.Count = 1;
            ComPtr<ID3D12PipelineState> pso;
            // Key fields without the (per-run) shader pointers, for the stable disk-cache name.
            PipelineKey stable = k;
            stable.vs = stable.ps = nullptr;
            std::wstring name;
            if (s_pipelineLib)
            {
                name = PipelineName(d, XXH3_64bits(&stable, sizeof(stable)) ^ (rectList ? 0x123456789ull : 0));
                if (SUCCEEDED(s_pipelineLib->LoadGraphicsPipeline(name.c_str(), &d, IID_PPV_ARGS(&pso))))
                    s_pipelinesLoaded++;
            }
            if (!pso)
            {
                HRESULT hr = s_device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
                if (FAILED(hr))
                    LOGW("[gpu] pipeline creation failed (0x%08X)", uint32_t(hr));
                else
                {
                    s_pipelinesCreated++;
                    if (s_pipelineLib && SUCCEEDED(s_pipelineLib->StorePipeline(name.c_str(), pso.Get())))
                        s_pipelineLibDirty = true;
                }
            }
            s_pipelines[hash] = pso;
            return pso.Get();
        }
    }

    void Draw(const uint32_t* regs, uint32_t initiator, uint32_t indexBase, uint32_t indexSize,
              const ShaderSource& vsSource, const ShaderSource& psSource)
    {
        if (!Initialize())
            return;
        ScopedTimer drawTimer(0);
        BeginFrame();
        s_stats.draws++;
        uint32_t edramMode = regs[REG_RB_MODECONTROL] & 7;
        if (edramMode == 6)
        {
            Resolve(regs);
            return;
        }
        if (edramMode != 4 && edramMode != 5)
            return;
        uint32_t prim = initiator & 0x3F;
        uint32_t source = (initiator >> 6) & 3;
        bool index32 = (initiator >> 11) & 1;
        uint32_t count = initiator >> 16;
        // Diagnostics: BAKUGAN_DUMP_DRAW_COUNT=<n> writes the register file of the first draw with n
        // indices to regs_native.bin (compare with the Xenia renderer's regs_xenia.bin).
        {
            static const uint32_t dumpCount = [] { const char* v = getenv("BAKUGAN_DUMP_DRAW_COUNT"); return v ? uint32_t(atoi(v)) : 0u; }();
            static bool dumped = false;
            bool hasRamp = false;
            for (uint32_t slot = 0; slot < 16 && !hasRamp; slot++)
            {
                const uint32_t* f = &regs[0x4800 + slot * 6];
                hasRamp = (f[0] & 3) == 2 && (f[1] & 0x3F) == 18 && (f[2] & 0x1FFF) == 127 && ((f[2] >> 13) & 0x1FFF) == 3;
            }
            if (dumpCount && (dumpCount == 999999 ? hasRamp : count == dumpCount) && !dumped)
            {
                dumped = true;
                if (FILE* f = fopen("regs_native.bin", "wb"))
                {
                    fwrite(regs, 4, 0x5003, f);
                    fclose(f);
                }
                LOGI("[gpu] dumped registers of draw with %u indices", count);
            }
        }
        if (!count || prim == 0)
            return;

        // D3D Clear(): a screen-space rectangle drawn with D3D's clear shaders (raw VS
        // 388157F6EB93CFF4: position float3 + color float4 per vertex; raw PS EEE202984083E5BF).
        // The surface it is drawn through often aliases others at the same EDRAM base (e.g. a
        // 560-pitch 4xMSAA view of the 1280-pitch UI surface), so clear every target there.
        if (prim == 8 && !psSource.container && psSource.codeHash == 0xEEE202984083E5BFull &&
            !vsSource.container && vsSource.codeHash == 0x388157F6EB93CFF4ull)
        {
            const uint32_t* vf = &regs[REG_FETCH];
            uint32_t address = vf[0] & ~3u;
            uint32_t endian = vf[1] & 3;
            uint8_t vertex[28];
            memcpy(vertex, detail::Physical(address), sizeof(vertex));
            SwapBytes(vertex, sizeof(vertex), endian);
            float v[7];
            memcpy(v, vertex, sizeof(v));
            float clearColor[4] = { v[3], v[4], v[5], v[6] };
            uint32_t depthControl = regs[REG_RB_DEPTHCONTROL];
            uint32_t colorBase = regs[REG_RB_COLOR_INFO] & 0x7FF;
            uint32_t depthBase = regs[REG_RB_DEPTH_INFO] & 0x7FF;
            bool clearColorTargets = edramMode == 4 && (regs[REG_RB_COLOR_MASK] & 0xF);
            bool clearDepth = (depthControl & 2) && (depthControl & 4);
            bool clearStencil = depthControl & 1;
            for (auto& [key, rt] : s_targets)
            {
                uint32_t base = uint32_t(key & 0x1FFF);
                if (!rt->depth && clearColorTargets && base == colorBase)
                {
                    Transition(rt->resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                    s_list->ClearRenderTargetView(CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, rt->view), clearColor, 0, nullptr);
                }
                if (rt->depth && (clearDepth || clearStencil) && base == depthBase)
                {
                    D3D12_CLEAR_FLAGS flags = D3D12_CLEAR_FLAGS(0);
                    if (clearDepth) flags |= D3D12_CLEAR_FLAG_DEPTH;
                    if (clearStencil) flags |= D3D12_CLEAR_FLAG_STENCIL;
                    Transition(rt->resource.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
                    s_list->ClearDepthStencilView(CpuHandle(s_dsvHeap.Get(), s_dsvIncrement, rt->view), flags,
                                                  std::clamp(v[2], 0.0f, 1.0f), UINT8(regs[0x210D] & 0xFF), 0, nullptr);
                }
            }
            // Make sure targets created later at this base start cleared too: create the ones this
            // draw names now (no-op if they exist) and clear them as well.
            DLOG("[draw] D3D clear: color base %u (%g %g %g %g) depth base %u z=%g", colorBase, clearColor[0], clearColor[1], clearColor[2], clearColor[3], depthBase, v[2]);
            s_stats.clears++;
            return;
        }

        // Specialization: alpha test.
        uint32_t colorControl = regs[REG_RB_COLORCONTROL];
        uint32_t psSpec = 0;
        float alphaRef = F(regs, REG_RB_ALPHA_REF);
        static const bool noAlphaTest = getenv("BAKUGAN_NATIVE_NO_ALPHATEST") != nullptr;
        if (((colorControl >> 3) & 1) && (colorControl & 7) != 7 && !noAlphaTest)
            psSpec |= 2; // SPEC_CONSTANT_ALPHA_TEST (alpha >= threshold)

        ResolvedShader ps, vs;
        {
            ScopedTimer t(1);
            // SQ_PROGRAM_CNTL.param_gen (bit 18): the hardware writes the pixel position into
            // register SQ_CONTEXT_MISC.param_gen_pos (bits 8-15) of the pixel shader.
            uint32_t paramGen = ((regs[REG_SQ_PROGRAM_CNTL] >> 18) & 1) ? (regs[REG_SQ_CONTEXT_MISC] >> 8) & 0xFF : 0xFF;
            ps = ResolveShader(psSource, true, psSpec, &vsSource, paramGen < 16 ? paramGen : 0xFF);
            vs = ResolveShader(vsSource, false, 0, &psSource);
        }
        DLOG("[draw] prim=%u src=%u count=%u vs=%s%016llX ps=%s%016llX blend=%08X mask=%X depth=%08X colorctl=%08X mode=%u vte=%08X",
             prim, source, count, vsSource.container ? "C" : "R", (unsigned long long)(vsSource.container ? vsSource.containerHash : vsSource.codeHash),
             psSource.container ? "C" : "R", (unsigned long long)(psSource.container ? psSource.containerHash : psSource.codeHash),
             regs[REG_RB_BLENDCONTROL0], regs[REG_RB_COLOR_MASK], regs[REG_RB_DEPTHCONTROL], colorControl, edramMode, regs[REG_PA_CL_VTE_CNTL]);
        if (!vs.dxil || !ps.dxil)
        {
            DLOG("[draw]   skipped: shader (vs %d ps %d)", vs.dxil != nullptr, ps.dxil != nullptr);
            s_stats.noShader++;
            return;
        }

        // Render targets.
        uint32_t surfaceInfo = regs[REG_RB_SURFACE_INFO];
        uint32_t pitch = surfaceInfo & 0x3FFF;
        // EDRAM sample grid: a 4xMSAA surface has 2 samples per pixel horizontally, so a P-pixel
        // 4x surface and a 2P-pixel 2x/1x surface at the same base share memory column for column
        // (the title renders its 3D scene 560 px wide at 4x and resolves it as 1120 px at 2x).
        // Host targets are allocated in sample columns so both views are the same texture.
        uint32_t sampleScaleX = ((surfaceInfo >> 16) & 3) == 2 ? 2 : 1;
        uint32_t sampleScaleY = ((surfaceInfo >> 16) & 3) >= 1 ? 2 : 1;
        pitch *= sampleScaleX;
        RenderTarget* color = nullptr;
        RenderTarget* depth = nullptr;
        if (edramMode == 4)
        {
            uint32_t ci = regs[REG_RB_COLOR_INFO];
            color = GetTarget(ci & 0x7FF, pitch, ColorTargetFormat((ci >> 16) & 0xF), false);
            if (!color)
            {
                s_stats.noTarget++;
                return;
            }
            s_lastByBase[ci & 0x7FF] = color;
        }
        uint32_t depthControl = regs[REG_RB_DEPTHCONTROL];
        {
            // Features the native renderer does not implement yet: report the first use.
            static bool stencilSeen = false, mrtSeen = false;
            if ((depthControl & 1) && !stencilSeen)
            {
                stencilSeen = true;
                LOGI("[native] first draw with stencil enabled (RB_DEPTHCONTROL %08X, frame %llu) - not implemented", depthControl, (unsigned long long)s_frame);
            }
            if (edramMode == 4 && (regs[REG_RB_COLOR_MASK] & 0xFFF0) && !mrtSeen)
            {
                mrtSeen = true;
                LOGI("[native] first draw with color targets 1-3 written (RB_COLOR_MASK %08X, frame %llu) - MRT not implemented", regs[REG_RB_COLOR_MASK], (unsigned long long)s_frame);
            }
        }
        if (depthControl & 3) // stencil or z enabled
            depth = GetTarget(regs[REG_RB_DEPTH_INFO] & 0x7FF, pitch, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, true);
        if (!color && !depth)
            return;

        // Vertex inputs.
        std::vector<VertexInput> inputs = vs.inputs;
        std::vector<Fetch> fetches;
        static const bool noRelocate = getenv("BAKUGAN_NATIVE_NO_RELOCATE") != nullptr; // diagnostics
        if (!noRelocate)
            RelocateFetches(vsSource.code, inputs);
        if (!DecodeFetches(vsSource.code, inputs, fetches))
        {
            s_stats.noShader++;
            return;
        }
        std::vector<D3D12_INPUT_ELEMENT_DESC> layout;
        std::vector<uint32_t> slotConstants;
        std::vector<uint32_t> slotStrides;
        std::vector<std::pair<UINT, uint32_t>> elementEnds;
        struct Conversion { size_t element; UINT sourceSlot; uint32_t offset, format; bool isSigned, integer; uint32_t remap; int32_t expAdjust; };
        std::vector<Conversion> conversions;
        for (size_t i = 0; i < inputs.size(); i++)
        {
            const Fetch& fe = fetches[i];
            auto slot = std::find(slotConstants.begin(), slotConstants.end(), fe.constant);
            UINT slotIndex = UINT(slot - slotConstants.begin());
            if (slot == slotConstants.end())
            {
                slotConstants.push_back(fe.constant);
                slotStrides.push_back(fe.stride * 4);
            }
            uint32_t size;
            D3D12_INPUT_ELEMENT_DESC e = {};
            e.SemanticName = kSemantics[std::min<uint32_t>(inputs[i].usage, 13)];
            e.SemanticIndex = inputs[i].usageIndex;
            e.Format = VertexFormat(fe.format, fe.isSigned, fe.integer, IsUintUsage(inputs[i].usage), size);
            e.InputSlot = slotIndex;
            e.AlignedByteOffset = fe.offset * 4;
            e.InputSlotClass = D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
            bool uintInput = IsUintUsage(inputs[i].usage);
            if (NeedsConversion(fe.format, fe.integer, uintInput) ||
                ((fe.remap != 0x688 || fe.expAdjust) && !IsPackedNormalFormat(fe.format)))
            {
                // Converted on the CPU into its own float4 stream (slot assigned below).
                conversions.push_back({ layout.size(), slotIndex, fe.offset * 4, fe.format, fe.isSigned, fe.integer, fe.remap, fe.expAdjust });
                e.Format = uintInput ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32B32A32_FLOAT;
                e.AlignedByteOffset = 0;
                size = VertexElementBytes(fe.format);
            }
            layout.push_back(e);
            elementEnds.push_back({ slotIndex, fe.offset * 4 + size });
        }
        // A fetch without a stride (mini fetch first, or stride 0): the vertex spans its elements.
        for (size_t i = 0; i < slotStrides.size(); i++)
            if (slotStrides[i] == 0)
                for (auto& [slotIndex, end] : elementEnds)
                    if (slotIndex == i)
                        slotStrides[i] = std::max(slotStrides[i], (end + 3) & ~3u);
        if (slotConstants.size() + conversions.size() > 16)
            return;
        // Packed 10_11_11 normals: compile the vertex shader with SPEC_CONSTANT_R11G11B10_NORMAL.
        for (size_t i = 0; i < inputs.size(); i++)
            if (IsUintUsage(inputs[i].usage) && IsPackedNormalFormat(fetches[i].format))
            {
                ResolvedShader packed = ResolveShader(vsSource, false, 1, &psSource);
                if (packed.dxil)
                    vs.dxil = packed.dxil;
                break;
            }

        // Primitive topology and indices.
        D3D12_PRIMITIVE_TOPOLOGY topology;
        D3D12_PRIMITIVE_TOPOLOGY_TYPE topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        bool rectList = false;
        std::vector<uint32_t> indices; // converted index list (if any)
        bool indexed = source == 0;
        std::vector<uint32_t> guestIndices;
        if (indexed)
        {
            uint32_t bytesPerIndex = index32 ? 4 : 2;
            uint32_t endian = indexSize >> 30;
            ScopedTimer indexTimer(8);
            s_count[2] += count;
            const uint8_t* src = detail::Physical(indexBase);
            guestIndices.resize(count);
            for (uint32_t i = 0; i < count; i++)
            {
                uint8_t tmp[4];
                memcpy(tmp, src + size_t(i) * bytesPerIndex, bytesPerIndex);
                SwapBytes(tmp, bytesPerIndex, endian);
                guestIndices[i] = index32 ? (tmp[0] | (tmp[1] << 8) | (tmp[2] << 16) | (uint32_t(tmp[3]) << 24)) : uint32_t(tmp[0] | (tmp[1] << 8));
            }
            // Primitive reset (strip cut): the guest reset index (VGT_MULTI_PRIM_IB_RESET_INDX, usually
            // 0xFFFF for 16-bit indices) becomes 0xFFFFFFFF, the cut value of our 32-bit index buffer.
            if ((regs[REG_PA_SU_SC_MODE_CNTL] >> 21) & 1)
            {
                uint32_t resetIndex = regs[REG_VGT_MULTI_PRIM_IB_RESET_INDX] & (index32 ? 0xFFFFFFFFu : 0xFFFFu);
                for (uint32_t& v : guestIndices)
                    if (v == resetIndex)
                        v = 0xFFFFFFFFu;
            }
        }
        auto index = [&](uint32_t i) { return indexed ? guestIndices[i] : i; };
        switch (prim)
        {
        case 1: topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST; topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT; break;
        case 2: topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST; topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; break;
        case 3: topology = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP; topologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE; break;
        case 4: topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST; break;
        case 6: topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP; break;
        case 5: // fan -> list
            topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            for (uint32_t i = 2; i < count; i++) { indices.push_back(index(0)); indices.push_back(index(i - 1)); indices.push_back(index(i)); }
            break;
        case 8: // rectangle list (GS)
            topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            rectList = true;
            if (!s_rectGs)
                return;
            break;
        case 13: // quad list -> list
            topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
            for (uint32_t i = 0; i + 3 < count; i += 4)
            {
                uint32_t a = index(i), b = index(i + 1), c = index(i + 2), d = index(i + 3);
                indices.insert(indices.end(), { a, b, c, a, c, d });
            }
            break;
        default:
            return;
        }
        // Range of vertices referenced: only that part of each vertex buffer is copied.
        uint32_t minIndex = 0, maxIndex = count - 1;
        {
            const std::vector<uint32_t>* list = (prim == 5 || prim == 13) ? &indices : (indexed ? &guestIndices : nullptr);
            if (list)
            {
                uint32_t cut = 0xFFFFFFFFu;
                minIndex = UINT32_MAX;
                maxIndex = 0;
                for (uint32_t v : *list)
                    if (v != cut)
                    {
                        minIndex = std::min(minIndex, v);
                        maxIndex = std::max(maxIndex, v);
                    }
                if (minIndex == UINT32_MAX)
                    return;
            }
        }
        int32_t indexOffset = int32_t(regs[REG_VGT_INDX_OFFSET]);
        int64_t firstVertex = int64_t(minIndex) + indexOffset;
        if (firstVertex < 0)
            firstVertex = 0;
        uint32_t vertexCount = maxIndex - minIndex + 1;

        // Vertex buffers (copied with endian swap; shared between draws of the frame).
        ScopedTimer vertexTimer(3);
        D3D12_VERTEX_BUFFER_VIEW vbs[16] = {};
        const uint8_t* vbGuest[16] = {}; // guest (big-endian) source of each slot, from its first vertex
        uint32_t vbEndian[16] = {};
        uint64_t vbHash[16] = {};
        bool vbDynamic[16] = {}; // source data lives in this frame's upload ring (changes every frame)
        for (size_t i = 0; i < slotConstants.size(); i++)
        {
            const uint32_t* vf = &regs[REG_FETCH + slotConstants[i] * 2];
            uint32_t address = vf[0] & ~3u;
            uint32_t total = ((vf[1] >> 2) & 0xFFFFFF) * 4;
            uint32_t endian = vf[1] & 3;
            uint32_t stride = std::max<uint32_t>(slotStrides[i], 4);
            uint64_t start = uint64_t(firstVertex) * stride;
            if (start >= total)
                return;
            if (s_logFrame)
            {
                const uint8_t* v0 = detail::Physical(address) + start;
                char hex[200] = {};
                for (uint32_t k = 0; k < std::min<uint32_t>(stride, 64) / 4; k++)
                {
                    uint32_t w;
                    memcpy(&w, v0 + k * 4, 4);
                    snprintf(hex + strlen(hex), sizeof(hex) - strlen(hex), "%08X ", __builtin_bswap32(w));
                }
                DLOG("[draw]   vb%zu const=%u endian=%u v0: %s", i, slotConstants[i], endian, hex);
            }
            uint64_t bytes = std::min<uint64_t>(uint64_t(vertexCount) * stride, total - start);
            if (!bytes || bytes > (64u << 20) || (address & 0x1FFFFFFF) + start + bytes > 0x20000000)
                return;
            // Buffers up to 16 MB are copied whole once per frame and shared by all draws using
            // them (models share large buffers at different offsets).
            if (total <= (16u << 20))
            {
                uint64_t wholeKey = (uint64_t(address) << 32) ^ (uint64_t(total) << 2) ^ endian ^ 0x8000000000000000ull;
                PersistentBuffer& pb = s_persistent[wholeKey];
                if (pb.frame != s_frame)
                {
                    const uint8_t* srcData = detail::Physical(address);
                    uint64_t h;
                    {
                        ScopedTimer t(6);
                        h = XXH3_64bits(srcData, total);
                        s_count[0] += total;
                    }
                    // Static (same content as the last sighting) -> persistent; dynamic -> upload ring.
                    bool dynamicData = !pb.Valid() && (!pb.seen || h != pb.hash);
                    if (pb.Valid() && (h != pb.hash) && pb.size < total)
                    {
                        ReleasePersistent(pb);
                        dynamicData = true;
                    }
                    if (dynamicData)
                    {
                        ScopedTimer t(9);
                        s_count[3] += total;
                        Alloc w;
                        if (!UploadAlloc(total, 16, w))
                            return;
                        CopySwapped(w.cpu, srcData, total, endian);
                        pb.tmpCpu = w.cpu;
                        pb.tmpGpu = w.gpu;
                        pb.hash = h;
                        pb.seen = true;
                    }
                    else if (!pb.Valid() || h != pb.hash || pb.size < total)
                    {
                        ScopedTimer t(9);
                        s_count[3] += total;
                        if (!EnsurePersistent(pb, total))
                            return;
                        CopySwapped(pb.mapped, srcData, total, endian);
                        pb.hash = h;
                    }
                    pb.frame = s_frame;
                }
                D3D12_GPU_VIRTUAL_ADDRESS baseGpu = pb.Valid() ? pb.gpu : pb.tmpGpu;
                vbs[i] = { baseGpu + start, UINT(bytes), stride };
                vbGuest[i] = detail::Physical(address) + start;
                vbEndian[i] = endian;
                vbHash[i] = pb.hash ^ wholeKey ^ (start * 0x9E3779B97F4A7C15ull);
                vbDynamic[i] = !pb.Valid();
                continue;
            }
            uint64_t cacheKey = XXH3_64bits_withSeed(&start, 8, (uint64_t(address) << 32) | (bytes << 2) | endian);
            auto cached = s_vertexCache.find(cacheKey);
            if (cached != s_vertexCache.end())
            {
                vbs[i] = { cached->second, UINT(bytes), stride };
                vbGuest[i] = detail::Physical(address + uint32_t(start));
                vbEndian[i] = endian;
                vbHash[i] = cacheKey ^ s_frame;
                continue;
            }
            Alloc a;
            if (!UploadAlloc(bytes, 16, a))
                return;
            const uint8_t* guest = detail::Physical(address + uint32_t(start));
            CopySwapped(a.cpu, guest, bytes, endian);
            s_vertexCache[cacheKey] = a.gpu;
            vbs[i] = { a.gpu, UINT(bytes), stride };
            vbGuest[i] = guest;
            vbEndian[i] = endian;
            vbHash[i] = XXH3_64bits(guest, bytes) ^ endian;
        }

        // Converted elements: one float4 stream each, starting at firstVertex like the others.
        UINT slotCount = UINT(slotConstants.size());
        thread_local std::vector<uint8_t> convSource; // swapped source of the slot being converted
        uint32_t convSourceSlot = UINT32_MAX;
        for (const Conversion& c : conversions)
        {
            const D3D12_VERTEX_BUFFER_VIEW& source = vbs[c.sourceSlot];
            uint32_t available = source.StrideInBytes ? source.SizeInBytes / source.StrideInBytes : 0;
            uint32_t n = std::min(vertexCount, available);
            if (!n || !vbGuest[c.sourceSlot])
                return;
            uint64_t convKey = vbHash[c.sourceSlot] ^ (uint64_t(c.offset) << 1) ^ (uint64_t(c.format) << 20) ^ (uint64_t(c.isSigned) << 27) ^
                               (uint64_t(c.integer) << 28) ^ (uint64_t(vertexCount) << 32) ^ (uint64_t(source.StrideInBytes) << 48) ^ 0x5A5A5A5A00000000ull ^
                               (uint64_t(c.remap) << 8) ^ (uint64_t(uint32_t(c.expAdjust) & 0x3F) << 40);
            convKey = XXH3_64bits(&convKey, 8);
            Alloc a;
            if (vbDynamic[c.sourceSlot])
            {
                // Dynamic source: convert into the upload ring (shared by this frame's draws). A
                // committed buffer per frame cost ~1 ms each and piled up thousands of them.
                auto hit = s_vertexCache.find(convKey);
                if (hit != s_vertexCache.end())
                {
                    layout[c.element].InputSlot = slotCount;
                    vbs[slotCount++] = { hit->second, UINT(vertexCount * 16), 16 };
                    continue;
                }
                if (!UploadAlloc(uint64_t(vertexCount) * 16, 16, a))
                    return;
                s_vertexCache[convKey] = a.gpu;
            }
            else
            {
                PersistentBuffer& cb = s_persistent[convKey];
                if (cb.Valid() && cb.hash == convKey)
                {
                    layout[c.element].InputSlot = slotCount;
                    vbs[slotCount++] = { cb.gpu, UINT(vertexCount * 16), 16 };
                    cb.frame = s_frame;
                    continue;
                }
                if (!EnsurePersistent(cb, uint64_t(vertexCount) * 16))
                    return;
                cb.hash = convKey;
                cb.frame = s_frame;
                a = { cb.mapped, cb.gpu, 0 };
            }
            // Decoded from a swapped copy of the guest source in cached memory; `a` (upload heap,
            // write-combined) is only written, never read back.
            ScopedTimer convTimer(7);
            if (convSourceSlot != c.sourceSlot)
            {
                convSource.resize(source.SizeInBytes);
                CopySwapped(convSource.data(), vbGuest[c.sourceSlot], source.SizeInBytes, vbEndian[c.sourceSlot]);
                convSourceSlot = c.sourceSlot;
            }
            const uint8_t* src = convSource.data();
            uint32_t elementBytes = VertexElementBytes(c.format);
            s_count[1] += n;
            uint32_t v = 0;
            for (; v < n; v++)
            {
                size_t at = size_t(v) * source.StrideInBytes + c.offset;
                if (at + elementBytes > source.SizeInBytes)
                    break;
                float o[4] = {};
                DecodeVertexElement(src + at, c.format, c.isSigned, c.integer, o);
                if (c.expAdjust)
                {
                    float scale = std::ldexp(1.0f, c.expAdjust);
                    for (int k = 0; k < 4; k++)
                        o[k] *= scale;
                }
                if (c.remap != 0x688)
                {
                    float d[4] = { o[0], o[1], o[2], o[3] };
                    for (int k = 0; k < 4; k++)
                    {
                        uint32_t r = (c.remap >> (3 * k)) & 7;
                        o[k] = r < 4 ? d[r] : (r == 5 ? 1.0f : 0.0f);
                    }
                }
                memcpy(a.cpu + size_t(v) * 16, o, 16);
            }
            if (v < vertexCount)
                memset(a.cpu + size_t(v) * 16, 0, size_t(vertexCount - v) * 16);
            layout[c.element].InputSlot = slotCount;
            vbs[slotCount++] = { a.gpu, UINT(vertexCount * 16), 16 };
        }

        bool converted = prim == 5 || prim == 13;

        // Pipeline.
        PipelineKey key = {};
        key.vs = vs.dxil.get();
        key.ps = ps.dxil.get();
        key.blend = regs[REG_RB_BLENDCONTROL0];
        key.colorMask = color ? regs[REG_RB_COLOR_MASK] & 0xF : 0;
        key.depthControl = depth ? depthControl : 0;
        key.topology = uint32_t(topologyType);
        key.rtFormat = color ? uint32_t(color->format) : 0;
        key.dsFormat = depth ? uint32_t(depth->format) : 0;
        bool reset = (regs[REG_PA_SU_SC_MODE_CNTL] >> 21) & 1;
        key.cutIndex = ((prim == 6 || prim == 3) && reset && indexed) ? 2 : 0; // indices are always 32-bit here
        {
            uint32_t mode = regs[REG_PA_SU_SC_MODE_CNTL];
            bool polygonal = prim == 4 || prim == 5 || prim == 6 || prim == 13;
            if (polygonal)
            {
                if ((mode & 3) == 3)
                    return; // both faces culled
                key.raster = (mode & 3) | (((mode >> 2) & 1) << 2);
            }
        }
        key.layoutHash = uint32_t(XXH3_64bits(layout.data(), layout.size() * sizeof(D3D12_INPUT_ELEMENT_DESC)));
        for (auto& e : layout)
            key.layoutHash ^= uint32_t(XXH3_64bits(e.SemanticName, strlen(e.SemanticName)));
        ID3D12PipelineState* pso;
        {
            ScopedTimer t(4);
            pso = GetPipeline(vs, ps, layout, key, rectList, topologyType);
        }
        if (!pso)
        {
            DLOG("[draw]   skipped: pipeline");
            s_stats.noPipeline++;
            return;
        }

        // Constants.
        Alloc vsc, psc, shared;
        if (!UploadAlloc(4096, 256, vsc) || !UploadAlloc(4096, 256, psc) || !UploadAlloc(512, 256, shared))
            return;
        memcpy(vsc.cpu, &regs[REG_VS_CONST], 256 * 16);
        D3D12_GPU_VIRTUAL_ADDRESS vsReplay[kMaxReplays];
        for (uint32_t r = 0; r < kMaxReplays; r++)
            vsReplay[r] = vsc.gpu;
        if (s_fps60.load(std::memory_order_relaxed))
        {
            // Match key for the same draw in the previous frame: shaders, first vertex fetch address,
            // primitive and count (repeats are matched in order).
            uint64_t k[5] = { vsSource.container ? vsSource.containerHash : vsSource.codeHash, psSource.container ? psSource.containerHash : psSource.codeHash,
                              uint64_t(regs[REG_FETCH] & ~3u), uint64_t(prim) | (uint64_t(count) << 8), uint64_t(regs[REG_PA_CL_VTE_CNTL]) };
            uint64_t key = XXH3_64bits(k, sizeof(k));
            k[2] = 0;
            DrawConstants dc = { key, XXH3_64bits(k, sizeof(k)), {} };
            for (uint32_t r = 0; r < s_list.replays; r++)
            {
                Alloc copy;
                if (!UploadAlloc(4096, 256, copy))
                {
                    s_replayBroken = true; // the in-between lists would read the real address: no in-between frame
                    break;
                }
                memcpy(copy.cpu, &regs[REG_VS_CONST], 256 * 16);
                dc.replay[r] = reinterpret_cast<float*>(copy.cpu);
                vsReplay[r] = copy.gpu;
            }
            s_drawConstants.push_back(dc);
            const float* vsConst = reinterpret_cast<const float*>(&regs[REG_VS_CONST]);
            s_frameVs.insert(s_frameVs.end(), vsConst, vsConst + 1024);
        }
        memcpy(psc.cpu, &regs[REG_PS_CONST], 256 * 16);
        uint32_t* sc = reinterpret_cast<uint32_t*>(shared.cpu);
        memset(sc, 0, 512);
        uint32_t samplerMask = vs.samplerMask | ps.samplerMask;
        for (uint32_t slot = 0; slot < 16; slot++)
        {
            sc[16 + slot] = 1;
            sc[32 + slot] = 2;
            if (!(samplerMask & (1u << slot)))
                continue;
            uint32_t dimension;
            uint32_t srv;
            {
                ScopedTimer t(2);
                srv = GetTexture(regs, slot, dimension);
            }
            if (s_logFrame)
            {
                const uint32_t* f = &regs[REG_FETCH + slot * 6];
                DLOG("[draw]   tex%u: srv=%u fmt=%u %ux%u dim=%u tiled=%u endian=%u base=%08X pitch=%u swz=%03X clamp=%u/%u",
                     slot, srv, f[1] & 0x3F, (f[2] & 0x1FFF) + 1, ((f[2] >> 13) & 0x1FFF) + 1, (f[5] >> 9) & 3, f[0] >> 31,
                     (f[1] >> 6) & 3, (f[1] >> 12) << 12, ((f[0] >> 22) & 0x1FF) << 5, (f[3] >> 1) & 0xFFF, (f[0] >> 10) & 7, (f[0] >> 13) & 7);
            }
            uint32_t dimIndex = dimension == 2 ? 1 : (dimension == 3 ? 2 : 0);
            sc[0 * 16 + slot] = dimIndex == 0 ? srv : 0;
            sc[1 * 16 + slot] = dimIndex == 1 ? srv : 1;
            sc[2 * 16 + slot] = dimIndex == 2 ? srv : 2;
            sc[48 + slot] = GetSampler(regs, slot);
        }
        sc[64] = (regs[REG_BOOL] & 0xFFFF) | ((regs[REG_BOOL + 4] & 0xFFFF) << 16); // g_Booleans
        sc[65] = 0;                                                                  // g_SwappedTexcoords
        // Fuzzy alpha test (as Xenia use_fuzzy_alpha_epsilon): the title compares exactly and host
        // results land a hair below the reference, punching random holes (noise) in surfaces.
        float alphaThreshold = alphaRef - 1.0f / 255.0f;
        memcpy(&sc[68], &alphaThreshold, 4);                                         // g_AlphaThreshold
        // Viewport transform (see shader_compiler.cpp: oPos.xyz = oPos.xyz * g_NdcScale + g_NdcOffset * oPos.w).
        RenderTarget* target = color ? color : depth;
        uint32_t vte = regs[REG_PA_CL_VTE_CNTL];
        float xs = (vte & 1) ? F(regs, REG_PA_CL_VPORT_XSCALE) : 1.0f;
        float xo = (vte & 2) ? F(regs, REG_PA_CL_VPORT_XOFFSET) : 0.0f;
        float ys = (vte & 4) ? F(regs, REG_PA_CL_VPORT_YSCALE) : 1.0f;
        float yo = (vte & 8) ? F(regs, REG_PA_CL_VPORT_YOFFSET) : 0.0f;
        float zs = (vte & 16) ? F(regs, REG_PA_CL_VPORT_ZSCALE) : 1.0f;
        float zo = (vte & 32) ? F(regs, REG_PA_CL_VPORT_ZOFFSET) : 0.0f;
        uint32_t modeCntl = regs[REG_PA_SU_SC_MODE_CNTL];
        uint32_t windowOffset = regs[REG_PA_SC_WINDOW_OFFSET];
        int32_t wox = int32_t(windowOffset << 17) >> 17, woy = int32_t((windowOffset >> 16) << 17) >> 17;
        if ((modeCntl >> 16) & 1)
        {
            xo += float(wox);
            yo += float(woy);
        }
        if ((regs[REG_PA_SU_VTX_CNTL] & 1) == 0) // D3D9 pixel centers
        {
            xo += 0.5f;
            yo += 0.5f;
        }
        // Scissor in guest samples (window offset applies to it too, unless disabled).
        uint32_t tl = regs[REG_PA_SC_WINDOW_SCISSOR_TL], br = regs[REG_PA_SC_WINDOW_SCISSOR_BR];
        D3D12_RECT scissor = { LONG(tl & 0x3FFF), LONG((tl >> 16) & 0x3FFF), LONG(br & 0x3FFF), LONG((br >> 16) & 0x3FFF) };
        if (!(tl >> 31))
        {
            scissor.left += wox; scissor.right += wox; scissor.top += woy; scissor.bottom += woy;
        }
        scissor.left *= LONG(sampleScaleX);
        scissor.right *= LONG(sampleScaleX);
        scissor.top *= LONG(sampleScaleY);
        scissor.bottom *= LONG(sampleScaleY);
        // Internal resolution: everything in host pixels = guest samples x scale; scaled targets grow to
        // the rows this draw can touch.
        const uint32_t scale4 = target->scale4;
        const float scale = float(scale4) / 4.0f;
        if (scale4 != 4 && scissor.bottom > 0)
        {
            EnsureRows(color, uint32_t(scissor.bottom));
            EnsureRows(depth, uint32_t(scissor.bottom));
            scissor.left = ScaledEdge(scissor.left, scale4);
            scissor.right = ScaledEdge(scissor.right, scale4);
            scissor.top = ScaledEdge(scissor.top, scale4);
            scissor.bottom = ScaledEdge(scissor.bottom, scale4);
        }
        float W = float(target->width), H = float(target->height);
        xs *= float(sampleScaleX) * scale;
        xo *= float(sampleScaleX) * scale;
        ys *= float(sampleScaleY) * scale;
        yo *= float(sampleScaleY) * scale;
        DLOG("[draw]   target %ux%u vport xs=%g xo=%g ys=%g yo=%g zs=%g zo=%g c0=(%g %g %g %g) inputs=%zu",
             target->width, target->height, xs, xo, ys, yo, zs, zo, F(regs, REG_VS_CONST), F(regs, REG_VS_CONST + 1), F(regs, REG_VS_CONST + 2), F(regs, REG_VS_CONST + 3), inputs.size());
        DLOG("[draw]   ps c254=(%g %g %g %g) c255=(%g %g %g %g) b=%08X", F(regs, REG_VS_CONST + 1024 + 1016), F(regs, REG_VS_CONST + 1024 + 1017), F(regs, REG_VS_CONST + 1024 + 1018), F(regs, REG_VS_CONST + 1024 + 1019),
             F(regs, REG_VS_CONST + 1024 + 1020), F(regs, REG_VS_CONST + 1024 + 1021), F(regs, REG_VS_CONST + 1024 + 1022), F(regs, REG_VS_CONST + 1024 + 1023), sc[64]);
        for (size_t i = 0; i < inputs.size() && s_logFrame; i++)
            DLOG("[draw]   input %s%u @%u fetch const=%u off=%u stride=%u fmt=%u signed=%d int=%d remap=%03X exp=%d", kSemantics[std::min<uint32_t>(inputs[i].usage, 13)],
                 inputs[i].usageIndex, inputs[i].address, fetches[i].constant, fetches[i].offset, fetches[i].stride, fetches[i].format, fetches[i].isSigned, fetches[i].integer,
                 fetches[i].remap, fetches[i].expAdjust);
        float ndc[8] = { 2.0f * xs / W, -2.0f * ys / H, zs, 0.0f, 2.0f * xo / W - 1.0f, 1.0f - 2.0f * yo / H, zo, 0.0f };
        memcpy(&sc[72], ndc, sizeof(ndc));
        // g_PixelScale (c20): host targets use the EDRAM sample grid; pixel positions handed to
        // the shader (param gen) are in guest pixels.
        // zw: internal scale (VPOS keeps 1/scale steps inside a guest pixel, see shader_compiler.cpp).
        float pixelScale[4] = { 1.0f / (float(sampleScaleX) * scale), 1.0f / (float(sampleScaleY) * scale), scale, scale };
        memcpy(&sc[80], pixelScale, sizeof(pixelScale));

        // Bind and draw.
        D3D12_CPU_DESCRIPTOR_HANDLE rtv, dsv;
        if (color)
        {
            Transition(color->resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
            rtv = CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, color->view);
        }
        if (depth)
        {
            Transition(depth->resource.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
            dsv = CpuHandle(s_dsvHeap.Get(), s_dsvIncrement, depth->view);
        }
        s_list->OMSetRenderTargets(color ? 1 : 0, color ? &rtv : nullptr, FALSE, depth ? &dsv : nullptr);
        D3D12_VIEWPORT viewport = { 0, 0, W, H, 0.0f, 1.0f };
        s_list->RSSetViewports(1, &viewport);
        scissor.left = std::max<LONG>(scissor.left, 0);
        scissor.top = std::max<LONG>(scissor.top, 0);
        scissor.right = std::min<LONG>(scissor.right, LONG(W));
        scissor.bottom = std::min<LONG>(scissor.bottom, LONG(H));
        if (scale4 != 4 && color && depth)
        {
            scissor.right = std::min<LONG>(scissor.right, LONG(depth->width));
            scissor.bottom = std::min<LONG>(scissor.bottom, LONG(depth->height));
        }
        if (scissor.right <= scissor.left || scissor.bottom <= scissor.top)
            return;
        s_list->RSSetScissorRects(1, &scissor);
        float blendFactor[4] = { F(regs, REG_RB_BLEND_RED), F(regs, REG_RB_BLEND_RED + 1), F(regs, REG_RB_BLEND_RED + 2), F(regs, REG_RB_BLEND_RED + 3) };
        s_list->OMSetBlendFactor(blendFactor);
        s_list->OMSetStencilRef((regs[0x210D] & 0xFF));
        s_list->SetPipelineState(pso);
        s_list.SetVsConstants(0, vsc.gpu, vsReplay);
        s_list->SetGraphicsRootConstantBufferView(1, psc.gpu);
        s_list->SetGraphicsRootConstantBufferView(2, shared.gpu);
        D3D12_GPU_DESCRIPTOR_HANDLE srvBase = s_srvHeap->GetGPUDescriptorHandleForHeapStart();
        s_list->SetGraphicsRootDescriptorTable(3, srvBase);
        s_list->SetGraphicsRootDescriptorTable(4, srvBase);
        s_list->SetGraphicsRootDescriptorTable(5, srvBase);
        s_list->SetGraphicsRootDescriptorTable(6, s_samplerHeap->GetGPUDescriptorHandleForHeapStart());
        s_list->IASetPrimitiveTopology(topology);
        s_list->IASetVertexBuffers(0, slotCount, vbs);
        // Vertex buffers start at absolute vertex firstVertex = minIndex + offset.
        int32_t baseVertex = int32_t(int64_t(indexOffset) - firstVertex);
        if (converted || indexed)
        {
            const std::vector<uint32_t>& list = converted ? indices : guestIndices;
            if (list.empty())
                return;
            Alloc ia;
            if (!UploadAlloc(list.size() * 4, 16, ia))
                return;
            memcpy(ia.cpu, list.data(), list.size() * 4);
            D3D12_INDEX_BUFFER_VIEW ibv = { ia.gpu, UINT(list.size() * 4), DXGI_FORMAT_R32_UINT };
            s_list->IASetIndexBuffer(&ibv);
            s_list->DrawIndexedInstanced(UINT(list.size()), 1, 0, baseVertex, 0);
        }
        else
            s_list->DrawInstanced(count, 1, 0, 0); // firstVertex == offset for auto-indexed draws
        s_stats.drawn++;
        static const uint32_t flushEvery = getenv("BAKUGAN_NATIVE_FLUSH") ? uint32_t(atoi(getenv("BAKUGAN_NATIVE_FLUSH"))) : 128u;
        if (flushEvery && ++s_drawsSinceFlush >= flushEvery)
            FlushMidFrame();
    }

    void Resolve(const uint32_t* regs)
    {
        if (!Initialize())
            return;
        BeginFrame();
        uint32_t copyControl = regs[REG_RB_COPY_CONTROL];
        uint32_t surfaceInfo = regs[REG_RB_SURFACE_INFO];
        uint32_t pitch = surfaceInfo & 0x3FFF;
        // EDRAM sample grid: a 4xMSAA surface has 2 samples per pixel horizontally, so a P-pixel
        // 4x surface and a 2P-pixel 2x/1x surface at the same base share memory column for column
        // (the title renders its 3D scene 560 px wide at 4x and resolves it as 1120 px at 2x).
        // Host targets are allocated in sample columns so both views are the same texture.
        uint32_t sampleScaleX = ((surfaceInfo >> 16) & 3) == 2 ? 2 : 1;
        uint32_t sampleScaleY = ((surfaceInfo >> 16) & 3) >= 1 ? 2 : 1;
        pitch *= sampleScaleX;
        uint32_t source = copyControl & 7;
        uint32_t command = (copyControl >> 20) & 3;
        RenderTarget* color = nullptr;
        if (source < 4)
        {
            static const uint32_t kColorInfo[4] = { REG_RB_COLOR_INFO, REG_RB_COLOR1_INFO, REG_RB_COLOR2_INFO, REG_RB_COLOR3_INFO };
            uint32_t ci = regs[kColorInfo[source]];
            uint32_t base = ci & 0x7FF;
            // Prefer the target last drawn at this base (format/pitch reinterpretation).
            auto last = s_lastByBase.find(base);
            if (last != s_lastByBase.end() && last->second->guestWidth == std::min<uint32_t>(pitch, 4096))
                color = last->second;
            else
                color = GetTarget(base, pitch, ColorTargetFormat((ci >> 16) & 0xF), false);
        }
        uint32_t msaa = (surfaceInfo >> 16) & 3;
        uint32_t sx = msaa == 2 ? 2 : 1, sy = msaa >= 1 ? 2 : 1;
        uint32_t destBase = regs[REG_RB_COPY_DEST_BASE] & 0x1FFFFFFF;
        uint32_t destPitch = regs[REG_RB_COPY_DEST_PITCH] & 0x3FFF;
        uint32_t destHeight = (regs[REG_RB_COPY_DEST_PITCH] >> 16) & 0x3FFF;
        RenderTarget* sourceTarget = color;
        if (source == 4)
            sourceTarget = GetTarget(regs[REG_RB_DEPTH_INFO] & 0x7FF, pitch, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, true);
        DLOG("[draw] RESOLVE src=%u target=%s %ux%u fmt=%u dest=%08X %ux%u destinfo=%08X copyctl=%08X surface=%08X scale=%ux%u",
             source, sourceTarget ? "yes" : "no", sourceTarget ? sourceTarget->width : 0, sourceTarget ? sourceTarget->height : 0,
             sourceTarget ? uint32_t(sourceTarget->format) : 0, destBase, destPitch, destHeight, regs[REG_RB_COPY_DEST_INFO], copyControl, surfaceInfo, sx, sy);
        if (sourceTarget && command != 3 && destBase && destPitch && destHeight)
        {
            bool depthSource = sourceTarget->depth;
            DXGI_FORMAT destFormat = depthSource ? DXGI_FORMAT_R32_FLOAT : sourceTarget->format;
            // Guest size of the copy, then host size at the source's internal scale.
            uint32_t gw = std::min(destPitch, sourceTarget->guestWidth / sx), gh = std::min(destHeight, sourceTarget->guestRows / sy);
            const uint32_t scale4 = sourceTarget->scale4;
            if (scale4 != 4)
                EnsureRows(sourceTarget, gh * sy);
            uint32_t w = std::min(Scaled(gw, scale4), sourceTarget->width / sx), h = std::min(Scaled(gh, scale4), sourceTarget->height / sy);
            bool blit = depthSource || sx != 1 || sy != 1;
            auto& slot = s_resolved[destBase];
            if (!slot || slot->width != w || slot->height != h || slot->format != destFormat || slot->scale4 != scale4)
            {
                if (slot)
                    s_retired.push_back(slot->resource);
                slot = std::make_unique<Resolved>();
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
                D3D12_RESOURCE_DESC rd = {};
                rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
                rd.Width = w;
                rd.Height = h;
                rd.DepthOrArraySize = 1;
                rd.MipLevels = 1;
                rd.Format = destFormat;
                rd.SampleDesc.Count = 1;
                rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
                if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&slot->resource))) ||
                    s_rtvNext >= kRtvHeapSize)
                {
                    slot.reset();
                    return;
                }
                s_states[slot->resource.Get()] = D3D12_RESOURCE_STATE_COPY_DEST;
                slot->width = w;
                slot->height = h;
                slot->scale4 = scale4;
                slot->format = destFormat;
                slot->rtv = s_rtvNext++;
                s_device->CreateRenderTargetView(slot->resource.Get(), nullptr, CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, slot->rtv));
            }
            slot->swapRB = !depthSource && ((regs[REG_RB_COPY_DEST_INFO] >> 24) & 1);
            slot->guestWidth = gw;
            slot->guestHeight = gh;
            slot->memHash = ResolvedMemoryHash(destBase, gw, gh);
            slot->checkedFrame = s_frame; // memory checked from the next frame on
            static const char* depthConst = getenv("BAKUGAN_NATIVE_DEPTH_CONST"); // diagnostics
            if (depthSource && depthConst)
            {
                float v = float(atof(depthConst));
                float value[4] = { v, v, v, v };
                Transition(slot->resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                s_list->ClearRenderTargetView(CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, slot->rtv), value, 0, nullptr);
            }
            else if (!blit)
            {
                Transition(sourceTarget->resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
                Transition(slot->resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST);
                D3D12_TEXTURE_COPY_LOCATION dst = {};
                dst.pResource = slot->resource.Get();
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION src = {};
                src.pResource = sourceTarget->resource.Get();
                src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_BOX box = { 0, 0, 0, w, h, 1 };
                s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                s_stats.resolves++;
            }
            else if (ID3D12PipelineState* pso = GetBlitPso(destFormat))
            {
                if (!sourceTarget->depthSrv && s_srvNext < kSrvHeapSize)
                {
                    sourceTarget->depthSrv = s_srvNext++;
                    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
                    sd.Format = depthSource ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : sourceTarget->format;
                    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    sd.Texture2D.MipLevels = 1;
                    s_device->CreateShaderResourceView(sourceTarget->resource.Get(), &sd, CpuHandle(s_srvHeap.Get(), s_srvIncrement, sourceTarget->depthSrv));
                }
                if (sourceTarget->depthSrv)
                {
                    Transition(sourceTarget->resource.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                    Transition(slot->resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                    D3D12_CPU_DESCRIPTOR_HANDLE rtv = CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, slot->rtv);
                    s_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
                    D3D12_VIEWPORT vp = { 0, 0, float(w), float(h), 0, 1 };
                    D3D12_RECT sr = { 0, 0, LONG(w), LONG(h) };
                    s_list->RSSetViewports(1, &vp);
                    s_list->RSSetScissorRects(1, &sr);
                    s_list->SetGraphicsRootSignature(s_blitRoot.Get());
                    s_list->SetPipelineState(pso);
                    D3D12_GPU_DESCRIPTOR_HANDLE h0 = s_srvHeap->GetGPUDescriptorHandleForHeapStart();
                    h0.ptr += UINT64(sourceTarget->depthSrv) * s_srvIncrement;
                    s_list->SetGraphicsRootDescriptorTable(0, h0);
                    // copy_sample_select (sanitized like Xenia's SanitizeCopySampleSelect; depth is never
                    // averaged). Host sample grid: 4x sample i at (i & 1, i >> 1), 2x sample i at (0, i).
                    static const bool pointResolve = getenv("BAKUGAN_RESOLVE_POINT") != nullptr; // diagnostics: old behaviour (sample 0)
                    uint32_t select = pointResolve ? 0 : (copyControl >> 4) & 7;
                    if (msaa >= 2)
                    {
                        select = std::min(select, 6u);
                        if (depthSource)
                            select = select == 5 ? 2 : (select == 4 || select == 6) ? 0 : select;
                    }
                    else if (msaa == 1)
                    {
                        select = select == 2 ? 0 : select == 3 ? 1 : std::min(select, 4u);
                        if (depthSource && select == 4)
                            select = 0;
                    }
                    else
                        select = 0;
                    UINT consts[6] = { sx, sy, 0, 0, 1, 1 };
                    if (select < 4)
                    {
                        consts[2] = msaa >= 2 ? (select & 1) : 0;
                        consts[3] = msaa >= 2 ? (select >> 1) : select;
                    }
                    else if (msaa == 1)
                        consts[5] = 2;                            // 2x: samples 0+1 (vertical pair)
                    else
                    {
                        consts[3] = select == 5 ? 1 : 0;          // 4x: 01 = top pair, 23 = bottom pair
                        consts[4] = 2;
                        consts[5] = select == 6 ? 2 : 1;          // 0123 = all four
                    }
                    DLOG("[draw]   resolve samples: select %u -> offset %u,%u count %ux%u", select, consts[2], consts[3], consts[4], consts[5]);
                    s_list->SetGraphicsRoot32BitConstants(1, 6, consts, 0);
                    s_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    s_list->DrawInstanced(3, 1, 0, 0);
                    s_list->SetGraphicsRootSignature(s_rootSignature.Get()); // back to the main signature
                    s_stats.resolves++;
                    // The 3D scene: the frame's first large color resolve out of an MSAA surface (the HUD
                    // is drawn afterwards on a plain surface, so it is never filtered).
                    if (s_aaMode.load(std::memory_order_relaxed) && !depthSource && msaa >= 1 && gw >= 640 && gh >= 360 && s_aaFrame != s_frame)
                    {
                        s_aaFrame = s_frame;
                        DLOG("[draw]   anti-aliasing the 3D scene (%ux%u)", w, h);
                        AntiAlias(s_aaMode.load(std::memory_order_relaxed), slot->resource.Get(), slot->rtv, w, h, destFormat);
                    }
                }
            }
        }
        // Clears.
        if (color && ((copyControl >> 8) & 1))
        {
            uint32_t c = regs[REG_RB_COLOR_CLEAR];
            float value[4] = { ((c >> 16) & 0xFF) / 255.0f, ((c >> 8) & 0xFF) / 255.0f, (c & 0xFF) / 255.0f, ((c >> 24) & 0xFF) / 255.0f };
            // EDRAM aliasing: every surface placed at the same EDRAM base shares that memory, so
            // the clear applies to all of them (the title clears through the 3D scene surface and
            // then draws the UI through a wider surface at the same base).
            uint32_t base = 0;
            for (auto& [key, rt] : s_targets)
                if (rt.get() == color)
                    base = uint32_t(key & 0x1FFF);
            for (auto& [key, rt] : s_targets)
            {
                if (rt->depth || uint32_t(key & 0x1FFF) != base)
                    continue;
                Transition(rt->resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET);
                s_list->ClearRenderTargetView(CpuHandle(s_rtvHeap.Get(), s_rtvIncrement, rt->view), value, 0, nullptr);
            }
            s_stats.clears++;
        }
        if ((copyControl >> 9) & 1)
        {
            RenderTarget* depth = GetTarget(regs[REG_RB_DEPTH_INFO] & 0x7FF, pitch, DXGI_FORMAT_D32_FLOAT_S8X24_UINT, true);
            if (depth)
            {
                uint32_t d = regs[REG_RB_DEPTH_CLEAR];
                Transition(depth->resource.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE);
                s_list->ClearDepthStencilView(CpuHandle(s_dsvHeap.Get(), s_dsvIncrement, depth->view),
                                              D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, float(d >> 8) / 16777215.0f, UINT8(d & 0xFF), 0, nullptr);
            }
        }
    }

    namespace
    {
        // ---- 60 fps by interpolation ----
        // The game keeps running at 30 fps. After the real frame N+1 is drawn, its command lists are
        // executed again with every vertex shader constant (camera, object and bone matrices) halfway
        // between frame N and N+1: the in-between frame is presented first, the real one half a frame
        // later (presenter pacing thread). Draws are matched to the previous frame by key (shaders,
        // vertex address, primitive/count, viewport mode; repeats in order); frames that look like a
        // scene change / camera cut are not interpolated.
        std::vector<uint64_t> s_prevKeys;
        std::vector<uint64_t> s_prevAltKeys; // DrawConstants::altKey of the previous frame (diagnostics)
        std::vector<float> s_prevConsts; // 1024 floats per draw
        // Per draw of the previous frame, how much each constant had moved since the one before (1024 floats per draw;
        // 0 for a draw without a match). A register is blended only while it moves steadily - same direction, about the
        // same step as last time (camera, characters walking). A value that jumps between pictures - the mouth picked
        // from a sheet of mouths while talking, a sprite frame - would show half-way between two of them.
        std::vector<float> s_prevDelta;
        std::vector<uint64_t> s_prevMoved;                  // per draw of the previous frame: 256 bits, register moved (s_prevDelta valid)
        std::vector<float> s_deltaSpare;                    // buffers swapped with s_prevDelta / s_prevMoved each frame
        std::vector<uint64_t> s_movedSpare;
        // A value on a sheet's grid (a multiple of 1/32) that moves to another one by a whole cell or more: the picture
        // was swapped (the mouth's place on the sheet of mouths goes 0.5, 0.25, 0 while talking: steps, not motion).
        bool OnGrid(float v) { return std::fabs(v) <= 4 && std::fabs(v * 32 - std::round(v * 32)) < 2e-3f; }
        bool Swapped(float from, float to) { return std::fabs(to - from) > 1.0f / 32 - 1e-4f && OnGrid(from) && OnGrid(to); }
        bool Steady(float now, float before)
        {
            if (now == 0)
                return true;
            if (before == 0 || (now > 0) != (before > 0))
                return false;
            const float r = now / before;
            return r > 0.4f && r < 2.5f;
        }
        // BAKUGAN_FPS60_TRACE=1: per constant register, how often it made a draw jump / was left unblended (reversed,
        // speed change), with the last values seen; the most frequent ones go to the log with the statistics.
        struct RegTrace
        {
            uint32_t count[256] = {};
            float from[256][4] = {}, to[256][4] = {};
            void Add(uint32_t reg, const float* a, const float* b)
            {
                count[reg]++;
                memcpy(from[reg], a + reg * 4, 16);
                memcpy(to[reg], b + reg * 4, 16);
            }
            void Log(const char* what)
            {
                uint32_t order[256];
                for (uint32_t i = 0; i < 256; i++)
                    order[i] = i;
                std::partial_sort(order, order + 6, order + 256, [&](uint32_t x, uint32_t y) { return count[x] > count[y]; });
                for (uint32_t i = 0; i < 6 && count[order[i]]; i++)
                {
                    uint32_t r = order[i];
                    LOGI("[gpu] 60 fps trace %s: c%u x%u, last (%g, %g, %g, %g) -> (%g, %g, %g, %g)", what, r, count[r],
                         from[r][0], from[r][1], from[r][2], from[r][3], to[r][0], to[r][1], to[r][2], to[r][3]);
                }
                *this = {};
            }
        };
        const bool s_ipTrace = getenv("BAKUGAN_FPS60_TRACE") != nullptr;
        RegTrace s_traceJump, s_traceReverse, s_traceRate;
        ComPtr<ID3D12CommandAllocator> s_restoreAllocator, s_afterAllocator;
        ComPtr<ID3D12GraphicsCommandList> s_restoreList;
        ComPtr<ID3D12GraphicsCommandList> s_afterList[kMaxReplays]; // after in-between k: copies its picture out
        // Pacing (phase 4 of the interpolation plan). The game's frames start on the emulated vblank (kernel
        // video.cpp: an exact 16.667 ms schedule) and reach Swap a few ms later, so each picture gets the emulated
        // time it stands for - the real frame its vblank, the in-between one the vblank before - and is shown a fixed
        // delay later: evenly spaced whatever the game's processing time. The delay covers the GPU work of the
        // in-between picture (measured with timestamps) and is put mid-way between two display vblanks.
        int64_t s_emuBase = 0;         // emulated vblank grid: time of the vblank number s_emuBaseCount
        uint32_t s_emuBaseCount = 0;
        int64_t s_paceLastDue = 0;     // its present time
        uint32_t s_paceLastCount = 0;  // emulated vblank of the last paced game frame
        int64_t s_paceFrameE = 0;      // emulated time of the last interpolated frame (for the GPU ready time)
        uint32_t s_paceFrameN = 0;     // ... its in-between pictures
        double s_paceFrameSpacingMs = 0; // ... and the emulated time between its pictures
        double s_paceDelayMs = 0.0;    // emulated time -> on screen (0: not set yet)
        double s_paceReady[64] = {};   // the in-between picture done on the GPU, after its frame's emulated vblank (ms)
        uint32_t s_paceReadyCount = 0;
        int64_t s_paceSlack = 0;       // since when the delay could be a refresh shorter (0: it could not)
        struct PaceStats { uint64_t frames = 0, pictures = 0, late = 0, dropped = 0, rebased = 0, pushed = 0, readySamples = 0, betweens = 0;
                           double delayMs = 0, readyMs = 0, readyMaxMs = 0;
                           // Diagnostics: arrival after the last emulated vblank (ms buckets 4,8,12,16.7,25,33,more),
                           // emulated vblanks between frames (1,2,3,4+).
                           uint64_t sinceVblank[7] = {}, vblanks[4] = {};
                           double displayMs = 0; } s_paceStats;

        ComPtr<ID3D12Fence> s_fence;
        uint64_t s_fenceValue = 0;
        HANDLE s_fenceEvent = nullptr;
        double s_swapIntervalMs = 33.3;
        LARGE_INTEGER s_lastSwap = {};
        struct InterpolationStats { uint64_t frames = 0, interpolated = 0, cuts = 0, draws = 0, matched = 0, blended = 0, paused = 0, gpuSamples = 0;
                                    double passMs = 0, waitMs = 0, captureMs = 0, blendMs = 0, realGpuMs = 0, replayGpuMs = 0, lateWaitMs = 0;
                                    // Why something was not blended (diagnostics, phase 0 of the interpolation plan):
                                    // draws without a pair (and how many a match without the vertex address would pair),
                                    // matched draws with a jump / without any change; scene changes by cause; registers
                                    // that moved in blended-candidate draws and why each one was left at the new value.
                                    uint64_t unmatched = 0, altMatchable = 0, jumpDraws = 0, stillDraws = 0;
                                    uint64_t cutNoPrev = 0, cutFewMatched = 0, cutJumps = 0;
                                    uint64_t regsMoved = 0, regsBlended = 0, rejNoHistory = 0, rejStart = 0, rejReverse = 0, rejRate = 0, rejSwapped = 0;
                                    // Phase 2 questions: draws with some registers blended and others left at the new value
                                    // (a matrix could come out crooked), and how much a blended row that keeps its length
                                    // (rotation) shrinks half-way (linear blend instead of a rotation).
                                    uint64_t partialDraws = 0, partialRegs = 0, rotRows = 0, rotShrink1 = 0, rotShrink3 = 0, bigTurnDraws = 0;
                                    double rotShrinkMax = 0;
                                    double allocMs = 0, matchMs = 0, mixMs = 0; // parts of blendMs (interpolated frames)
                                    };
        ComPtr<ID3D12GraphicsCommandList> s_resolveReal;                   // static lists: resolve the timestamps
        ComPtr<ID3D12GraphicsCommandList> s_resolveReplays[kMaxReplays];   // [N - 1]: those of N in-between lists
        // Speed guard steps: at most this many in-between pictures (120 fps -> 60 fps before pausing them).
        uint32_t s_ipCap = kMaxReplays;
        LARGE_INTEGER s_ipCapUntil = {}; // no step back up before
        double s_ipCapBackoffSec = 10.0;
        ComPtr<ID3D12CommandAllocator> s_resolveAllocator;
        uint64_t s_timestampFreq = 0;
        // Speed guard: the in-between frames must never slow the game down. The game rate is measured
        // over 1 s windows, leaving out frames over 100 ms (loading, saving: not caused by the in-between
        // frames). A window under 27.5 fps with them on pauses them (back to plain 30 fps); they come back
        // after the pause once a window is at 29 fps or more, waiting longer after each failure.
        LARGE_INTEGER s_ipPausedUntil = {}, s_ipGoodSince = {};
        double s_ipBackoffSec = 2.0;
        // Resuming also needs room: the command processor's idle time per frame (it waits for the game)
        // must cover the measured extra cost of an in-between frame, or it would slow the game again.
        uint32_t s_winFrames = 0;
        double s_winMs = 0, s_winFps = 30.0, s_winIdleMs = 33.0;
        uint64_t s_winIdleStart = 0;
        bool s_winDone = false;
        int s_winGoodStreak = 0; // consecutive windows at >= 29 fps (resuming needs 3)
        double s_presentPlainMs = 3.0, s_presentInterpMs = 8.0; // averages of the present step
        double s_lateWaitAvgMs = 0.0; // average wait for the in-between frame at the start of the next frame
        InterpolationStats s_ipStats;

        bool s_replayInFlight = false; // the frame (and its in-between frame, if any) may still be on the GPU
        bool s_replayTimed = false;    // ... and it was an in-between frame with GPU timestamps

        // Waits until the GPU finished everything submitted so far.
        void WaitGpu()
        {
            if (!s_fence)
            {
                // Created on first use (also needed with 60 fps off: frames are presented without waiting).
                if (FAILED(s_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&s_fence))) ||
                    !(s_fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr)))
                {
                    LOGE("[gpu] could not create the frame fence");
                    s_fence.Reset();
                    Sleep(50); // nothing to wait on: give the GPU time (tried again on the next wait)
                    return;
                }
            }
            s_queue->Signal(s_fence.Get(), ++s_fenceValue);
            if (s_fence->GetCompletedValue() < s_fenceValue)
            {
                s_fence->SetEventOnCompletion(s_fenceValue, s_fenceEvent);
                WaitForSingleObject(s_fenceEvent, INFINITE);
            }
        }

        void WaitReplayDone()
        {
            if (!s_replayInFlight)
                return;
            s_replayInFlight = false;
            LARGE_INTEGER f, t0;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&t0);
            WaitGpu();
            LARGE_INTEGER t1;
            QueryPerformanceCounter(&t1);
            if (!s_replayTimed)
                return;
            s_replayTimed = false;
            double late = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
            s_ipStats.lateWaitMs += late;
            if (late < 100.0)
                s_lateWaitAvgMs += (late - s_lateWaitAvgMs) * 0.05;
            // GPU time of the frame and its in-between pictures (their timestamps are resolved by now).
            const uint32_t replays = std::min(s_paceFrameN, kMaxReplays);
            if (s_ipReadback && s_timestampFreq && replays)
            {
                uint64_t* t = nullptr;
                D3D12_RANGE range = { 0, (2 + 2 * kMaxReplays) * sizeof(uint64_t) };
                if (SUCCEEDED(s_ipReadback->Map(0, &range, reinterpret_cast<void**>(&t))))
                {
                    double tick = 1000.0 / double(s_timestampFreq);
                    bool ok = t[1] > t[0];
                    for (uint32_t k = 0; k < replays; k++)
                        ok = ok && t[3 + 2 * k] > t[2 + 2 * k];
                    if (ok)
                    {
                        s_ipStats.realGpuMs += double(t[1] - t[0]) * tick;
                        for (uint32_t k = 0; k < replays; k++)
                            s_ipStats.replayGpuMs += double(t[3 + 2 * k] - t[2 + 2 * k]) * tick;
                        s_ipStats.gpuSamples++;
                        // Pacing: when each in-between picture was done, after its frame's emulated vblank, plus the
                        // emulated time from its own to the real one's: the delay it needs (the largest one counts).
                        UINT64 gpuNow = 0, cpuNow = 0;
                        LARGE_INTEGER qf;
                        QueryPerformanceFrequency(&qf);
                        if (s_paceFrameE && SUCCEEDED(s_queue->GetClockCalibration(&gpuNow, &cpuNow)) && gpuNow >= t[3 + 2 * (replays - 1)])
                        {
                            double needs = 0;
                            for (uint32_t k = 0; k < replays; k++)
                            {
                                double ready = double(int64_t(cpuNow) - s_paceFrameE) * 1000.0 / double(qf.QuadPart) - double(gpuNow - t[3 + 2 * k]) * tick;
                                needs = std::max(needs, ready + double(replays - k) * s_paceFrameSpacingMs);
                                if (k == replays - 1 && ready > 0 && ready < 100.0)
                                {
                                    s_paceStats.readyMs += ready;
                                    s_paceStats.readyMaxMs = std::max(s_paceStats.readyMaxMs, ready);
                                    s_paceStats.readySamples++;
                                }
                            }
                            if (needs > 0 && needs < 150.0)
                                s_paceReady[s_paceReadyCount++ % 64] = needs;
                        }
                    }
                    D3D12_RANGE none = { 0, 0 };
                    s_ipReadback->Unmap(0, &none);
                }
            }
        }

        // In-between pictures per game frame wanted by the option (60 fps: 1, 120 fps: 3), no more than the display
        // shows with VSync (a 60 Hz display: 1).
        uint32_t ReplaysTarget()
        {
            int target = s_fpsTarget.load(std::memory_order_relaxed);
            if (target <= 30)
                return 0;
            uint32_t n = target >= 120 ? 3 : 1;
            // The display's limit, looked up once a second (a call to the desktop compositor).
            static uint32_t displayLimit = kMaxReplays;
            static ULONGLONG checked = 0;
            if (n > 1 && GetTickCount64() - checked >= 1000)
            {
                checked = GetTickCount64();
                displayLimit = kMaxReplays;
                int64_t vblank;
                double period;
                if (detail::PresenterVsync() && detail::PresenterDisplayVblank(vblank, period))
                {
                    LARGE_INTEGER f;
                    QueryPerformanceFrequency(&f);
                    double pictures = 33.334 / (period * 1000.0 / double(f.QuadPart)); // refreshes per game frame
                    displayLimit = uint32_t(std::clamp(std::lround(pictures) - 1, 1L, long(kMaxReplays)));
                }
            }
            if (detail::PresenterVsync())
                n = std::min(n, displayLimit);
            return std::min(n, kMaxReplays);
        }

        // In-between frames to record with the frame that starts now: none with 60 fps off or while the speed guard
        // keeps them paused (recording them costs CPU time); they come back when the pause may end.
        uint32_t ReplaysWanted()
        {
            uint32_t n = ReplaysTarget();
            if (!n)
                return 0;
            static const bool force = getenv("BAKUGAN_FPS60_FORCE") != nullptr;
            if (force)
                return n;
            if (s_ipPausedUntil.QuadPart)
            {
                LARGE_INTEGER now;
                QueryPerformanceCounter(&now);
                if (now.QuadPart < s_ipPausedUntil.QuadPart)
                    return 0;
            }
            return std::min(n, s_ipCap);
        }

        // Pacing: present times for the pictures of the game frame that just reached Swap (arrival: now) - slots
        // 0..betweens-1 the in-between pictures, slot `betweens` the real one - queued on the presenter.
        void PaceFrame(int64_t arrival, uint32_t betweens)
        {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            const double ticksPerMs = double(f.QuadPart) / 1000.0;
            const double emuPeriod = 16.667 * ticksPerMs; // kernel video.cpp VblankLoop
            int64_t eq;
            uint32_t ec;
            detail::CommandProcessorLastVblank(eq, ec);
            if (!eq)
                eq = arrival, ec = s_emuBaseCount;
            // The emulated vblank's ideal time (its thread wakes up late by up to ~1 ms, never early).
            double ideal = double(s_emuBase) + double(int32_t(ec - s_emuBaseCount)) * emuPeriod;
            double late = double(eq) - ideal;
            if (!s_emuBase || late < 0 || late > 4.0 * ticksPerMs)
            {
                if (s_emuBase && late > 0)
                    s_paceStats.rebased++; // the vblanks stopped (pause menu): a new grid
                s_emuBase = eq;
                s_emuBaseCount = ec;
                ideal = double(eq);
            }
            const int64_t E = int64_t(ideal);
            {
                double c = double(arrival - E) / ticksPerMs;
                static const double edges[6] = { 4, 8, 12, 16.7, 25, 33 };
                int b = 0;
                while (b < 6 && c >= edges[b])
                    b++;
                s_paceStats.sinceVblank[b]++;
            }
            uint32_t d = s_paceLastCount ? ec - s_paceLastCount : 2;
            if (s_paceLastCount)
                s_paceStats.vblanks[std::clamp<int>(int(d), 1, 4) - 1]++;
            s_paceLastCount = ec;
            // The pictures share the emulated time since the last frame evenly (30 fps: 16.7 ms apart with one
            // in-between picture, 8.3 ms with three).
            const double spacing = emuPeriod * double(std::clamp<uint32_t>(d, 1, 4)) / double(betweens + 1);
            int64_t display = 0;
            double displayPeriod = 0;
            // With VSync each picture goes to a display refresh; without it, straight at its time.
            bool haveDisplay = detail::PresenterVsync() && detail::PresenterDisplayVblank(display, displayPeriod);
            const double gap = haveDisplay ? displayPeriod : spacing; // the least room between two pictures
            s_paceStats.displayMs = haveDisplay ? displayPeriod / ticksPerMs : 0.0;
            // The delay: each in-between picture must be done (90% of the last 64 frames, as the delay it needed),
            // scaled (~2 ms) and presented before its display vblank, which may come up to a quarter refresh early.
            // It moves seldom - each change costs a repeated or a dropped picture -: up at once when needed, down a
            // refresh at a time after 3 s with a refresh to spare.
            const double refreshMs = gap / ticksPerMs;
            double readyMs = 15.0 + double(betweens) * spacing / ticksPerMs;
            if (s_paceReadyCount >= 16)
            {
                uint32_t n = std::min<uint32_t>(s_paceReadyCount, 64);
                double sorted[64];
                std::copy(s_paceReady, s_paceReady + n, sorted);
                std::nth_element(sorted, sorted + n * 9 / 10, sorted + n);
                readyMs = sorted[n * 9 / 10];
            }
            const double needed = readyMs + 2.0 + (haveDisplay ? 0.25 * refreshMs : 0.0) + 1.0;
            if (s_paceDelayMs < needed)
            {
                s_paceDelayMs = needed + 2.0;
                s_paceSlack = 0;
            }
            else if (s_paceDelayMs - refreshMs > needed + 1.0)
            {
                if (!s_paceSlack)
                    s_paceSlack = arrival;
                else if (arrival - s_paceSlack > 3 * f.QuadPart)
                {
                    s_paceDelayMs -= refreshMs;
                    s_paceSlack = 0;
                }
            }
            else
                s_paceSlack = 0;
            s_paceDelayMs = std::min(s_paceDelayMs, 100.0);
            // Present times: the display vblank from a quarter refresh before the picture's time on, presented half
            // a refresh before it.
            auto presentTime = [&](double x) {
                double show = x + s_paceDelayMs * ticksPerMs;
                if (!haveDisplay)
                    return show;
                double vblank = double(display) + std::ceil((show - 0.25 * displayPeriod - double(display)) / displayPeriod) * displayPeriod;
                return vblank - 0.5 * displayPeriod;
            };
            int64_t due[kMaxReplays + 1] = {};
            // The real picture first: it is always shown, a refresh after the last picture at the earliest.
            double next = presentTime(double(E));
            if (s_paceLastDue && next < double(s_paceLastDue) + 0.5 * gap)
            {
                next = double(s_paceLastDue) + gap;
                s_paceStats.pushed++;
            }
            due[betweens] = int64_t(next);
            // The in-between ones, backwards: each needs a refresh of its own between the picture before (last
            // frame's) and the one after, or it is left out (the game caught up, or a shorter delay).
            for (int k = int(betweens) - 1; k >= 0; k--)
            {
                double t = presentTime(double(E) - double(betweens - k) * spacing);
                if (t > next - 0.5 * gap || (s_paceLastDue && t < double(s_paceLastDue) + 0.5 * gap))
                {
                    s_paceStats.dropped++;
                    continue;
                }
                due[k] = int64_t(t);
                next = t;
            }
            for (uint32_t i = 0; i <= betweens; i++)
                if (due[i])
                {
                    s_paceStats.pictures++;
                    if (due[i] < arrival)
                        s_paceStats.late++;
                }
            s_paceLastDue = due[betweens];
            s_paceStats.frames++;
            s_paceStats.delayMs += s_paceDelayMs;
            s_paceStats.betweens += betweens;
            if (betweens)
            {
                s_paceFrameE = E;
                s_paceFrameN = betweens;
                s_paceFrameSpacingMs = spacing / ticksPerMs;
            }
            const char kinds[kMaxReplays + 1] = { 'P', 'P', 'P', 'P' };
            char k2[kMaxReplays + 1];
            std::copy(kinds, kinds + kMaxReplays + 1, k2);
            k2[betweens] = 'R';
            detail::PresenterQueueFrames(betweens + 1, due, k2);
        }

        // A game frame without an in-between picture (scene change) while the pictures are paced: the real one
        // goes through the presenter's queue as well, on the same grid. false: present it directly.
        bool PacedRealFrame(ID3D12Resource* front, uint32_t w, uint32_t h)
        {
            if (!s_afterList[0] || !s_paceLastCount)
                return false;
            ID3D12Resource* slot = detail::PresenterQueueTarget(0, w, h);
            if (!slot)
                return false;
            s_afterAllocator->Reset();
            s_afterList[0]->Reset(s_afterAllocator.Get(), nullptr);
            D3D12_TEXTURE_COPY_LOCATION dst = {};
            dst.pResource = slot;
            dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_TEXTURE_COPY_LOCATION src = {};
            src.pResource = front;
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            D3D12_RESOURCE_DESC rd = slot->GetDesc(), fd = front->GetDesc();
            D3D12_BOX box = { 0, 0, 0, std::min<UINT>({ w, UINT(rd.Width), UINT(fd.Width) }), std::min<UINT>({ h, rd.Height, fd.Height }), 1 };
            s_afterList[0]->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
            s_afterList[0]->Close();
            ID3D12CommandList* lists[] = { s_afterList[0].Get() };
            s_queue->ExecuteCommandLists(1, lists);
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            PaceFrame(now.QuadPart, 0);
            return true;
        }

        bool InterpolatedFrame(ID3D12Resource* front, uint32_t w, uint32_t h)
        {
            if (s_frameLists.empty() || !s_frameLists[0])
            {
                s_prevKeys.clear();
                s_prevAltKeys.clear();
                s_prevDelta.clear();
                s_prevMoved.clear();
                return false;
            }
            if (!s_restoreList)
            {
                if (FAILED(s_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_restoreAllocator))) ||
                    FAILED(s_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_restoreAllocator.Get(), nullptr, IID_PPV_ARGS(&s_restoreList))) ||
                    FAILED(s_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_afterAllocator))) ||
                    [] {
                        // One allocator for all: each list is closed before the next is made (a new list records).
                        for (auto& l : s_afterList)
                        {
                            if (FAILED(s_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_afterAllocator.Get(), nullptr, IID_PPV_ARGS(&l))))
                                return true;
                            l->Close();
                        }
                        return false;
                    }())
                {
                    s_restoreList.Reset();
                    for (auto& l : s_afterList)
                        l.Reset();
                    s_fps60 = false;
                    LOGE("[gpu] 60 fps: could not create the replay objects, turned off");
                    return false;
                }
                s_restoreList->Close();
                // GPU timing of the real and in-between executions (optional).
                D3D12_QUERY_HEAP_DESC qd = { D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2 + 2 * kMaxReplays, 0 };
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_READBACK };
                D3D12_RESOURCE_DESC bd = {};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = (2 + 2 * kMaxReplays) * sizeof(uint64_t);
                bd.Height = 1;
                bd.DepthOrArraySize = 1;
                bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (SUCCEEDED(s_device->CreateQueryHeap(&qd, IID_PPV_ARGS(&s_ipQueries))) &&
                    SUCCEEDED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&s_ipReadback))) &&
                    SUCCEEDED(s_queue->GetTimestampFrequency(&s_timestampFreq)) &&
                    SUCCEEDED(s_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&s_resolveAllocator))))
                {
                    auto make = [&](ComPtr<ID3D12GraphicsCommandList>& list, UINT first, UINT count) {
                        if (FAILED(s_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_resolveAllocator.Get(), nullptr, IID_PPV_ARGS(&list))))
                            return;
                        list->ResolveQueryData(s_ipQueries.Get(), D3D12_QUERY_TYPE_TIMESTAMP, first, count, s_ipReadback.Get(), first * sizeof(uint64_t));
                        list->Close();
                    };
                    make(s_resolveReal, 0, 2);
                    for (uint32_t k = 0; k < kMaxReplays; k++)
                        make(s_resolveReplays[k], 2, 2 * (k + 1));
                }
                else
                    s_ipQueries.Reset();
            }
            LARGE_INTEGER f, t0, t1;
            QueryPerformanceFrequency(&f);
            QueryPerformanceCounter(&t0);
            auto since = [&](const LARGE_INTEGER& a) { LARGE_INTEGER b; QueryPerformanceCounter(&b); return double(b.QuadPart - a.QuadPart) * 1000.0 / double(f.QuadPart); };
            if (s_resolveReal && s_ipQueryStarted)
            {
                ID3D12CommandList* resolve[] = { s_resolveReal.Get() };
                s_queue->ExecuteCommandLists(1, resolve);
            }
            // No wait for the GPU: the in-between frame has lists of its own (recorded with the real ones) reading
            // their own copies of the VS constants, so it is queued right behind the real frame.
            s_ipStats.waitMs += since(t0);
            LARGE_INTEGER tc;
            QueryPerformanceCounter(&tc);
            // Presenter queue slots: 0..replays-1 = the in-between pictures, then the real one (pictures of two
            // frames ago in those slots are shown first).
            const uint32_t pictures = s_list.replays;
            ID3D12Resource* betweenCopy[kMaxReplays] = {};
            for (uint32_t k = 0; k < pictures; k++)
                if (!(betweenCopy[k] = detail::PresenterQueueTarget(k, w, h)))
                    return false;
            ID3D12Resource* realCopy = detail::PresenterQueueTarget(pictures, w, h);
            s_ipStats.captureMs += since(tc);
            if (!realCopy)
                return false;
            LARGE_INTEGER tb;
            QueryPerformanceCounter(&tb);

            // Match the draws with the previous frame and blend their vertex constants. Only the registers that
            // changed are looked at (a bit per register: about a third of a character's in battle), and the buffers
            // are kept from frame to frame: ~400 draws a frame in battle.
            size_t n = s_drawConstants.size();
            std::vector<uint64_t> keys(n), altKeys(n);
            std::vector<float> real;
            real.swap(s_frameVs); // the real constants (CPU copy); s_frameVs gets a spare buffer back below
            if (real.size() != n * 1024)
                return false;
            for (size_t i = 0; i < n; i++)
            {
                keys[i] = s_drawConstants[i].key;
                altKeys[i] = s_drawConstants[i].altKey;
            }
            std::unordered_map<uint64_t, std::vector<uint32_t>> prevByKey;
            prevByKey.reserve(s_prevKeys.size());
            for (uint32_t j = 0; j < s_prevKeys.size(); j++)
                prevByKey[s_prevKeys[j]].push_back(j);
            std::unordered_map<uint64_t, uint32_t> used;
            std::vector<int32_t> blend(n, -1);
            std::vector<float>& delta = s_deltaSpare; // valid only for the registers in `moved`
            delta.resize(n * 1024);
            std::vector<uint64_t>& moved = s_movedSpare; // 256 bits per draw: the register changed since the pair
            moved.assign(n * 4, 0);
            const bool history = s_prevMoved.size() == s_prevKeys.size() * 4 && s_prevDelta.size() >= s_prevKeys.size() * 1024;
            auto prevMoved = [&](uint32_t j, uint32_t reg) { return history && (s_prevMoved[size_t(j) * 4 + (reg >> 6)] >> (reg & 63) & 1); };
            const double allocMs = since(tb);
            size_t matched = 0, jumps = 0, still = 0;
            std::vector<uint8_t> prevPaired(s_prevKeys.size(), 0);
            std::vector<uint32_t> unpaired;
            for (size_t i = 0; i < n; i++)
            {
                auto it = prevByKey.find(keys[i]);
                if (it == prevByKey.end())
                {
                    unpaired.push_back(uint32_t(i));
                    continue;
                }
                uint32_t& u = used[keys[i]];
                if (u >= it->second.size())
                {
                    unpaired.push_back(uint32_t(i));
                    continue;
                }
                uint32_t j = it->second[u++];
                prevPaired[j] = 1;
                matched++;
                const float* a = &s_prevConsts[size_t(j) * 1024];
                const float* b = &real[i * 1024];
                if (memcmp(a, b, 4096) == 0) // nothing moved (most draws of menus and interface): no work
                {
                    still++;
                    continue;
                }
                bool jump = false, changed = false;
                float* d = &delta[i * 1024];
                uint64_t* mask = &moved[i * 4];
                for (uint32_t reg = 0; reg < 256; reg++)
                {
                    const float* x = a + reg * 4;
                    const float* y = b + reg * 4;
                    if (x[0] == y[0] && x[1] == y[1] && x[2] == y[2] && x[3] == y[3])
                        continue;
                    float m = 0;
                    bool finite = true;
                    for (uint32_t c = 0; c < 4; c++)
                    {
                        finite &= std::isfinite(x[c]) && std::isfinite(y[c]);
                        m = std::max(m, std::max(std::fabs(x[c]), std::fabs(y[c])));
                    }
                    if (!finite)
                        continue; // never blended
                    mask[reg >> 6] |= 1ull << (reg & 63);
                    changed = true;
                    const float* h = prevMoved(j, reg) ? &s_prevDelta[size_t(j) * 1024 + reg * 4] : nullptr;
                    for (uint32_t c = 0; c < 4; c++)
                    {
                        float step = y[c] - x[c];
                        d[reg * 4 + c] = step;
                        // A value that changes by most of its register's size is a discontinuity - unless it moves
                        // the same way as the frame before: a fast camera or a position passing near zero
                        // (-4.1 -> 0.08 with the rest of the matrix the same) is motion, not a cut.
                        if (!jump && step != 0 && m > 1e-6f && std::fabs(step) > 0.75f * m && !(h && h[c] != 0 && Steady(step, h[c])))
                        {
                            jump = true;
                            if (s_ipTrace)
                                s_traceJump.Add(reg, a, b);
                        }
                    }
                }
                if (jump)
                    jumps++;
                else if (changed)
                    blend[i] = int32_t(j);
                else
                    still++;
            }
            // Diagnostics: draws without a pair that a match without the vertex address would pair (in order,
            // with previous draws left without a pair).
            if (!unpaired.empty() && s_prevAltKeys.size() == s_prevKeys.size())
            {
                std::unordered_map<uint64_t, std::vector<uint32_t>> freeByAlt;
                for (uint32_t j = 0; j < s_prevAltKeys.size(); j++)
                    if (!prevPaired[j])
                        freeByAlt[s_prevAltKeys[j]].push_back(j);
                std::unordered_map<uint64_t, uint32_t> usedAlt;
                for (uint32_t i : unpaired)
                {
                    auto it = freeByAlt.find(altKeys[i]);
                    if (it != freeByAlt.end() && usedAlt[altKeys[i]]++ < it->second.size())
                        s_ipStats.altMatchable++;
                }
            }
            // A scene change / camera cut moves (almost) every moving draw at once; a few jumping draws (particles, a
            // light turning) only stay at their new value. Still draws (interface, menus) do not count.
            size_t moving = matched - still; // the jumping draws included
            bool cut = s_prevKeys.empty() || matched * 2 < n || jumps * 2 > moving;
            s_ipStats.matchMs += since(tb) - allocMs;
            s_ipStats.allocMs += allocMs;
            LARGE_INTEGER tm;
            QueryPerformanceCounter(&tm);
            s_ipStats.draws += n;
            s_ipStats.matched += matched;
            s_ipStats.unmatched += n - matched;
            s_ipStats.jumpDraws += jumps;
            s_ipStats.stillDraws += still;
            auto keep = [&] {
                s_prevKeys.swap(keys);
                s_prevAltKeys.swap(altKeys);
                s_prevConsts.swap(real);
                s_prevDelta.swap(s_deltaSpare);
                s_prevMoved.swap(s_movedSpare);
                real.clear();
                s_frameVs.swap(real); // reuse the old buffer's memory for the next frame
            };
            if (cut)
            {
                s_ipStats.cuts++;
                if (s_prevKeys.empty())
                    s_ipStats.cutNoPrev++;
                else if (matched * 2 < n)
                    s_ipStats.cutFewMatched++;
                else
                    s_ipStats.cutJumps++;
                keep();
                return false;
            }
            size_t blended = 0;
            InterpolationStats st; // counted here, added to s_ipStats after the loop (kept in registers)
            const uint32_t replays = s_list.replays; // in-between frames recorded: k-th at (k + 1) / (replays + 1)
            bool blendReg[256];
            float rotLen[256][2]; // blended rotation rows: squared length before and after (0 = not a rotation)
            static const float zeros[4] = {};
            for (size_t i = 0; i < n; i++)
            {
                if (blend[i] < 0)
                    continue;
                const uint32_t j = uint32_t(blend[i]);
                const float* a = &s_prevConsts[size_t(j) * 1024];
                const float* b = &real[i * 1024];
                const uint64_t* mask = &moved[i * 4];
                uint32_t regs[256], count = 0;
                for (uint32_t w = 0; w < 4; w++)
                    for (uint64_t bits = mask[w]; bits; bits &= bits - 1)
                        regs[count++] = w * 64 + uint32_t(std::countr_zero(bits));
                uint32_t rejectedHere = 0; // registers of this draw left at the new value (not a sheet swap)
                bool bigTurn = false;      // a row turned more than 90 degrees: which way is unknown
                bool any = false;
                for (uint32_t q = 0; q < count; q++)
                {
                    const uint32_t reg = regs[q];
                    blendReg[reg] = false;
                    rotLen[reg][0] = 0;
                    st.regsMoved++;
                    const float* x = a + reg * 4;
                    const float* y = b + reg * 4;
                    const float* now = &delta[i * 1024 + reg * 4];
                    // How the register moved the frame before (0 = it was still; none at all on the first frame).
                    const float* before = prevMoved(j, reg) ? &s_prevDelta[size_t(j) * 1024 + reg * 4] : (history ? zeros : nullptr);
                    // A row whose xyz turned but kept its length is a rotation (of the object or the camera, with or
                    // without a scale; a sprite or mouth picked from a sheet does not do that): always blended - a
                    // turning bone or wheel would otherwise leave its matrix half old, half new - and its length kept
                    // (a straight blend makes a fast turn shrink: up to 90% seen when a Bakugan rolls).
                    // Squared lengths (same length within 0.2% = within 0.4% squared).
                    float sa = x[0] * x[0] + x[1] * x[1] + x[2] * x[2], sb = y[0] * y[0] + y[1] * y[1] + y[2] * y[2];
                    float turned = std::max({ std::fabs(now[0]), std::fabs(now[1]), std::fabs(now[2]) });
                    bool rotation = sa > 1e-6f && std::fabs(sa - sb) < 0.004f * sa && turned * turned > 1e-8f * sa;
                    if (rotation)
                    {
                        st.rotRows++;
                        if (x[0] * y[0] + x[1] * y[1] + x[2] * y[2] < 0)
                            bigTurn = true;
                        if (s_ipTrace) // diagnostics: how much a straight blend would shrink the row half-way
                        {
                            float mx = (x[0] + y[0]) * 0.5f, my = (x[1] + y[1]) * 0.5f, mz = (x[2] + y[2]) * 0.5f;
                            double shrink = 1.0 - std::sqrt((mx * mx + my * my + mz * mz) / (0.5 * (sa + sb)));
                            st.rotShrink1 += shrink > 0.01;
                            st.rotShrink3 += shrink > 0.03;
                            st.rotShrinkMax = std::max(st.rotShrinkMax, shrink);
                        }
                    }
                    // Steady per component; the first reason a register is not blended is counted. A component
                    // whose step is negligible next to the register's size (under 1%: the tiny drift of a bone's
                    // rotation next to its translation) does not decide.
                    float size = 0;
                    for (uint32_t c = 0; c < 4; c++)
                        size = std::max(size, std::max(std::fabs(x[c]), std::fabs(y[c])));
                    uint64_t* reject = before || rotation ? nullptr : &st.rejNoHistory;
                    for (uint32_t c = 0; c < 4 && !reject; c++)
                    {
                        if (Swapped(x[c], y[c]))
                            reject = &st.rejSwapped;
                        else if (rotation || std::fabs(now[c]) < 0.01f * size)
                            continue;
                        else if (!Steady(now[c], before[c]))
                            reject = before[c] == 0 ? &st.rejStart
                                     : (now[c] > 0) != (before[c] > 0) ? &st.rejReverse : &st.rejRate;
                    }
                    if (reject) // jumping (or starting, turning, speeding up): the new value
                    {
                        if (reject != &st.rejSwapped && reject != &st.rejNoHistory)
                            rejectedHere++;
                        if (s_ipTrace && reject == &st.rejReverse)
                            s_traceReverse.Add(reg, a, b);
                        else if (s_ipTrace && reject == &st.rejRate)
                            s_traceRate.Add(reg, a, b);
                        (*reject)++;
                        continue;
                    }
                    st.regsBlended++;
                    blendReg[reg] = true;
                    if (rotation)
                    {
                        rotLen[reg][0] = sa;
                        rotLen[reg][1] = sb;
                    }
                    any = true;
                }
                if (bigTurn) // the whole draw at its new place
                {
                    st.bigTurnDraws++;
                    any = false;
                }
                if (any && rejectedHere)
                {
                    st.partialDraws++;
                    st.partialRegs += rejectedHere;
                }
                // Into the copy each in-between list reads: it holds the real values, so only the blended registers
                // are written (16 bytes each, in register order: write-combined memory).
                for (uint32_t r = 0; any && r < replays; r++)
                {
                    float* out = s_drawConstants[i].replay[r];
                    if (!out)
                        continue;
                    const float t = float(r + 1) / float(replays + 1);
                    for (uint32_t q = 0; q < count; q++)
                    {
                        const uint32_t reg = regs[q];
                        if (!blendReg[reg])
                            continue;
                        float m[4];
                        const float* x = a + reg * 4;
                        const float* step = &delta[i * 1024 + reg * 4];
                        for (uint32_t c = 0; c < 4; c++)
                            m[c] = x[c] + step[c] * t;
                        if (rotLen[reg][0] > 0)
                        {
                            // Back to the length it has at t (exactly the spherical blend at t = 0.5).
                            float lm = m[0] * m[0] + m[1] * m[1] + m[2] * m[2];
                            float want = rotLen[reg][0] + (rotLen[reg][1] - rotLen[reg][0]) * t;
                            if (lm > 1e-12f)
                            {
                                float k = std::sqrt(want / lm);
                                m[0] *= k, m[1] *= k, m[2] *= k;
                            }
                        }
                        memcpy(out + reg * 4, m, 16);
                    }
                }
                blended += any;
            }
            s_ipStats.blended += blended;
            s_ipStats.bigTurnDraws += st.bigTurnDraws;
            s_ipStats.partialDraws += st.partialDraws;
            s_ipStats.partialRegs += st.partialRegs;
            s_ipStats.regsBlended += st.regsBlended;
            s_ipStats.regsMoved += st.regsMoved;
            s_ipStats.rejNoHistory += st.rejNoHistory;
            s_ipStats.rejRate += st.rejRate;
            s_ipStats.rejReverse += st.rejReverse;
            s_ipStats.rejStart += st.rejStart;
            s_ipStats.rejSwapped += st.rejSwapped;
            s_ipStats.rotRows += st.rotRows;
            s_ipStats.rotShrink1 += st.rotShrink1;
            s_ipStats.rotShrink3 += st.rotShrink3;
            s_ipStats.rotShrinkMax = std::max(s_ipStats.rotShrinkMax, st.rotShrinkMax);
            s_ipStats.mixMs += since(tm);
            keep();

            s_ipStats.blendMs += since(tb);
            // Second execution: every resource back to its state at the start of the frame, then the same lists.
            s_restoreAllocator->Reset();
            s_restoreList->Reset(s_restoreAllocator.Get(), nullptr);
            {
                // Keep the real picture (front is COPY_SOURCE at the end of the frame) for the presenter.
                D3D12_TEXTURE_COPY_LOCATION dst = {};
                dst.pResource = realCopy;
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION src = {};
                src.pResource = front;
                src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_RESOURCE_DESC rd = realCopy->GetDesc(), fd = front->GetDesc();
                D3D12_BOX box = { 0, 0, 0, std::min<UINT>({ w, UINT(rd.Width), UINT(fd.Width) }), std::min<UINT>({ h, rd.Height, fd.Height }), 1 };
                s_restoreList->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
            }
            std::vector<D3D12_RESOURCE_BARRIER> barriers;
            for (auto& [resource, start] : s_frameStartStates)
            {
                auto now = s_states.find(resource);
                if (now == s_states.end() || now->second == start)
                    continue;
                D3D12_RESOURCE_BARRIER b = {};
                b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                b.Transition.pResource = resource;
                b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
                b.Transition.StateBefore = now->second;
                b.Transition.StateAfter = start;
                barriers.push_back(b);
            }
            if (!barriers.empty())
                s_restoreList->ResourceBarrier(UINT(barriers.size()), barriers.data());
            s_restoreList->Close();
            // After in-between k front holds its picture (COPY_SOURCE again at the end of the frame): copied out,
            // then the resources go back to their frame-start states for the next one.
            s_afterAllocator->Reset();
            std::vector<ID3D12CommandList*> lists;
            lists.push_back(s_restoreList.Get());
            for (uint32_t k = 0; k < replays; k++)
            {
                ID3D12GraphicsCommandList* after = s_afterList[k].Get();
                after->Reset(s_afterAllocator.Get(), nullptr);
                D3D12_TEXTURE_COPY_LOCATION dst = {};
                dst.pResource = betweenCopy[k];
                dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_TEXTURE_COPY_LOCATION src = {};
                src.pResource = front;
                src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                D3D12_RESOURCE_DESC rd = betweenCopy[k]->GetDesc(), fd = front->GetDesc();
                D3D12_BOX box = { 0, 0, 0, std::min<UINT>({ w, UINT(rd.Width), UINT(fd.Width) }), std::min<UINT>({ h, rd.Height, fd.Height }), 1 };
                after->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
                if (k + 1 < replays && !barriers.empty())
                    after->ResourceBarrier(UINT(barriers.size()), barriers.data());
                after->Close();
                lists.insert(lists.end(), s_replay[k].lists.begin(), s_replay[k].lists.end());
                lists.push_back(after);
            }
            if (s_resolveReplays[replays - 1] && s_ipQueryStarted)
                lists.push_back(s_resolveReplays[replays - 1].Get());
            s_queue->ExecuteCommandLists(UINT(lists.size()), lists.data());
            // The pictures, without waiting for the GPU: the command processor goes on with the next frame of the
            // game meanwhile; BeginFrame waits (WaitReplayDone) before reusing anything. The presenter's pacing
            // thread shows them on the grid: the in-between picture first, the real one half a frame later.
            s_replayInFlight = true;
            s_replayTimed = true;
            QueryPerformanceCounter(&t1);
            PaceFrame(t1.QuadPart, replays);
            s_ipStats.passMs += double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
            s_ipStats.interpolated++;
            return true;
        }
    }

    bool Swap(uint32_t frontBuffer, uint32_t width, uint32_t height)
    {
        if (!Initialize())
            return false;
        {
            // Diagnostics: BAKUGAN_RENDER_SCALE_AT=<seconds>:<percent>[,<seconds>:<percent>...] changes the internal
            // resolution while the game runs (as the pause menu does), for tests.
            static std::vector<std::pair<double, int>> changes = [] {
                std::vector<std::pair<double, int>> v;
                if (const char* e = getenv("BAKUGAN_RENDER_SCALE_AT"))
                    for (const char* p = e; *p;)
                    {
                        double t = atof(p);
                        const char* colon = strchr(p, ':');
                        if (!colon)
                            break;
                        v.push_back({ t, atoi(colon + 1) });
                        const char* comma = strchr(colon, ',');
                        p = comma ? comma + 1 : colon + strlen(colon);
                    }
                return v;
            }();
            static const ULONGLONG start = GetTickCount64();
            while (!changes.empty() && double(GetTickCount64() - start) / 1000.0 >= changes.front().first)
            {
                detail::RendererSetRenderScale(changes.front().second);
                changes.erase(changes.begin());
            }
        }
        BeginFrame();
        ScopedTimer swapTimer(5);
        {
            LARGE_INTEGER now, f;
            QueryPerformanceCounter(&now);
            QueryPerformanceFrequency(&f);
            if (s_lastSwap.QuadPart)
            {
                double ms = double(now.QuadPart - s_lastSwap.QuadPart) * 1000.0 / double(f.QuadPart);
                if (ms < 100.0)
                {
                    s_swapIntervalMs += (ms - s_swapIntervalMs) * 0.1;
                    s_winFrames++;
                    s_winMs += ms;
                    if (s_winMs >= 1000.0)
                    {
                        uint64_t idle = detail::CommandProcessorIdleTicks();
                        s_winIdleMs = double(idle - s_winIdleStart) * 1000.0 / double(f.QuadPart) / s_winFrames;
                        s_winIdleStart = idle;
                        s_winFps = s_winFrames * 1000.0 / s_winMs;
                        s_winFrames = 0;
                        s_winMs = 0;
                        s_winDone = true;
                    }
                }
            }
            s_lastSwap = now;
        }
        Resolved* front = nullptr;
        auto it = s_resolved.find(frontBuffer & 0x1FFFFFFF);
        DLOG("[draw] SWAP front=%08X %ux%u found=%d", frontBuffer, width, height, it != s_resolved.end());
        if (it != s_resolved.end() && it->second->format == DXGI_FORMAT_R8G8B8A8_UNORM)
        {
            front = it->second.get();
            Transition(front->resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
        }

        // Diagnostics (BAKUGAN_NATIVE_DUMP_RESOLVES=1 with a logged frame): copy every resolve
        // texture to the CPU and write it to userdata/resolves/<base>.bmp after the frame.
        struct ResolveDump { uint32_t base; Resolved* r; ComPtr<ID3D12Resource> buffer; D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp; };
        std::vector<ResolveDump> dumps;
        static const bool dumpResolves = getenv("BAKUGAN_NATIVE_DUMP_RESOLVES") != nullptr;
        if (s_logFrame && dumpResolves)
        {
            for (auto& [base, r] : s_resolved)
            {
                if (r->format != DXGI_FORMAT_R8G8B8A8_UNORM && r->format != DXGI_FORMAT_R32_FLOAT)
                    continue;
                ResolveDump d{ base, r.get() };
                D3D12_RESOURCE_DESC desc = r->resource->GetDesc();
                UINT64 total = 0;
                s_device->GetCopyableFootprints(&desc, 0, 1, 0, &d.fp, nullptr, nullptr, &total);
                D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_READBACK };
                D3D12_RESOURCE_DESC bd = {};
                bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
                bd.Width = total;
                bd.Height = 1;
                bd.DepthOrArraySize = 1;
                bd.MipLevels = 1;
                bd.SampleDesc.Count = 1;
                bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
                if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&d.buffer))))
                    continue;
                if (r.get() != front)
                    Transition(r->resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE);
                D3D12_TEXTURE_COPY_LOCATION dst = {};
                dst.pResource = d.buffer.Get();
                dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                dst.PlacedFootprint = d.fp;
                D3D12_TEXTURE_COPY_LOCATION src = {};
                src.pResource = r->resource.Get();
                src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                s_list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
                dumps.push_back(std::move(d));
            }
        }
        bool fps60 = s_fps60.load(std::memory_order_relaxed);
        if (s_ipQueryStarted)
            s_list.Timestamp(s_ipQueries.Get(), 1);
        s_list->Close();
        s_listOpen = false;
        ID3D12CommandList* lists[] = { s_list.real };
        s_queue->ExecuteCommandLists(1, lists);
        s_frameLists.push_back(s_list.real);
        for (uint32_t k = 0; k < s_list.replays; k++)
            s_replay[k].lists.push_back(s_list.replay[k]);
        if (!fps60)
            s_prevKeys.clear();
        if (front)
        {
            uint32_t w = std::min(Scaled(width, front->scale4), front->width), h = std::min(Scaled(height, front->scale4), front->height);
            bool interpolate = fps60 && dumps.empty() && !s_logFrame;
            if (fps60)
                s_ipStats.frames++;
            if (interpolate)
            {
                LARGE_INTEGER now, f;
                QueryPerformanceCounter(&now);
                QueryPerformanceFrequency(&f);
                bool windowDone = s_winDone;
                s_winDone = false;
                if (windowDone)
                    s_winGoodStreak = s_winFps >= 29.0 ? s_winGoodStreak + 1 : 0;
                static const bool force = getenv("BAKUGAN_FPS60_FORCE") != nullptr; // diagnostics: no speed guard
                if (windowDone && s_ipPausedUntil.QuadPart)
                {
                    // Paused: the cost measured last (often during loading) relaxes toward a typical value
                    // (~10 s time constant), so the in-between frames get a new try and a new measurement.
                    s_presentInterpMs += (s_presentPlainMs + 2.0 - s_presentInterpMs) * 0.1;
                    s_lateWaitAvgMs *= 0.9;
                }
                double goodSec = s_ipGoodSince.QuadPart ? double(now.QuadPart - s_ipGoodSince.QuadPart) / double(f.QuadPart) : 0.0;
                double extraMs = std::max(s_presentInterpMs - s_presentPlainMs, 0.0) + s_lateWaitAvgMs;
                if (force)
                    ;
                else if (s_ipPausedUntil.QuadPart && !(now.QuadPart >= s_ipPausedUntil.QuadPart && windowDone && s_winGoodStreak >= 3 && s_winIdleMs >= extraMs + 4.0))
                    interpolate = false, s_ipStats.paused++; // paused: resume only once the game is back at ~30 fps
                else if (!s_ipPausedUntil.QuadPart && windowDone && s_winFps < 27.5 && goodSec > 1.2 && s_list.replays > 1)
                {
                    // 120 fps too much: one step down to 60 fps (one in-between picture) first.
                    s_ipCap = 1;
                    s_ipCapUntil.QuadPart = now.QuadPart + int64_t(s_ipCapBackoffSec * double(f.QuadPart));
                    LOGI("[gpu] 120 fps -> 60 fps for %.0f s or more: game at %.1f fps (idle %.1f ms per frame, in-between frames cost %.1f ms)",
                         s_ipCapBackoffSec, s_winFps, s_winIdleMs, extraMs);
                    s_ipCapBackoffSec = std::min(s_ipCapBackoffSec * 2.0, 300.0);
                    s_ipGoodSince = now;
                }
                else if (!s_ipPausedUntil.QuadPart && windowDone && s_winFps < 27.5 && goodSec > 1.2)
                {
                    // The game fell under 27.5 fps over a whole second with in-between frames on: pause them.
                    s_ipPausedUntil.QuadPart = now.QuadPart + int64_t(s_ipBackoffSec * double(f.QuadPart));
                    LOGI("[gpu] 60 fps paused for %.0f s or more: game at %.1f fps (idle %.1f ms per frame, in-between frame costs %.1f ms)",
                         s_ipBackoffSec, s_winFps, s_winIdleMs, extraMs);
                    s_ipBackoffSec = std::min(s_ipBackoffSec * 2.0, 120.0);
                    s_ipGoodSince.QuadPart = 0;
                    interpolate = false;
                    s_ipStats.paused++;
                }
                else
                {
                    if (!s_ipGoodSince.QuadPart)
                    {
                        if (s_ipPausedUntil.QuadPart)
                            LOGI("[gpu] 60 fps resumed (game at %.1f fps, idle %.1f ms per frame)", s_winFps, s_winIdleMs);
                        s_ipPausedUntil.QuadPart = 0;
                        s_ipGoodSince = now;
                    }
                    else if (double(now.QuadPart - s_ipGoodSince.QuadPart) / double(f.QuadPart) > 20.0)
                        s_ipBackoffSec = 2.0; // 20 s at full speed: forget earlier failures
                    // Stepped down from 120 fps: back up after a while at full speed with room for two more pictures.
                    if (s_ipCap < kMaxReplays && ReplaysTarget() > s_ipCap && now.QuadPart >= s_ipCapUntil.QuadPart && windowDone &&
                        goodSec > 10.0 && s_winGoodStreak >= 3 && s_winIdleMs >= 2.0 * extraMs + 4.0)
                    {
                        s_ipCap = kMaxReplays;
                        LOGI("[gpu] back to 120 fps (game at %.1f fps, idle %.1f ms per frame)", s_winFps, s_winIdleMs);
                    }
                }
            }
            // The speed guard above runs every frame; the in-between frame also needs its lists (not recorded while paused).
            if (s_list.replays == 0 || s_replayBroken)
                interpolate = false;
            for (uint32_t k = 0; k < s_list.replays; k++)
                if (s_replay[k].lists.empty())
                    interpolate = false;
            LARGE_INTEGER p0, p1, pf;
            QueryPerformanceCounter(&p0);
            bool interpolated = interpolate && InterpolatedFrame(front->resource.Get(), w, h);
            if (!interpolated && interpolate && dumps.empty() && PacedRealFrame(front->resource.Get(), w, h))
                s_replayInFlight = true;
            else if (!interpolated)
            {
                // Without waiting for the GPU (the next BeginFrame waits before reusing anything), except
                // when resolve dumps are read below.
                detail::PresentTexture(front->resource.Get(), w, h, !dumps.empty());
                s_replayInFlight = dumps.empty();
            }
            QueryPerformanceCounter(&p1);
            QueryPerformanceFrequency(&pf);
            double presentMs = double(p1.QuadPart - p0.QuadPart) * 1000.0 / double(pf.QuadPart);
            if (presentMs < 100.0)
            {
                double& avg = interpolated ? s_presentInterpMs : s_presentPlainMs;
                avg += (presentMs - avg) * 0.05;
            }
            // BAKUGAN_FPS60_STATS_FRAMES=<n>: statistics every n game frames (default 300, ~10 s).
            static const uint64_t statsFrames = [] {
                const char* e = getenv("BAKUGAN_FPS60_STATS_FRAMES");
                long v = e ? atol(e) : 0;
                return uint64_t(v >= 10 ? v : 300);
            }();
            if (fps60 && s_ipStats.frames >= statsFrames)
            {
                double perFrame = double(std::max<uint64_t>(s_ipStats.frames, 1));
                double gpuSamples = double(std::max<uint64_t>(s_ipStats.gpuSamples, 1));
                LOGI("[gpu] 60 fps timing per frame: real GPU tail %.1f ms, capture %.1f, blend %.1f, wait at next frame %.1f; GPU time real frame %.1f ms, in-between frame %.1f ms; paused frames %llu; present step %.1f ms plain, %.1f ms with in-between, idle %.1f ms per frame",
                     s_ipStats.waitMs / perFrame, s_ipStats.captureMs / perFrame, s_ipStats.blendMs / perFrame, s_ipStats.lateWaitMs / perFrame, s_ipStats.realGpuMs / gpuSamples,
                     s_ipStats.replayGpuMs / gpuSamples, (unsigned long long)s_ipStats.paused,
                     s_presentPlainMs, s_presentInterpMs, s_winIdleMs);
                LOGI("[gpu] 60 fps: %llu of %llu frames interpolated (%llu scene changes), draws matched %.0f%%, blended %.0f%%, replay + present %.1f ms",
                     (unsigned long long)s_ipStats.interpolated, (unsigned long long)s_ipStats.frames, (unsigned long long)s_ipStats.cuts,
                     s_ipStats.draws ? 100.0 * double(s_ipStats.matched) / double(s_ipStats.draws) : 0.0,
                     s_ipStats.draws ? 100.0 * double(s_ipStats.blended) / double(s_ipStats.draws) : 0.0,
                     s_ipStats.interpolated ? s_ipStats.passMs / double(s_ipStats.interpolated) : 0.0);
                auto pct = [](uint64_t part, uint64_t whole) { return whole ? 100.0 * double(part) / double(whole) : 0.0; };
                const InterpolationStats& s = s_ipStats;
                LOGI("[gpu] 60 fps why not: draws %llu = matched %llu (moving %llu, still %llu, jump %llu) + no pair %llu (%.0f%% would pair without the vertex address); "
                     "scene changes: no previous %llu, few matched %llu, many jumps %llu; "
                     "moving registers %llu: blended %.0f%%, start/new pair %.0f%%, reversed %.0f%%, speed change %.0f%%, sheet swap %.0f%%, no history %.0f%%",
                     (unsigned long long)s.draws, (unsigned long long)s.matched, (unsigned long long)(s.matched - s.stillDraws - s.jumpDraws),
                     (unsigned long long)s.stillDraws, (unsigned long long)s.jumpDraws, (unsigned long long)s.unmatched, pct(s.altMatchable, s.unmatched),
                     (unsigned long long)s.cutNoPrev, (unsigned long long)s.cutFewMatched, (unsigned long long)s.cutJumps,
                     (unsigned long long)s.regsMoved, pct(s.regsBlended, s.regsMoved), pct(s.rejStart, s.regsMoved), pct(s.rejReverse, s.regsMoved),
                     pct(s.rejRate, s.regsMoved), pct(s.rejSwapped, s.regsMoved), pct(s.rejNoHistory, s.regsMoved));
                LOGI("[gpu] 60 fps rows and matrices: blended draws %llu, with some registers left new %llu (%llu registers); "
                     "rotation rows %llu (with BAKUGAN_FPS60_TRACE, how much a straight blend would shrink: > 1%% %llu, > 3%% %llu, up to %.2f%%; length kept); draws with a row turned over 90 degrees %llu",
                     (unsigned long long)s.blended, (unsigned long long)s.partialDraws, (unsigned long long)s.partialRegs,
                     (unsigned long long)s.rotRows, (unsigned long long)s.rotShrink1, (unsigned long long)s.rotShrink3, 100.0 * s.rotShrinkMax,
                     (unsigned long long)s.bigTurnDraws);
                LOGI("[gpu] 60 fps blend cost per interpolated frame: buffers %.2f ms, match %.2f ms, mix %.2f ms",
                     s.allocMs / std::max<double>(double(s.interpolated + s.cuts), 1), s.matchMs / std::max<double>(double(s.interpolated + s.cuts), 1),
                     s.mixMs / std::max<double>(double(s.interpolated), 1));
                if (s_ipTrace)
                {
                    s_traceJump.Log("jump");
                    s_traceReverse.Log("reversed");
                    s_traceRate.Log("speed change");
                }
                if (s_paceStats.frames)
                {
                    const PaceStats& ps = s_paceStats;
                    LOGI("[gpu] 60 fps pacing: %llu frames, %.2f in-between pictures per frame, %llu pictures (%llu in-between dropped), delay %.1f ms, last in-between ready after %.1f ms (max %.1f), %llu late, %llu pushed a refresh, %llu new grids, display refresh %.3f ms",
                         (unsigned long long)ps.frames, double(ps.betweens) / double(ps.frames), (unsigned long long)ps.pictures, (unsigned long long)ps.dropped, ps.delayMs / double(ps.frames),
                         ps.readySamples ? ps.readyMs / double(ps.readySamples) : 0.0, ps.readyMaxMs, (unsigned long long)ps.late, (unsigned long long)ps.pushed,
                         (unsigned long long)ps.rebased, ps.displayMs);
                    LOGI("[gpu] 60 fps arrival after the emulated vblank (ms) <4 %llu, 4-8 %llu, 8-12 %llu, 12-16.7 %llu, 16.7-25 %llu, 25-33 %llu, more %llu; vblanks between frames 1: %llu, 2: %llu, 3: %llu, 4+: %llu",
                         (unsigned long long)ps.sinceVblank[0], (unsigned long long)ps.sinceVblank[1], (unsigned long long)ps.sinceVblank[2], (unsigned long long)ps.sinceVblank[3],
                         (unsigned long long)ps.sinceVblank[4], (unsigned long long)ps.sinceVblank[5], (unsigned long long)ps.sinceVblank[6],
                         (unsigned long long)ps.vblanks[0], (unsigned long long)ps.vblanks[1], (unsigned long long)ps.vblanks[2], (unsigned long long)ps.vblanks[3]);
                }
                s_paceStats = {};
                s_ipStats = {};
            }
        }
        else
        {
            // Nothing resolved to the front buffer: let the caller show memory, after waiting.
            ComPtr<ID3D12Fence> fence;
            s_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
            HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            s_queue->Signal(fence.Get(), 1);
            fence->SetEventOnCompletion(1, e);
            WaitForSingleObject(e, INFINITE);
            CloseHandle(e);
        }
        if (!dumps.empty())
        {
            CreateDirectoryW(L"userdata/resolves", nullptr);
            for (auto& d : dumps)
            {
                uint8_t* data = nullptr;
                if (FAILED(d.buffer->Map(0, nullptr, reinterpret_cast<void**>(&data))))
                    continue;
                uint32_t w = d.fp.Footprint.Width, h = d.fp.Footprint.Height, rowPitch = d.fp.Footprint.RowPitch;
                bool depth = d.r->format == DXGI_FORMAT_R32_FLOAT;
                std::vector<uint8_t> bmp(54 + size_t(w) * h * 4);
                auto put32 = [&](size_t o, uint32_t v) { memcpy(&bmp[o], &v, 4); };
                bmp[0] = 'B'; bmp[1] = 'M';
                put32(2, uint32_t(bmp.size())); put32(10, 54); put32(14, 40); put32(18, w); put32(22, uint32_t(-int32_t(h)));
                bmp[26] = 1; bmp[28] = 32; put32(34, w * h * 4);
                float lo = 1e30f, hi = -1e30f;
                if (depth)
                    for (uint32_t y = 0; y < h; y++)
                        for (uint32_t x = 0; x < w; x++)
                        {
                            float v; memcpy(&v, data + size_t(y) * rowPitch + x * 4, 4);
                            lo = std::min(lo, v); hi = std::max(hi, v);
                        }
                for (uint32_t y = 0; y < h; y++)
                    for (uint32_t x = 0; x < w; x++)
                    {
                        const uint8_t* px = data + size_t(y) * rowPitch + x * 4;
                        uint8_t* o = &bmp[54 + (size_t(y) * w + x) * 4];
                        if (depth)
                        {
                            float v; memcpy(&v, px, 4);
                            uint8_t g = uint8_t(hi > lo ? (v - lo) / (hi - lo) * 255.0f : 0);
                            o[0] = o[1] = o[2] = g; o[3] = 255;
                        }
                        else
                        {
                            o[0] = px[2]; o[1] = px[1]; o[2] = px[0]; o[3] = 255; // BGRA
                        }
                    }
                d.buffer->Unmap(0, nullptr);
                char name[64];
                snprintf(name, sizeof(name), "userdata/resolves/%08X_%ux%u%s.bmp", d.base, w, h, depth ? "_depth" : "");
                if (FILE* f = fopen(name, "wb"))
                {
                    fwrite(bmp.data(), 1, bmp.size(), f);
                    fclose(f);
                }
                LOGI("[native] dumped resolve %08X %ux%u%s (depth range %g..%g)", d.base, w, h, d.r->swapRB ? " swapRB" : "", depth ? lo : 0.0f, depth ? hi : 0.0f);
            }
        }
        s_uploadCursor = 0;
        s_vertexCache.clear();
        // Drop buffers unused for 600 frames. Every 60 frames (small batches), and the GPU
        // resources are released on a helper thread: destroying hundreds of committed buffers at
        // once on this thread stalled the game for 1-2 s every ~20 s (music and voices too).
        if ((s_frame % 60) == 59)
        {
            LARGE_INTEGER t0, t1, f;
            QueryPerformanceCounter(&t0);
            std::vector<ComPtr<ID3D12Resource>> dead;
            size_t erased = 0;
            for (auto it = s_persistent.begin(); it != s_persistent.end();)
            {
                if (s_frame - it->second.frame > 600)
                {
                    ReleasePersistent(it->second, &dead);
                    it = s_persistent.erase(it);
                    erased++;
                }
                else
                    ++it;
            }
            size_t resources = dead.size();
            if (!dead.empty())
                std::thread([list = std::move(dead)]() mutable { list.clear(); }).detach();
            QueryPerformanceCounter(&t1);
            QueryPerformanceFrequency(&f);
            double ms = double(t1.QuadPart - t0.QuadPart) * 1000.0 / double(f.QuadPart);
            if (ms > 20 || (s_frame % 1800) == 1799)
                LOGI("[gpu] buffer cache: %zu entries, dropped %zu (%zu GPU buffers) in %.1f ms, %zu slabs (%zu MB)", s_persistent.size(), erased,
                     resources, ms, s_slabs.size(), size_t(s_slabs.size() * (kSlabSize >> 20)));
        }
        SlabEndFrame(); // the frame ended with a GPU wait: blocks freed during it are reusable now
        s_frame++;
        icons::NewFrame();
        s_logFrame = s_frame >= s_logFrom && s_frame <= s_logTo;
        if (s_logAtSeconds >= 0 && (GetTickCount64() - s_startTick) / 1000.0 >= s_logAtSeconds)
        {
            s_logFrame = true;
            s_logAtSeconds = -1.0;
        }
        // F9 (while the game window has focus): log every draw of the next frame.
        static bool f9Down = false;
        bool f9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        if (f9 && !f9Down)
        {
            DWORD pid = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &pid);
            if (pid == GetCurrentProcessId())
                s_logFrame = true;
        }
        f9Down = f9;
        if (s_logFrame)
            LOGI("[draw] ===== frame %llu =====", (unsigned long long)s_frame);
        if ((s_frame % 30) == 0)
        {
            LOGI("[gpu] native time over 30 frames (ms): draw %.1f (shaders %.1f, textures %.1f, vertices %.1f, pipeline %.1f), swap %.1f",
                 s_time[0], s_time[1], s_time[2], s_time[3], s_time[4], s_time[5]);
            LOGI("[gpu]   detail: vb hash %.1f ms (%.1f MB), conversions %.1f ms (%llu verts), indices %.1f ms (%llu), vb copy %.1f ms (%.1f MB), buffers created %llu",
                 s_time[6], double(s_count[0]) / 1048576.0, s_time[7], (unsigned long long)s_count[1], s_time[8], (unsigned long long)s_count[2], s_time[9], double(s_count[3]) / 1048576.0, (unsigned long long)s_buffersCreated);
            s_buffersCreated = 0;
            memset(s_time, 0, sizeof(s_time));
            memset(s_count, 0, sizeof(s_count));
        }
        if ((s_frame % 300) == 0)
            PipelineLibrarySave();
        if ((s_frame % 300) == 0)
            LOGI("[gpu] native frame %llu: draws %llu, drawn %llu, no shader %llu, no target %llu, no pipeline %llu, resolves %llu, clears %llu, textures %llu, uploads %llu",
                 (unsigned long long)s_frame, (unsigned long long)s_stats.draws, (unsigned long long)s_stats.drawn, (unsigned long long)s_stats.noShader,
                 (unsigned long long)s_stats.noTarget, (unsigned long long)s_stats.noPipeline, (unsigned long long)s_stats.resolves,
                 (unsigned long long)s_stats.clears, (unsigned long long)s_stats.textures, (unsigned long long)s_stats.uploads);
        return front != nullptr;
    }
}

namespace rt::gpu::detail
{
    void RendererSetFpsTarget(int fps)
    {
        render::s_fpsTarget = fps;
        bool on = fps > 30;
        render::s_fps60 = on;
        render::s_ipCap = render::kMaxReplays; // a new choice: the speed guard starts again from it
        LOGI("Video: %d fps (%s)", on ? fps : 30, on ? "interpolated" : "the game's own");
    }
    void RendererSetAntiAliasing(int mode)
    {
        render::s_aaMode = mode < 0 ? 0 : mode > 2 ? 2 : mode;
        LOGI("Video: 3D scene anti-aliasing %s", render::s_aaMode == 2 ? "SMAA" : render::s_aaMode == 1 ? "FXAA" : "off");
    }
    void RendererSetRenderScale(int percent)
    {
        // 100, 150, 200, 300, 400 % (x4 units: 4, 6, 8, 12, 16); applied at the next frame start.
        uint32_t s4 = percent >= 400 ? 16 : percent >= 300 ? 12 : percent >= 200 ? 8 : percent >= 150 ? 6 : 4;
        render::s_scaleRequest = s4;
        LOGI("Video: internal resolution %u%%", s4 * 25);
    }
    void RendererSetAnisotropy(int level)
    {
        int l = level >= 16 ? 16 : level >= 8 ? 8 : level >= 4 ? 4 : level >= 2 ? 2 : 1;
        render::s_anisotropy = l;
        LOGI("Video: anisotropic filtering %s", l > 1 ? (std::to_string(l) + "x").c_str() : "off");
    }
}
