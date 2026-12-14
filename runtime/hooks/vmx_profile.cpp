// Diagnostics (BAKUGAN_VMX_PROFILE=1): counts calls of the VMX-heavy functions (movie decoder
// candidates) and logs the counts every 2 seconds.
#include "../common.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <thread>

namespace
{
    struct Counter { const char* name; std::atomic<uint64_t> calls{ 0 }; };
    Counter g_counters[32];
    int g_count = 0;

    bool Enabled()
    {
        static const bool on = [] {
            bool e = getenv("BAKUGAN_VMX_PROFILE") != nullptr;
            if (e)
                std::thread([] {
                    for (;;)
                    {
                        std::this_thread::sleep_for(std::chrono::seconds(2));
                        std::string s;
                        for (int i = 0; i < g_count; i++)
                            if (uint64_t n = g_counters[i].calls.exchange(0))
                                s += std::string(" ") + g_counters[i].name + "=" + std::to_string(n);
                        if (!s.empty())
                            LOGI("VMX profile:%s", s.c_str());
                    }
                }).detach();
            return e;
        }();
        return on;
    }

    Counter& Register(const char* name)
    {
        Counter& c = g_counters[g_count++];
        c.name = name;
        return c;
    }
}

#define PROFILE(addr)                                                       \
    extern "C" PPC_FUNC(__imp__sub_##addr);                                 \
    PPC_FUNC(sub_##addr)                                                    \
    {                                                                       \
        static Counter& c = Register(#addr);                                \
        if (Enabled()) c.calls++;                                           \
        __imp__sub_##addr(ctx, base);                                       \
    }

PROFILE(82937508) PROFILE(82935550) PROFILE(825D5750) PROFILE(825D8460) PROFILE(825D7260)
PROFILE(825F5320) PROFILE(825D9A80) PROFILE(825F0068) PROFILE(825D48D0) PROFILE(825587D0)
PROFILE(825C2048) PROFILE(825D4160) PROFILE(825C0F50) PROFILE(825C1588) PROFILE(8255A140)
PROFILE(825D3B60) PROFILE(825D3510) PROFILE(825595E8) PROFILE(8292B0E0) PROFILE(8292BB58)
PROFILE(8255C390) PROFILE(82933298) PROFILE(82934FF0) PROFILE(8292ABA8) PROFILE(8292B620)
