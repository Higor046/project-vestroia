#include "hd_textures.h"
#include "../common.h"
#include "../kernel/mod_layer.h"

#include "mods.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#pragma comment(lib, "windowscodecs.lib")

namespace rt
{
    extern std::filesystem::path g_gameRoot;
}

namespace rt::gpu::hd
{
    namespace fs = std::filesystem;
    using Microsoft::WRL::ComPtr;

    namespace
    {
        struct Entry
        {
            std::string name; // "<group>/<name>", for the log
            fs::path big;
            uint32_t w = 0, h = 0;
            std::vector<uint8_t> blocks; // mean RGB (weighted by alpha) and alpha of each 4x4 block
            std::shared_ptr<const Image> image; // loaded on first match
            bool failed = false;
        };

        std::atomic<bool> s_enabled{ true };
        std::atomic<int> s_state{ 0 }; // 0 not started, 1 reading, 2 ready
        std::vector<Entry> s_entries;  // written only before s_state = 2
        std::vector<uint64_t> s_sizes; // w | h << 32 of the originals
        std::mutex s_mutex;            // matches and loaded pictures
        std::unordered_map<uint64_t, int> s_matches; // content id -> entry, -1 none

        bool ReadPng(IWICImagingFactory* wic, const fs::path& path, uint32_t& w, uint32_t& h, std::vector<uint8_t>& rgba)
        {
            ComPtr<IWICBitmapDecoder> decoder;
            ComPtr<IWICBitmapFrameDecode> frame;
            ComPtr<IWICFormatConverter> converter;
            if (FAILED(wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) ||
                FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) || !w || !h || w > 8192 || h > 8192 ||
                FAILED(wic->CreateFormatConverter(&converter)) ||
                FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)))
                return false;
            rgba.resize(size_t(w) * h * 4);
            return SUCCEEDED(converter->CopyPixels(nullptr, w * 4, UINT(rgba.size()), rgba.data()));
        }

        std::vector<uint8_t> Blocks(const uint8_t* rgba, uint32_t w, uint32_t h)
        {
            const uint32_t bw = w / 4, bh = h / 4;
            std::vector<uint8_t> out(size_t(bw) * bh * 4);
            for (uint32_t by = 0; by < bh; by++)
                for (uint32_t bx = 0; bx < bw; bx++)
                {
                    uint32_t sum[4] = {};
                    for (uint32_t y = 0; y < 4; y++)
                        for (uint32_t x = 0; x < 4; x++)
                        {
                            const uint8_t* p = &rgba[(size_t(by * 4 + y) * w + bx * 4 + x) * 4];
                            for (int c = 0; c < 3; c++)
                                sum[c] += p[c] * p[3];
                            sum[3] += p[3];
                        }
                    uint8_t* o = &out[(size_t(by) * bw + bx) * 4];
                    for (int c = 0; c < 3; c++)
                        o[c] = uint8_t(sum[3] ? (sum[c] + sum[3] / 2) / sum[3] : 0);
                    o[3] = uint8_t((sum[3] + 8) / 16);
                }
            return out;
        }

        void ReadPack()
        {
            const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            ComPtr<IWICImagingFactory> wic;
            // The active mods first, the last one (that wins) first of all: for the same picture the first match is kept.
            // Then the "hd" folder next to the game folder.
            std::vector<std::pair<fs::path, std::string>> roots; // folder, label for the log
            const auto& mods = modlayer::Active();
            for (auto m = mods.rbegin(); m != mods.rend(); ++m)
                roots.push_back({ m->dir / "hd", "mod " + m->name + ": " });
            roots.push_back({ g_gameRoot.parent_path() / "hd", "" });
            std::vector<Entry> entries;
            std::error_code ec;
            if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))))
                for (const auto& [root, label] : roots)
                {
                    if (!fs::is_directory(root, ec))
                        continue;
                    const size_t before = entries.size();
                    for (auto it = fs::recursive_directory_iterator(root, ec); it != fs::recursive_directory_iterator(); it.increment(ec))
                    {
                        if (ec)
                            break;
                        const fs::path& original = it->path();
                        if (!it->is_regular_file(ec) || original.extension() != ".png" || original.parent_path().filename() != "original")
                            continue;
                        Entry e;
                        e.big = original.parent_path().parent_path() / original.filename();
                        e.name = label + fs::relative(e.big, root, ec).generic_string();
                        std::vector<uint8_t> rgba;
                        if (!fs::exists(e.big, ec) || !ReadPng(wic.Get(), original, e.w, e.h, rgba) || e.w % 4 || e.h % 4)
                            continue;
                        e.blocks = Blocks(rgba.data(), e.w, e.h);
                        entries.push_back(std::move(e));
                    }
                    if (entries.size() > before)
                        LOGI("[hd] %zu pictures in %s", entries.size() - before, root.string().c_str());
                }
            wic.Reset();
            if (SUCCEEDED(co))
                CoUninitialize();
            for (const Entry& e : entries)
                if (std::find(s_sizes.begin(), s_sizes.end(), uint64_t(e.w) | uint64_t(e.h) << 32) == s_sizes.end())
                    s_sizes.push_back(uint64_t(e.w) | uint64_t(e.h) << 32);
            s_entries = std::move(entries);
            s_state = 2;
        }

        std::shared_ptr<const Image> Load(Entry& e)
        {
            const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            ComPtr<IWICImagingFactory> wic;
            uint32_t w = 0, h = 0;
            std::vector<uint8_t> rgba;
            const bool read = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
                              ReadPng(wic.Get(), e.big, w, h, rgba);
            wic.Reset();
            if (SUCCEEDED(co))
                CoUninitialize();
            const uint32_t scale = e.w ? w / e.w : 0;
            if (!read || scale < 2 || scale > 8 || w != e.w * scale || h != e.h * scale)
            {
                LOGW("[hd] %s: not a whole multiple of the original %ux%u (%ux%u)", e.name.c_str(), e.w, e.h, w, h);
                return nullptr;
            }
            auto image = std::make_shared<Image>();
            image->scale = scale;
            image->levels.push_back(std::move(rgba));
            // Halves down to the original's size and below (weighted by alpha, so what cannot be seen doesn't stain).
            for (uint32_t lw = w, lh = h; lw > 4 && lh > 4 && image->levels.size() < 12;)
            {
                const std::vector<uint8_t>& from = image->levels.back();
                const uint32_t nw = lw / 2, nh = lh / 2;
                std::vector<uint8_t> to(size_t(nw) * nh * 4);
                for (uint32_t y = 0; y < nh; y++)
                    for (uint32_t x = 0; x < nw; x++)
                    {
                        uint32_t sum[4] = {}, plain[3] = {};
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
                image->levels.push_back(std::move(to));
                lw = nw;
                lh = nh;
            }
            return image;
        }

        bool Ready()
        {
            int state = s_state.load(std::memory_order_acquire);
            if (state == 0 && s_state.compare_exchange_strong(state, 1))
                std::thread(ReadPack).detach();
            return s_state.load(std::memory_order_acquire) == 2;
        }
    }

    void SetEnabled(bool on) { s_enabled = on; }

    bool Wanted(uint32_t w, uint32_t h)
    {
        if (!s_enabled.load(std::memory_order_relaxed) || !Ready())
            return false;
        return std::find(s_sizes.begin(), s_sizes.end(), uint64_t(w) | uint64_t(h) << 32) != s_sizes.end();
    }

    uint64_t Salt() { return 0x48442D7061636B31ull; }

    std::shared_ptr<const Image> Find(uint64_t contentId, const std::vector<uint8_t>& rgba, uint32_t w, uint32_t h)
    {
        if (!Wanted(w, h) || rgba.size() != size_t(w) * h * 4)
            return nullptr;
        std::lock_guard lock(s_mutex);
        auto known = s_matches.find(contentId);
        int index = known != s_matches.end() ? known->second : -2;
        if (index == -2)
        {
            // The original closest to this picture, if it is the same picture.
            const std::vector<uint8_t> mine = Blocks(rgba.data(), w, h);
            double best = 1e9;
            index = -1;
            for (size_t i = 0; i < s_entries.size(); i++)
            {
                const Entry& e = s_entries[i];
                if (e.w != w || e.h != h)
                    continue;
                uint64_t total = 0;
                int worst = 0;
                for (size_t k = 0; k < mine.size(); k++)
                {
                    const int d = std::abs(int(mine[k]) - int(e.blocks[k]));
                    total += d;
                    worst = std::max(worst, d);
                }
                const double mean = double(total) / double(mine.size());
                if (mean < best && mean < 1.5 && worst < 24)
                {
                    best = mean;
                    index = int(i);
                }
            }
            s_matches[contentId] = index;
            if (index >= 0)
                LOGI("[hd] texture %016llX is %s (difference %.2f)", (unsigned long long)contentId, s_entries[index].name.c_str(), best);
        }
        if (index < 0)
            return nullptr;
        Entry& e = s_entries[index];
        if (!e.image && !e.failed)
        {
            e.image = Load(e);
            e.failed = !e.image;
        }
        return e.image;
    }
}
