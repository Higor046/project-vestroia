// Lost-wakeup fix for the title's asynchronous file reader (the thread running sub_82134720).
//
// Protocol (worker object W = *(0x829E795C)):
//   enqueue (sub_82134BE0):  lock; W[77] = 1 (request pending); unlock;
//                            if (!W[79] /* worker idle */) SetEvent(W[72])
//   worker loop:             if (!W[78] && W[77]) { read...; continue }
//                            lock; W[79] = 0; unlock; ResetEvent(W[72]); WaitForSingleObject(W[72], INFINITE)
// A request posted between the worker's W[77] check and W[79] = 0 sees W[79] == 1, so nobody
// signals the event and the worker sleeps forever with a pending request. The SoundThread polls
// in a tight Sleep(0) loop and retries the enqueue the instant W[77] clears, so on the PC it lands
// in that window every time: the title music's second 128 KB chunk was never read and the title
// screen stayed on its loading screen.
// Fix: the worker's wait on its own event wakes up every 2 ms; the loop then re-checks W[77].
#include "../common.h"

using namespace rt;

extern "C" PPC_FUNC(__imp__sub_823BDF58); // XAPI WaitForSingleObject(handle, milliseconds)

PPC_FUNC(sub_823BDF58)
{
    constexpr uint32_t kWorkerPtr = 0x829E795C;
    uint32_t worker = r32(kWorkerPtr);
    if (worker && ctx.r3.u32 == r32(worker + 72) && ctx.r4.u32 == 0xFFFFFFFF)
        ctx.r4.u64 = 2; // timeout instead of INFINITE: the worker loop re-checks its queue
    __imp__sub_823BDF58(ctx, base);
}
