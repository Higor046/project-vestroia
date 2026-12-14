// Diagnostics for movie playback (enabled with BAKUGAN_MOVIE_DEBUG=1): logs the movie texture
// object passed to the frame draw routine and dumps its D3D texture headers / data.
#include "../common.h"
#include "../kernel/thread.h"

#include <cstdlib>
#include <filesystem>

using namespace rt;

namespace rt { extern std::filesystem::path g_userRoot; }

extern "C" PPC_FUNC(__imp__sub_8249A180);

PPC_FUNC(sub_8249A180)
{
    static const bool enabled = getenv("BAKUGAN_MOVIE_DEBUG") != nullptr;
    static int calls = 0;
    if (enabled && (++calls == 30 || calls == 120))
    {
        uint32_t obj = ctx.r3.u32;
        LOGI("movie draw #%d: obj=%08X r4=%08X r5=%08X r6=%08X", calls, obj, ctx.r4.u32, ctx.r5.u32, ctx.r6.u32);
        for (uint32_t o = 0; o < 0x200; o += 0x20)
            LOGI("  +%03X: %08X %08X %08X %08X %08X %08X %08X %08X", o, r32(obj + o), r32(obj + o + 4), r32(obj + o + 8),
                 r32(obj + o + 12), r32(obj + o + 16), r32(obj + o + 20), r32(obj + o + 24), r32(obj + o + 28));
        // Texture headers referenced at +0x124..+0x140; fetch constant = header + 0x1C (6 dwords)
        for (uint32_t o = 0x124; o <= 0x140; o += 4)
        {
            uint32_t tex = r32(obj + o);
            LOGI("  tex +%03X %08X: %08X %08X %08X %08X %08X %08X %08X %08X | fetch %08X %08X %08X %08X %08X %08X", o, tex,
                 r32(tex), r32(tex + 4), r32(tex + 8), r32(tex + 12), r32(tex + 16), r32(tex + 20), r32(tex + 24),
                 r32(tex + 28), r32(tex + 0x1C), r32(tex + 0x20), r32(tex + 0x24), r32(tex + 0x28), r32(tex + 0x2C),
                 r32(tex + 0x30));
            uint32_t phys = r32(tex + 0x20) & 0x1FFFF000;
            if (phys && phys < 0x20000000)
            {
                char name[64];
                snprintf(name, sizeof(name), "movie_%d_%03X_%08X.bin", calls, o, phys);
                if (FILE* f = _wfopen((g_userRoot / name).c_str(), L"wb"))
                {
                    fwrite(g2h<uint8_t>(0xA0000000 + phys), 1, 1280 * 736, f);
                    fclose(f);
                }
            }
        }
    }
    __imp__sub_8249A180(ctx, base);
}
