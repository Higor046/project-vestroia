#include "sharp_words.h"
#include "button_icons.h"
#include "../common.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#define XXH_INLINE_ALL
#include "../../tools/XenosRecomp/thirdparty/xxHash/xxhash.h"

namespace rt::gpu::sharp
{
    static std::mutex s_mutex;
    static std::unordered_map<uint64_t, std::unique_ptr<Image>> s_images;
    static std::atomic<bool> s_any{ false };

    void Register(const uint8_t* blocks, size_t size, const std::vector<uint8_t>& before, uint32_t w, uint32_t h, std::vector<Rect> words)
    {
        auto image = std::make_unique<Image>();
        image->words = std::move(words);
        std::vector<uint8_t> rgba;
        // BAKUGAN_TEX_LOG: the pixels of each original, to add a translated image with controller buttons to the icon table.
        static const bool texLog = getenv("BAKUGAN_TEX_LOG") != nullptr;
        if ((texLog || icons::IsAtlasSize(w, h, 20)) && icons::DecodeRGBA(DXGI_FORMAT_BC3_UNORM, before.data(), w, h, w * 4, rgba))
        {
            const uint64_t pixels = XXH3_64bits(rgba.data(), rgba.size());
            image->icons = icons::IsAtlasSize(w, h, 20) ? icons::FindByPixels(pixels) : 0;
            if (texLog)
                LOGI("[sharp] %ux%u translated %016llX: original pixels %016llX, buttons %016llX", w, h,
                     (unsigned long long)XXH3_64bits(blocks, size), (unsigned long long)pixels, (unsigned long long)image->icons);
        }
        const std::lock_guard lock(s_mutex);
        s_images.emplace(XXH3_64bits(blocks, size), std::move(image));
        s_any = true;
    }

    const Image* Find(uint64_t content)
    {
        if (!s_any)
            return nullptr;
        const std::lock_guard lock(s_mutex);
        const auto it = s_images.find(content);
        return it == s_images.end() ? nullptr : it->second.get();
    }

    // The rows in as many parts as there are processors: this happens while the game waits for the picture.
    template <typename F> static void Rows(uint32_t n, F&& part)
    {
        const uint32_t parts = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
        std::vector<std::jthread> threads;
        for (uint32_t i = 1; i < parts; i++)
            threads.emplace_back([&part, n, i, parts] { part(n * i / parts, n * (i + 1) / parts); });
        part(0, n / parts);
    }

    // Twice the size, cubic (Catmull-Rom). New pixels are at 1/4 and 3/4 between two old ones. In place of colours,
    // colours multiplied by alpha: what cannot be seen does not stain the edges.
    static void Enlarge(const std::vector<float>& in, uint32_t w, uint32_t h, std::vector<float>& out)
    {
        constexpr float k[2][4] = { { -0.0234375f, 0.2265625f, 0.8671875f, -0.0703125f }, { -0.0703125f, 0.8671875f, 0.2265625f, -0.0234375f } };
        const size_t row = size_t(w) * 8;
        std::vector<float> wide(row * h);
        // even: between i/2-1 and i/2; odd: between i/2 and i/2+1
        auto first = [](uint32_t i) { return int(i / 2) - (i % 2 ? 1 : 2); };
        Rows(h, [&](uint32_t from, uint32_t to) {
            for (uint32_t y = from; y < to; y++)
                for (uint32_t i = 0; i < w * 2; i++)
                {
                    const float* p[4];
                    for (int t = 0; t < 4; t++)
                        p[t] = &in[(size_t(y) * w + size_t(std::clamp(first(i) + t, 0, int(w) - 1))) * 4];
                    const float* q = k[i % 2];
                    float* o = &wide[y * row + size_t(i) * 4];
                    for (int c = 0; c < 4; c++)
                        o[c] = p[0][c] * q[0] + p[1][c] * q[1] + p[2][c] * q[2] + p[3][c] * q[3];
                }
        });
        out.resize(row * h * 2);
        Rows(h * 2, [&](uint32_t from, uint32_t to) {
            for (uint32_t i = from; i < to; i++)
            {
                const float* p[4];
                for (int t = 0; t < 4; t++)
                    p[t] = &wide[size_t(std::clamp(first(i) + t, 0, int(h) - 1)) * row];
                const float* q = k[i % 2];
                float* o = &out[i * row];
                for (size_t x = 0; x < row; x++)
                    o[x] = p[0][x] * q[0] + p[1][x] * q[1] + p[2][x] * q[2] + p[3][x] * q[3];
            }
        });
    }

    static uint8_t Byte(float v) { return uint8_t(std::clamp(v + 0.5f, 0.f, 255.f)); }

    std::vector<std::vector<uint8_t>> Build(const Image& image, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h)
    {
        std::vector<float> pre(rgba.size()), big;
        for (size_t i = 0; i < rgba.size(); i += 4)
        {
            const float a = rgba[i + 3] / 255.f;
            for (size_t c = 0; c < 3; c++)
                pre[i + c] = rgba[i + c] * a;
            pre[i + 3] = rgba[i + 3];
        }
        Enlarge(pre, w, h, big);
        std::vector<std::vector<uint8_t>> levels(1);
        uint32_t lw = w * kScale, lh = h * kScale;
        levels[0].resize(big.size());
        Rows(lh, [&](uint32_t from, uint32_t to) {
            for (uint32_t y = from; y < to; y++)
                for (uint32_t x = 0; x < lw; x++)
                {
                    const size_t at = (size_t(y) * lw + x) * 4;
                    const float a = std::clamp(big[at + 3], 0.f, 255.f);
                    const uint8_t* old = &rgba[(size_t(y / kScale) * w + x / kScale) * 4];
                    for (size_t c = 0; c < 3; c++)
                        levels[0][at + c] = a >= 1 ? Byte(big[at + c] * 255 / a) : old[c];
                    levels[0][at + 3] = Byte(a);
                }
        });
        for (const Rect& r : image.words)
            for (uint32_t y = 0; y < r.h * kScale && r.y * kScale + y < lh; y++)
                memcpy(&levels[0][(size_t(r.y * kScale + y) * lw + r.x * kScale) * 4], &r.rgba[size_t(y) * r.w * kScale * 4],
                       size_t(std::min(r.w, w - r.x)) * kScale * 4);

        for (int n = 0; n < 3 && lw > 8 && lh > 8; n++) // smaller copies, for small windows
        {
            const std::vector<uint8_t>& from = levels.back();
            const uint32_t nw = lw / 2, nh = lh / 2;
            std::vector<uint8_t> to(size_t(nw) * nh * 4);
            Rows(nh, [&](uint32_t first, uint32_t last) {
                for (uint32_t y = first; y < last; y++)
                    for (uint32_t x = 0; x < nw; x++)
                    {
                        int sum[4] = {}, plain[3] = {};
                        for (uint32_t k = 0; k < 4; k++)
                        {
                            const uint8_t* p = &from[(size_t(y * 2 + k / 2) * lw + x * 2 + k % 2) * 4];
                            for (int c = 0; c < 3; c++)
                            {
                                sum[c] += p[c] * p[3];
                                plain[c] += p[c];
                            }
                            sum[3] += p[3];
                        }
                        uint8_t* o = &to[(size_t(y) * nw + x) * 4];
                        for (int c = 0; c < 3; c++)
                            o[c] = uint8_t(sum[3] ? (sum[c] + sum[3] / 2) / sum[3] : plain[c] / 4);
                        o[3] = uint8_t((sum[3] + 2) / 4);
                    }
            });
            levels.push_back(std::move(to));
            lw = nw;
            lh = nh;
        }
        return levels;
    }
}
