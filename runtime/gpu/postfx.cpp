// Presenter post-processing (see postfx.h).
#include "postfx.h"
#include "shader_compiler.h"
#include "../common.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

// FSR 1 constant setup on the CPU (FsrEasuCon / FsrRcasCon), from AMD's header.
#define A_CPU 1
#include "../../third_party/fsr1/ffx_a.h"
#include "../../third_party/fsr1/ffx_fsr1.h"

using Microsoft::WRL::ComPtr;

namespace rt::gpu::embedded
{
    extern const char postfx_hlsl[];
    extern const char ffx_a_h[];
    extern const char ffx_fsr1_h[];
}

namespace rt::gpu::postfx
{
    namespace
    {
        struct Constants
        {
            uint32_t c0[4], c1[4], c2[4], c3[4];
            int32_t rect[4];
        };
        constexpr UINT kConstantDwords = sizeof(Constants) / 4;

        ID3D12Device* s_device = nullptr;
        bool s_ready = false;
        ComPtr<ID3D12RootSignature> s_root;
        ComPtr<ID3D12PipelineState> s_bilinear, s_easu, s_rcas, s_downsample;
        ComPtr<ID3D12DescriptorHeap> s_srvHeap, s_rtvHeap;
        UINT s_srvIncrement = 0;
        // EASU output at the destination size (read by RCAS); PIXEL_SHADER_RESOURCE between frames.
        ComPtr<ID3D12Resource> s_easuTarget;
        uint32_t s_easuW = 0, s_easuH = 0;

        std::string Source(const char* pass)
        {
            std::string src = std::string("#define ") + pass + " 1\n" + embedded::postfx_hlsl;
            // Every marker line (one per pass block; only the block of `pass` survives the preprocessor).
            auto replace = [&](const char* marker, const char* text) {
                const size_t markerLen = strlen(marker), textLen = strlen(text);
                for (size_t at = src.find(marker); at != std::string::npos; at = src.find(marker, at + textLen))
                    src.replace(at, markerLen, text);
            };
            replace("//@@FFX_A@@", embedded::ffx_a_h);
            replace("//@@FSR1@@", embedded::ffx_fsr1_h);
            return src;
        }

        bool CreateRoot()
        {
            D3D12_DESCRIPTOR_RANGE range = {};
            range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            range.NumDescriptors = 1;
            D3D12_ROOT_PARAMETER params[2] = {};
            params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            params[0].Constants.Num32BitValues = kConstantDwords;
            params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
            params[1].DescriptorTable.NumDescriptorRanges = 1;
            params[1].DescriptorTable.pDescriptorRanges = &range;
            params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_STATIC_SAMPLER_DESC sampler = {};
            sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
            sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sampler.MaxLOD = D3D12_FLOAT32_MAX;
            sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
            D3D12_ROOT_SIGNATURE_DESC rd = {};
            rd.NumParameters = 2;
            rd.pParameters = params;
            rd.NumStaticSamplers = 1;
            rd.pStaticSamplers = &sampler;
            ComPtr<ID3DBlob> blob, error;
            if (FAILED(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
            {
                LOGE("[postfx] root signature: %s", error ? static_cast<const char*>(error->GetBufferPointer()) : "?");
                return false;
            }
            return SUCCEEDED(s_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&s_root)));
        }

        ComPtr<ID3D12PipelineState> CreatePipeline(const std::vector<uint8_t>& vs, const char* pass)
        {
            auto ps = CompileHlslProfile(Source(pass), L"ps_6_0", L"2018");
            if (!ps)
            {
                LOGE("[postfx] %s failed to compile", pass);
                return nullptr;
            }
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d = {};
            d.pRootSignature = s_root.Get();
            d.VS = { vs.data(), vs.size() };
            d.PS = { ps->data(), ps->size() };
            d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
            d.SampleMask = UINT_MAX;
            d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
            d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
            d.RasterizerState.DepthClipEnable = TRUE;
            d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
            d.NumRenderTargets = 1;
            d.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.SampleDesc.Count = 1;
            ComPtr<ID3D12PipelineState> pso;
            if (FAILED(s_device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso))))
            {
                LOGE("[postfx] %s pipeline creation failed", pass);
                return nullptr;
            }
            return pso;
        }

        void Barrier(ID3D12GraphicsCommandList* list, ID3D12Resource* r, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
        {
            D3D12_RESOURCE_BARRIER b = {};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition.pResource = r;
            b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            b.Transition.StateBefore = before;
            b.Transition.StateAfter = after;
            list->ResourceBarrier(1, &b);
        }

        D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT i)
        {
            D3D12_CPU_DESCRIPTOR_HANDLE h = s_srvHeap->GetCPUDescriptorHandleForHeapStart();
            h.ptr += SIZE_T(i) * s_srvIncrement;
            return h;
        }
        D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(UINT i)
        {
            D3D12_GPU_DESCRIPTOR_HANDLE h = s_srvHeap->GetGPUDescriptorHandleForHeapStart();
            h.ptr += UINT64(i) * s_srvIncrement;
            return h;
        }

        void WriteSrv(ID3D12Resource* r, UINT slot)
        {
            D3D12_SHADER_RESOURCE_VIEW_DESC d = {};
            d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            d.Texture2D.MipLevels = 1;
            s_device->CreateShaderResourceView(r, &d, SrvCpu(slot));
        }

        bool EnsureEasuTarget(uint32_t w, uint32_t h)
        {
            if (s_easuTarget && s_easuW == w && s_easuH == h)
                return true;
            s_easuTarget.Reset();
            D3D12_HEAP_PROPERTIES hp = { D3D12_HEAP_TYPE_DEFAULT };
            D3D12_RESOURCE_DESC rd = {};
            rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            rd.Width = w;
            rd.Height = h;
            rd.DepthOrArraySize = 1;
            rd.MipLevels = 1;
            rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            rd.SampleDesc.Count = 1;
            rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            if (FAILED(s_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr,
                                                         IID_PPV_ARGS(&s_easuTarget))))
                return false;
            s_easuW = w;
            s_easuH = h;
            s_device->CreateRenderTargetView(s_easuTarget.Get(), nullptr, s_rtvHeap->GetCPUDescriptorHandleForHeapStart());
            WriteSrv(s_easuTarget.Get(), 1);
            return true;
        }

        void Draw(ID3D12GraphicsCommandList* list, ID3D12PipelineState* pso, const Constants& c, UINT srv, const D3D12_CPU_DESCRIPTOR_HANDLE& rtv,
                  int x, int y, int w, int h)
        {
            list->SetPipelineState(pso);
            list->SetGraphicsRoot32BitConstants(0, kConstantDwords, &c, 0);
            list->SetGraphicsRootDescriptorTable(1, SrvGpu(srv));
            list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
            D3D12_VIEWPORT vp = { float(x), float(y), float(w), float(h), 0.0f, 1.0f };
            D3D12_RECT sc = { x, y, x + w, y + h };
            list->RSSetViewports(1, &vp);
            list->RSSetScissorRects(1, &sc);
            list->DrawInstanced(3, 1, 0, 0);
        }
    }

    bool Init(ID3D12Device* device)
    {
        static bool done = false;
        if (done)
            return s_ready;
        done = true;
        s_device = device;
        if (!device || !CreateRoot())
            return false;
        D3D12_DESCRIPTOR_HEAP_DESC hd = {};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        hd.NumDescriptors = 4;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_srvHeap))))
            return false;
        s_srvIncrement = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&s_rtvHeap))))
            return false;
        auto vs = CompileHlslProfile(Source("PASS_VS"), L"vs_6_0", L"2018");
        if (!vs)
        {
            LOGE("[postfx] vertex shader failed to compile");
            return false;
        }
        s_bilinear = CreatePipeline(*vs, "PASS_BILINEAR");
        s_easu = CreatePipeline(*vs, "PASS_EASU");
        s_rcas = CreatePipeline(*vs, "PASS_RCAS");
        s_downsample = CreatePipeline(*vs, "PASS_DOWNSAMPLE");
        s_ready = s_bilinear != nullptr;
        LOGI("[postfx] ready: bilinear %s, FSR 1 %s", s_bilinear ? "ok" : "failed", s_easu && s_rcas ? "ok" : "failed");
        return s_ready;
    }

    bool Ready() { return s_ready; }
    bool FsrAvailable() { return s_ready && s_easu && s_rcas; }

    void Scale(ID3D12GraphicsCommandList* list, ID3D12Resource* src, uint32_t srcW, uint32_t srcH, const D3D12_CPU_DESCRIPTOR_HANDLE& rtv,
               int x, int y, int w, int h, Scaler scaler, int sharpness)
    {
        if (!s_ready || w <= 0 || h <= 0)
            return;
        ID3D12DescriptorHeap* heaps[] = { s_srvHeap.Get() };
        list->SetDescriptorHeaps(1, heaps);
        list->SetGraphicsRootSignature(s_root.Get());
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        WriteSrv(src, 0);
        D3D12_RESOURCE_DESC desc = src->GetDesc();
        Constants c = {};
        // Frame larger than the output (internal resolution above it): area average, neither filter upscales.
        if (s_downsample && srcW >= uint32_t(w) && srcH >= uint32_t(h) && (srcW > uint32_t(w) || srcH > uint32_t(h)))
        {
            c.c0[0] = srcW;
            c.c0[1] = srcH;
            c.c0[2] = uint32_t(desc.Width);
            c.c0[3] = desc.Height;
            c.rect[0] = x;
            c.rect[1] = y;
            c.rect[2] = w;
            c.rect[3] = h;
            Draw(list, s_downsample.Get(), c, 0, rtv, x, y, w, h);
            return;
        }
        bool fsr = scaler == Scaler::Fsr1 && s_easu && s_rcas && EnsureEasuTarget(uint32_t(w), uint32_t(h));
        if (!fsr)
        {
            c.rect[0] = x;
            c.rect[1] = y;
            c.rect[2] = w;
            c.rect[3] = h;
            // Only the used part of the source: scale the UVs when the frame is smaller than the texture.
            if (srcW < desc.Width || srcH < desc.Height)
            {
                c.rect[2] = int(std::lround(double(w) * double(desc.Width) / double(srcW)));
                c.rect[3] = int(std::lround(double(h) * double(desc.Height) / double(srcH)));
            }
            Draw(list, s_bilinear.Get(), c, 0, rtv, x, y, w, h);
            return;
        }
        // EASU: source -> s_easuTarget (w x h, origin 0).
        FsrEasuCon(c.c0, c.c1, c.c2, c.c3, AF1(srcW), AF1(srcH), AF1(desc.Width), AF1(desc.Height), AF1(w), AF1(h));
        c.rect[2] = w;
        c.rect[3] = h;
        Barrier(list, s_easuTarget.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
        Draw(list, s_easu.Get(), c, 0, s_rtvHeap->GetCPUDescriptorHandleForHeapStart(), 0, 0, w, h);
        Barrier(list, s_easuTarget.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        // RCAS: s_easuTarget -> destination rectangle. Sharpness 100% = 0 stops (strongest), 0% = 2 stops.
        Constants r = {};
        FsrRcasCon(r.c0, AF1(2.0f * (1.0f - std::clamp(sharpness, 0, 100) / 100.0f)));
        r.rect[0] = x;
        r.rect[1] = y;
        r.rect[2] = w;
        r.rect[3] = h;
        Draw(list, s_rcas.Get(), r, 1, rtv, x, y, w, h);
    }
}
