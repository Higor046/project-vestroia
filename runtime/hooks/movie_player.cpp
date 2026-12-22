// Hooks for the title's movie player (CRI Sofdec wrapper, sub_824A9xxx/sub_824AAxxx).
//
// Each movie frame is drawn from a set of textures (object vtable 0x8205C880) that can be in
// flight at most 3 times:
//   sub_8249A180 (acquire, vtbl+80): if (inUse(+368) >= 3) return E_PENDING; inUse++; draw...;
//                                    D3D InsertCallback(dev, flags, sub_82497C18, frame)
//   sub_82497C18 (GPU callback)  -> sub_82499E38 (release, vtbl+92): inUse--
// The release callback runs when the GPU reaches it in the command stream. During
// opening_4_3.pam the player draws several frames while D3D is recording commands for tiled
// rendering, which are only submitted at the end of the frame - a point the player loop never
// reaches while it waits for a free texture. Without a real GPU consuming these textures the
// "GPU is done with it" notification carries no information, so the release callback is run
// immediately instead of being queued into the command stream.
// TODO(milestone 3): revisit once the GPU actually samples these textures.
#include "../common.h"
#include "subtitles.h"
#include "../kernel/thread.h"

using namespace rt;

extern "C" PPC_FUNC(__imp__sub_8263FE18); // original D3D InsertCallback

constexpr uint32_t kMovieTextureReleaseCallback = 0x82497C18;

// D3D InsertCallback(device, flags, callback, context)
PPC_FUNC(sub_8263FE18)
{
    // Still needed with Xenia's GPU: without it the player deadlocks after the intro movie
    // (BAKUGAN_MOVIE_QUEUED_RELEASE=1 restores the queued behavior for experiments).
    static const bool queued = getenv("BAKUGAN_MOVIE_QUEUED_RELEASE") != nullptr;
    if (ctx.r5.u32 == kMovieTextureReleaseCallback)
        voices::MoviePicture();
    if (!queued && ctx.r5.u32 == kMovieTextureReleaseCallback)
    {
        CallGuest(kMovieTextureReleaseCallback, { ctx.r6.u32 });
        return;
    }
    __imp__sub_8263FE18(ctx, base);
}
