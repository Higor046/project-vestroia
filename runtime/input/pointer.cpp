// Mouse pointer (see pointer.h).
#include "pointer.h"
#include "../gpu/icon_canvas.h"

#include <map>

namespace rt::kbm
{
    namespace
    {
        // Outline of the arrow, the tip at (0, 0), 1 unit tall. Clockwise.
        constexpr float kArrow[][2] = { { 0, 0 }, { 0.70f, 0.60f }, { 0.40f, 0.63f }, { 0.57f, 0.95f }, { 0.43f, 1.02f }, { 0.27f, 0.70f }, { 0, 0.92f } };
        constexpr int kPoints = int(sizeof(kArrow) / sizeof(kArrow[0]));

        // Distance to the arrow's outline, negative inside.
        float Distance(float x, float y)
        {
            float d = 1e9f;
            bool inside = false;
            for (int i = 0, j = kPoints - 1; i < kPoints; j = i++)
            {
                const float *a = kArrow[i], *b = kArrow[j];
                d = std::min(d, gpu::icons::SegmentDistance(x, y, a[0], a[1], b[0], b[1]));
                if ((a[1] > y) != (b[1] > y) && x < (b[0] - a[0]) * (y - a[1]) / (b[1] - a[1]) + a[0])
                    inside = !inside;
            }
            return inside ? -d : d;
        }

        HCURSOR Make(int size)
        {
            using namespace gpu::icons;
            std::vector<uint8_t> px(size_t(size) * size * 4);
            Canvas c{ px, uint32_t(size), uint32_t(size), { 2, 1, 0, 3 } }; // BGRA
            const Box all{ 0, 0, uint16_t(size - 1), uint16_t(size - 1) };
            const float scale = size * 0.84f, margin = size * 0.07f;
            auto layer = [&](Rgb colour, float grow) {
                Fill(c, all, colour, [&](float x, float y) { return Distance((x - margin) / scale, (y - margin) / scale) < grow; });
            };
            layer(Rgb{ 20, 22, 32 }, 0.065f);
            layer(Rgb{ 255, 255, 255 }, 0.015f);
            layer(Rgb{ 222, 32, 42 }, -0.055f);

            BITMAPV5HEADER h{ sizeof(h) };
            h.bV5Width = size;
            h.bV5Height = -size;
            h.bV5Planes = 1;
            h.bV5BitCount = 32;
            h.bV5Compression = BI_BITFIELDS;
            h.bV5RedMask = 0xFF0000, h.bV5GreenMask = 0xFF00, h.bV5BlueMask = 0xFF, h.bV5AlphaMask = 0xFF000000;
            void* bits = nullptr;
            HDC dc = GetDC(nullptr);
            HBITMAP colour = CreateDIBSection(dc, reinterpret_cast<BITMAPINFO*>(&h), DIB_RGB_COLORS, &bits, nullptr, 0);
            ReleaseDC(nullptr, dc);
            HBITMAP mask = CreateBitmap(size, size, 1, 1, nullptr);
            HCURSOR cursor = nullptr;
            if (colour && mask && bits)
            {
                memcpy(bits, px.data(), px.size());
                ICONINFO info{ FALSE, DWORD(margin), DWORD(margin), mask, colour };
                cursor = reinterpret_cast<HCURSOR>(CreateIconIndirect(&info));
            }
            if (colour)
                DeleteObject(colour);
            if (mask)
                DeleteObject(mask);
            return cursor ? cursor : LoadCursorW(nullptr, IDC_ARROW);
        }
    }

    HICON__* PointerCursor(int pictureHeight)
    {
        static std::map<int, HCURSOR> made; // window thread only
        const int size = std::clamp(pictureHeight / 20, 28, 96) / 4 * 4;
        HCURSOR& cursor = made[size];
        if (!cursor)
            cursor = Make(size);
        return cursor;
    }
}
