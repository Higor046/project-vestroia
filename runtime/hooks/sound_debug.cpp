// Diagnostics (BAKUGAN_SOUND_DEBUG=1): logs state changes of the sound engine's stream objects.
// sub_8212AB28(stream) returns the stream state (0..10) that the SoundThread's state machine
// (sub_8212C378) switches on.
#include "../common.h"

#include <cstdlib>
#include <mutex>
#include <string>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

using namespace rt;

extern "C" PPC_FUNC(__imp__sub_8212AB28);

PPC_FUNC(sub_8212AB28)
{
    static const bool enabled = getenv("BAKUGAN_SOUND_DEBUG") != nullptr;
    uint32_t stream = ctx.r3.u32;
    __imp__sub_8212AB28(ctx, base);
    if (!enabled)
        return;
    static std::mutex m;
    static std::unordered_map<uint32_t, uint32_t> last;
    std::lock_guard lock(m);
    uint32_t state = ctx.r3.u32;
    auto it = last.find(stream);
    if (it == last.end() || it->second != state)
    {
        last[stream] = state;
        LOGI("sound stream %08X -> state %u  [+0]=%08X [+4]=%08X [+8]=%08X [+C]=%08X [+10]=%08X [+14]=%08X", stream, state,
             r32(stream), r32(stream + 4), r32(stream + 8), r32(stream + 12), r32(stream + 16), r32(stream + 20));
    }
}

namespace rt { std::string SymbolizeHost(uint64_t address); }

extern "C" PPC_FUNC(__imp__sub_8212AAD8);

// sub_8212AAD8(stream, state): stores the stream state at +32. Logs who sets it.
PPC_FUNC(sub_8212AAD8)
{
    static const bool enabled = getenv("BAKUGAN_SOUND_DEBUG") != nullptr;
    if (enabled)
    {
        uint32_t stream = ctx.r3.u32, state = ctx.r4.u32;
        void* frames[8];
        USHORT n = RtlCaptureStackBackTrace(1, 8, frames, nullptr);
        std::string chain;
        for (USHORT i = 0; i < n && i < 6; i++)
            chain += " <- " + SymbolizeHost(uint64_t(frames[i]));
        LOGI("sound stream %08X set state %u (was %u)%s", stream, state, r32(stream + 32), chain.c_str());
    }
    __imp__sub_8212AAD8(ctx, base);
}

extern "C" PPC_FUNC(__imp__sub_8212A4D0);

// sub_8212A4D0(stream): queues the asynchronous read of the next chunk; returns nonzero on success.
PPC_FUNC(sub_8212A4D0)
{
    static const bool enabled = getenv("BAKUGAN_SOUND_DEBUG") != nullptr;
    uint32_t stream = ctx.r3.u32;
    __imp__sub_8212A4D0(ctx, base);
    if (enabled)
    {
        static int n = 0;
        if (n++ < 40)
        {
            uint32_t req = r32(stream + 260);
            uint32_t reqObj = req ? r32(req) : 0;
            LOGI("sound stream %08X read request -> %u (req %08X obj %08X busy=%u) pos=%08X", stream, ctx.r3.u32 & 0xFF, req,
                 reqObj, reqObj ? r8(reqObj + 72) : 0xFF, r32(stream + 12));
        }
    }
}
