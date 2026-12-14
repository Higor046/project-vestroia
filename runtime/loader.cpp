// XEX loader: maps the image into guest memory, fills the recompiled function table and
// resolves kernel variable imports.
#include "loader.h"
#include "memory.h"
#include "kernel/thread.h"
#include "kernel/objects.h"

#include <file.h>
#include <image.h>
#include <xex.h>

#include <string_view>
#include <unordered_map>

namespace
{
    struct ExportInfo { const char* name; bool variable; };

    std::unordered_map<uint32_t, ExportInfo> BuildTable(std::initializer_list<std::tuple<uint32_t, const char*, int>> rows)
    {
        std::unordered_map<uint32_t, ExportInfo> t;
        for (auto& [ord, name, kind] : rows)
            t[ord] = { name, kind == 1 };
        return t;
    }

    constexpr int kFunction = 0, kVariable = 1;
#define XE_EXPORT(module, ordinal, name, kind) { ordinal, #name, kind }
    const auto s_kernelExports = BuildTable({
#include "xbox/xboxkrnl_table.inc"
    });
    const auto s_xamExports = BuildTable({
#include "xbox/xam_table.inc"
    });
#undef XE_EXPORT
}

namespace rt
{
    LoadedModule g_module;

    // Guest kernel variables
    static uint32_t s_keTimeStampBundle = 0;

    uint32_t KeTimeStampBundleAddress() { return s_keTimeStampBundle; }

    static uint32_t AllocVar(uint32_t size)
    {
        return AllocSystem(size, 16);
    }

    static uint32_t ResolveKernelVariable(const char* name)
    {
        std::string_view n(name);
        if (n == "XboxHardwareInfo")
        {
            uint32_t a = AllocVar(16);
            w32(a, 0x00000020);   // flags
            w8(a + 4, 6);         // number of processors
            return a;
        }
        if (n == "XboxKrnlVersion")
        {
            uint32_t a = AllocVar(8);
            w16(a, 2); w16(a + 2, 0); w16(a + 4, 17559); w16(a + 6, 0);
            return a;
        }
        if (n == "ExLoadedCommandLine")
        {
            uint32_t a = AllocVar(0x400);
            strcpy(g2h<char>(a), "\"default.xex\"");
            return a;
        }
        if (n == "XexExecutableModuleHandle")
        {
            uint32_t a = AllocVar(4);
            w32(a, g_module.ldrEntry);
            return a;
        }
        if (n == "KeTimeStampBundle")
        {
            s_keTimeStampBundle = AllocVar(0x18);
            return s_keTimeStampBundle;
        }
        if (n == "VdGpuClockInMHz")
        {
            uint32_t a = AllocVar(4);
            w32(a, 500);
            return a;
        }
        if (n == "VdHSIOCalibrationLock")
        {
            uint32_t a = AllocVar(0x1C);
            w8(a, 1);
            w32(a + 0x10, uint32_t(-1));
            return a;
        }
        // Object types, monitor data, global device pointers: zeroed storage is enough.
        return AllocVar(0x100);
    }

    bool LoadXex(const std::filesystem::path& path)
    {
        std::vector<uint8_t> file = LoadFile(path);
        if (file.empty())
        {
            LOGE("Cannot read %s", path.string().c_str());
            return false;
        }

        Image image = Image::ParseImage(file.data(), file.size());
        if (!image.data)
        {
            LOGE("Failed to parse XEX image");
            return false;
        }

        g_module.base = uint32_t(image.base);
        g_module.size = image.size;
        g_module.entry = uint32_t(image.entry_point);
        // Image + recompiled function table (PPC_LOOKUP_FUNC: 8 bytes per 4-byte instruction slot)
        uint32_t tableEnd = uint32_t(PPC_IMAGE_SIZE + PPC_CODE_SIZE * 2 + 8);
        if (!MapImage(g_module.base, std::max<uint32_t>(image.size, tableEnd)))
        {
            LOGE("Cannot map the image at %08X", g_module.base);
            return false;
        }
        memcpy(g2h<uint8_t>(g_module.base), image.data.get(), image.size);
        LOGI("Image mapped at %08X size 0x%X entry %08X", g_module.base, g_module.size, g_module.entry);

        // Copy the XEX headers into guest memory (RtlImageXexHeaderField reads them).
        auto* header = reinterpret_cast<const Xex2Header*>(file.data());
        uint32_t headerSize = header->headerSize;
        g_module.xexHeader = AllocSystem(headerSize);
        memcpy(g2h<uint8_t>(g_module.xexHeader), file.data(), headerSize);

        // Loader data table entry (X_LDR_DATA_TABLE_ENTRY)
        g_module.ldrEntry = AllocSystem(0x100);
        uint32_t ldr = g_module.ldrEntry;
        for (uint32_t o : { 0u, 8u, 16u }) { w32(ldr + o, ldr + o); w32(ldr + o + 4, ldr + o); }
        w32(ldr + 0x18, g_module.base);
        w32(ldr + 0x1C, g_module.base);
        w32(ldr + 0x20, g_module.size);
        w32(ldr + 0x34, 0x40000000);
        w32(ldr + 0x38, g_module.size);
        w32(ldr + 0x3C, g_module.entry);
        w16(ldr + 0x40, 1);
        w32(ldr + 0x58, g_module.xexHeader);

        // Recompiled function table
        size_t count = 0;
        for (auto* m = PPCFuncMappings; m->guest; ++m, ++count)
            PPC_LOOKUP_FUNC(g_base, m->guest) = m->host;
        LOGI("Function table: %zu entries", count);

        // Kernel variable imports. Xex2LoadImage replaced function thunks with nops and left
        // variable records byte-swapped (host order) in place.
        if (auto* imports = reinterpret_cast<const Xex2ImportHeader*>(getOptHeaderPtr(file.data(), XEX_HEADER_IMPORT_LIBRARIES)))
        {
            std::vector<std::string_view> names;
            auto* str = reinterpret_cast<const char*>(imports + 1);
            size_t off = 0;
            for (uint32_t i = 0; i < imports->numImports; i++)
            {
                names.emplace_back(str + off);
                off += ((names.back().size() + 1) + 3) & ~size_t(3);
            }

            auto* lib = reinterpret_cast<const Xex2ImportLibrary*>(reinterpret_cast<const uint8_t*>(imports) +
                                                                   sizeof(Xex2ImportHeader) + imports->sizeOfStringTable);
            for (uint32_t li = 0; li < imports->numImports; li++)
            {
                std::string_view libName = names[lib->name];
                const auto& table = libName == "xam.xex" ? s_xamExports : s_kernelExports;
                auto* desc = reinterpret_cast<const Xex2ImportDescriptor*>(lib + 1);
                for (uint32_t i = 0; i < lib->numberOfImports; i++)
                {
                    uint32_t slot = desc[i].firstThunk;
                    if (r32(slot) == 0x60000000) // function thunk (nop)
                        continue;
                    uint32_t raw = *g2h<uint32_t>(slot); // host order
                    uint32_t ordinal = raw & 0xFFFF;
                    auto it = table.find(ordinal);
                    if (it == table.end())
                    {
                        LOGW("Unknown import %.*s ordinal 0x%X", int(libName.size()), libName.data(), ordinal);
                        w32(slot, 0);
                        continue;
                    }
                    if (it->second.variable)
                    {
                        uint32_t addr = ResolveKernelVariable(it->second.name);
                        w32(slot, addr);
                        LOGI("Variable import %s -> %08X", it->second.name, addr);
                    }
                    else
                    {
                        // Address slot of a function import: point it at the thunk is not needed
                        // (calls go through recompiled thunks). Leave a recognizable value.
                        w32(slot, 0);
                    }
                }
                lib = reinterpret_cast<const Xex2ImportLibrary*>(reinterpret_cast<const uint8_t*>(lib + 1) +
                                                                 lib->numberOfImports * sizeof(Xex2ImportDescriptor));
            }
        }

        if (auto* tls = reinterpret_cast<const be<uint32_t>*>(getOptHeaderPtr(file.data(), XEX_HEADER_TLS_INFO)))
            ThreadingInit(tls[0], tls[1], tls[2], tls[3]);
        else
            ThreadingInit(64, 0, 0, 0);

        g_module.stackSize = 0x40000;
        if (auto* stack = reinterpret_cast<const be<uint32_t>*>(getOptHeaderPtr(file.data(), XEX_HEADER_DEFAULT_STACK_SIZE)))
            g_module.stackSize = *stack;

        return true;
    }

    // RtlImageXexHeaderField support: find an optional header in the guest copy.
    uint32_t FindXexHeaderField(uint32_t xexHeader, uint32_t key)
    {
        uint32_t count = r32(xexHeader + 0x14);
        for (uint32_t i = 0; i < count; i++)
        {
            uint32_t k = r32(xexHeader + 0x18 + i * 8);
            uint32_t v = r32(xexHeader + 0x18 + i * 8 + 4);
            if (k == key)
            {
                if ((key & 0xFF) == 0)
                    return v;                         // value inline
                if ((key & 0xFF) == 1)
                    return xexHeader + 0x18 + i * 8 + 4; // pointer to inline value
                return xexHeader + v;                 // offset into header
            }
        }
        return 0;
    }
}
