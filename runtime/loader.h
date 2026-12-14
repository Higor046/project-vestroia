#pragma once
#include "common.h"

#include <filesystem>

namespace rt
{
    struct LoadedModule
    {
        uint32_t base = 0;
        uint32_t size = 0;
        uint32_t entry = 0;
        uint32_t xexHeader = 0;   // guest copy of the XEX headers
        uint32_t ldrEntry = 0;    // X_LDR_DATA_TABLE_ENTRY (module handle)
        uint32_t stackSize = 0;
    };

    extern LoadedModule g_module;

    bool LoadXex(const std::filesystem::path& path);
    uint32_t FindXexHeaderField(uint32_t xexHeader, uint32_t key);
    uint32_t KeTimeStampBundleAddress();
}
