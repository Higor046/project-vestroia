// D3D API mapping tracer (CMake option BAKUGAN_D3D_TRACE): counts calls to every recompiled
// function of the statically linked D3D library and samples the arguments of calls that come from
// outside it (the public API). Results: <userdata>/d3d_trace.txt, rewritten every 10 s.
#pragma once
#include "../common.h"

namespace rt::d3dtrace
{
    extern const uint32_t kFunctionCount;
    extern const uint32_t kFunctions[];

    // Called once per VdSwap (frame number in the samples).
    void NoteSwap();

    struct Scope
    {
        Scope(uint32_t index, const PPCContext& ctx);
        ~Scope();
    };
}
