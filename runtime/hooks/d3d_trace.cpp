// See d3d_trace.h. Only built with BAKUGAN_D3D_TRACE (the generated hooks reference it).
#include "d3d_trace.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <thread>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace rt
{
    extern std::filesystem::path g_userRoot;
}

namespace rt::d3dtrace
{
    namespace
    {
        constexpr int kSamples = 6;
        struct Sample
        {
            uint32_t r[6];
            float f1;
            uint32_t frame;
        };
        struct Entry
        {
            std::atomic<uint64_t> total{ 0 };
            std::atomic<uint64_t> external{ 0 };
            std::atomic<uint64_t> lastFrameExternal{ 0 };
            std::atomic<uint32_t> sampleCount{ 0 };
            // Arguments r3..r8 that pointed at a D3D shader container (first dword 0x102A11xx).
            std::atomic<uint32_t> shaderArg[6] = {};
            std::atomic<uint32_t> checked{ 0 };
            Sample samples[kSamples];
        };
        thread_local uint32_t t_depth = 0;
        Entry* s_entries = nullptr;
        std::once_flag s_init;
        std::atomic<uint32_t> s_frame{ 0 };

        void DumpLoop()
        {
            for (;;)
            {
                std::this_thread::sleep_for(std::chrono::seconds(10));
                std::filesystem::path out = g_userRoot / "d3d_trace.txt";
                FILE* f = _wfopen(out.c_str(), L"w");
                if (!f)
                    continue;
                fprintf(f, "# addr total external | samples (r3 r4 r5 r6 r7 r8 f1 @swap)\n");
                for (uint32_t i = 0; i < kFunctionCount; i++)
                {
                    Entry& e = s_entries[i];
                    uint64_t total = e.total.load();
                    if (!total)
                        continue;
                    fprintf(f, "%08X %llu %llu", kFunctions[i], total, e.external.load());
                    for (int a = 0; a < 6; a++)
                        if (e.shaderArg[a].load())
                            fprintf(f, " SHADER_ARG_r%d=%u", a + 3, e.shaderArg[a].load());
                    uint32_t n = std::min<uint32_t>(e.sampleCount.load(), kSamples);
                    for (uint32_t s = 0; s < n; s++)
                    {
                        const Sample& x = e.samples[s];
                        fprintf(f, " | %08X %08X %08X %08X %08X %08X %g @%u", x.r[0], x.r[1], x.r[2], x.r[3], x.r[4], x.r[5], x.f1, x.frame);
                    }
                    fprintf(f, "\n");
                }
                fclose(f);
            }
        }

        bool Readable(uint32_t guest)
        {
            if (guest < 0x40000000 || (guest & 3))
                return false;
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery(g_base + guest, &mbi, sizeof(mbi)))
                return false;
            return mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
        }

        void Init()
        {
            s_entries = new Entry[kFunctionCount];
            std::thread(DumpLoop).detach();
        }
    }

    void NoteSwap() { s_frame++; }

    Scope::Scope(uint32_t index, const PPCContext& ctx)
    {
        std::call_once(s_init, Init);
        Entry& e = s_entries[index];
        e.total.fetch_add(1, std::memory_order_relaxed);
        if (t_depth++ == 0)
        {
            e.external.fetch_add(1, std::memory_order_relaxed);
            if (e.checked.fetch_add(1, std::memory_order_relaxed) < 4000)
            {
                const uint32_t args[6] = { ctx.r3.u32, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32, ctx.r7.u32, ctx.r8.u32 };
                for (int a = 0; a < 6; a++)
                    if (Readable(args[a]) && (r32(args[a]) & 0xFFFFFF00) == 0x102A1100)
                        e.shaderArg[a].fetch_add(1, std::memory_order_relaxed);
            }
            uint32_t n = e.sampleCount.load(std::memory_order_relaxed);
            // First samples, then one more every ~5 minutes of swaps for variety.
            if (n < kSamples && e.sampleCount.compare_exchange_strong(n, n + 1))
            {
                Sample& s = e.samples[n];
                s.r[0] = ctx.r3.u32; s.r[1] = ctx.r4.u32; s.r[2] = ctx.r5.u32;
                s.r[3] = ctx.r6.u32; s.r[4] = ctx.r7.u32; s.r[5] = ctx.r8.u32;
                s.f1 = float(ctx.f1.f64);
                s.frame = s_frame.load();
            }
        }
    }

    Scope::~Scope() { t_depth--; }
}
