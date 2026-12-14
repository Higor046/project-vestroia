// xexdump: loads a XEX through XenonUtils, prints sections/imports and writes the raw
// decrypted+decompressed image (base-relative) so other tools (Ghidra, scripts) can use it.
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string_view>
#include <vector>
#include <file.h>
#include <image.h>

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::printf("Usage: xexdump <default.xex> [out_image.bin]\n");
        return 1;
    }

    const auto file = LoadFile(argv[1]);
    if (file.empty())
    {
        std::printf("failed to read %s\n", argv[1]);
        return 1;
    }

    Image image = Image::ParseImage(file.data(), file.size());
    std::printf("base=0x%zX size=0x%X entry=0x%zX data=%p\n", image.base, image.size, image.entry_point, (void*)image.data.get());

    for (const auto& s : image.sections)
    {
        std::printf("section %-8s base=0x%08zX size=0x%08X flags=%u\n", s.name.c_str(), s.base, s.size, (unsigned)s.flags);
    }

    size_t imports = 0;
    for (const auto& sym : image.symbols)
    {
        (void)sym;
        imports++;
    }
    std::printf("symbols=%zu\n", imports);

    if (image.data)
    {
        // first instructions at entry point, as a sanity check
        if (auto* p = (const uint8_t*)image.Find(image.entry_point))
        {
            std::printf("entry bytes:");
            for (int i = 0; i < 16; i++) std::printf(" %02X", p[i]);
            std::printf("\n");
        }

        if (argc >= 3)
        {
            std::ofstream out(argv[2], std::ios::binary);
            out.write((const char*)image.data.get(), image.size);
            std::printf("wrote %s\n", argv[2]);
        }
    }

    return 0;
}
