// Raw (container-less) shader microcode -> HLSL (xenos/raw_translate) -> DXIL, cached by hash.
#include "raw_shaders.h"
#include "shader_compiler.h"
#include "xenos/raw_translate.h"
#include "../common.h"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <unordered_map>

#define XXH_INLINE_ALL
#include "../../tools/XenosRecomp/thirdparty/xxHash/xxhash.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace fs = std::filesystem;

namespace rt::gpu
{
    namespace
    {
        std::mutex s_mutex;
        std::unordered_map<uint64_t, std::shared_ptr<const RawShader>> s_cache;
        std::string s_include;
        fs::path s_dumpDir;
        fs::path s_diskDir; // compiled shaders kept between runs (see GetRawShader)

        // Bump when the translator (xenos/raw_translate) or the compile options change: the disk
        // cache directory name includes it (and a hash of shader_common.h), so stale DXIL is never used.
        constexpr uint32_t kDiskCacheVersion = 2; // 2: internal resolution patches (shader_compiler.cpp)
        constexpr uint32_t kDiskMagic = 0x53524B42; // "BKRS"

        const std::string& Include()
        {
            if (s_include.empty())
            {
                wchar_t path[MAX_PATH];
                DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
                fs::path exeDir = fs::path(std::wstring(path, length)).parent_path();
                std::error_code ec;
                for (fs::path candidate : { exeDir / "shaders_pc" / "shader_common.h", exeDir.parent_path() / "shaders_pc" / "shader_common.h" })
                    if (fs::exists(candidate, ec))
                    {
                        std::ifstream f(candidate, std::ios::binary);
                        std::ostringstream ss;
                        ss << f.rdbuf();
                        s_include = ss.str();
                        break;
                    }
                s_dumpDir = exeDir / "cache" / "raw_hlsl";
                fs::create_directories(s_dumpDir, ec);
                char dir[64];
                snprintf(dir, sizeof(dir), "raw_dxil_v%u_%08X", kDiskCacheVersion,
                         uint32_t(XXH3_64bits(s_include.data(), s_include.size())));
                s_diskDir = exeDir / "cache" / dir;
                fs::create_directories(s_diskDir, ec);
                if (s_include.empty())
                    LOGE("[gpu] shaders_pc/shader_common.h not found");
            }
            return s_include;
        }
    }

    namespace
    {
        // Disk cache record: magic, version, samplerMask, fetch count, fetches, DXIL size, DXIL.
        bool LoadFromDisk(const fs::path& path, RawShader& out)
        {
            std::ifstream f(path, std::ios::binary);
            if (!f)
                return false;
            uint32_t h[4];
            if (!f.read(reinterpret_cast<char*>(h), sizeof(h)) || h[0] != kDiskMagic || h[1] != kDiskCacheVersion || h[3] > 64)
                return false;
            std::vector<uint32_t> fetches(h[3]);
            uint32_t size = 0;
            if (!f.read(reinterpret_cast<char*>(fetches.data()), fetches.size() * 4) || !f.read(reinterpret_cast<char*>(&size), 4) ||
                size == 0 || size > (16u << 20))
                return false;
            auto dxil = std::make_shared<std::vector<uint8_t>>(size);
            if (!f.read(reinterpret_cast<char*>(dxil->data()), size))
                return false;
            out.samplerMask = h[2];
            out.vertexFetchAddresses = std::move(fetches);
            out.dxil = std::move(dxil);
            return true;
        }

        void SaveToDisk(const fs::path& path, const RawShader& s)
        {
            fs::path tmp = path;
            tmp += ".tmp";
            {
                std::ofstream f(tmp, std::ios::binary);
                uint32_t h[4] = { kDiskMagic, kDiskCacheVersion, s.samplerMask, uint32_t(s.vertexFetchAddresses.size()) };
                uint32_t size = uint32_t(s.dxil->size());
                f.write(reinterpret_cast<const char*>(h), sizeof(h));
                f.write(reinterpret_cast<const char*>(s.vertexFetchAddresses.data()), s.vertexFetchAddresses.size() * 4);
                f.write(reinterpret_cast<const char*>(&size), 4);
                f.write(reinterpret_cast<const char*>(s.dxil->data()), size);
                if (!f)
                    return;
            }
            std::error_code ec;
            fs::rename(tmp, path, ec);
        }
    }

    std::shared_ptr<const RawShader> GetRawShader(const uint32_t* code, uint32_t dwords, bool pixel, uint64_t key,
                                                  const std::vector<xenosraw::Interpolator>* pixelInterpolators, uint32_t paramGenReg)
    {
        std::lock_guard lock(s_mutex);
        auto it = s_cache.find(key);
        if (it != s_cache.end())
            return it->second;
        auto shader = std::make_shared<RawShader>();
        Include();
        char file[64];
        snprintf(file, sizeof(file), "%016llX.%s.bin", (unsigned long long)key, pixel ? "ps" : "vs");
        if (LoadFromDisk(s_diskDir / file, *shader))
        {
            s_cache[key] = shader;
            return shader;
        }
        xenosraw::Result result;
        if (!xenosraw::Translate(code, dwords, pixel, Include(), pixelInterpolators, result, paramGenReg))
        {
            LOGE("[gpu] raw %s shader %016llX: translation failed", pixel ? "pixel" : "vertex", (unsigned long long)key);
            s_cache[key] = nullptr;
            return nullptr;
        }
        char name[64];
        snprintf(name, sizeof(name), "%016llX.%s.hlsl", (unsigned long long)key, pixel ? "ps" : "vs");
        std::ofstream(s_dumpDir / name, std::ios::binary) << result.hlsl;
        shader->dxil = CompileHlsl(result.hlsl, pixel, 0);
        shader->samplerMask = SamplerMaskFromHlsl(result.hlsl);
        shader->vertexFetchAddresses = std::move(result.vertexFetchAddresses);
        LOGI("[gpu] raw %s shader %016llX (%u dwords): %s, %zu vertex fetches", pixel ? "pixel" : "vertex",
             (unsigned long long)key, dwords, shader->dxil ? "compiled" : "COMPILE FAILED", shader->vertexFetchAddresses.size());
        if (!shader->dxil)
            shader = nullptr;
        else
            SaveToDisk(s_diskDir / file, *shader);
        s_cache[key] = shader;
        return shader;
    }
}
