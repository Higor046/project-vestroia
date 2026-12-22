// Project Vestroia - Brazilian Portuguese, in the place of the game's Swedish.
// The player's files are never changed: while the game reads its archive (media\d00.bin = index, d00.arc = data),
// the Swedish entries are answered with a text file built in memory (the player's own English texts with the
// translations of config\lang\pt-BR.txt on top) and with the English voices, videos and menu images.
#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace rt::translation
{
    enum class Source : uint8_t { None, Index, Archive };

    // For a host file being opened: whether reads of it have to go through Read().
    Source Classify(const std::filesystem::path& hostPath);
    // Loose files: the English version of a Swedish voice or video (other paths come back unchanged).
    std::filesystem::path Redirect(const std::filesystem::path& hostPath);
    // Answers a read that the translation replaces. False: read the real file.
    bool Read(Source source, const std::filesystem::path& hostPath, uint64_t offset, void* dst, uint32_t length,
              uint32_t& read);

    // --- pieces (no game state) ---
    // "<section>.<index><tab><text>" lines; '#' starts a comment; \n = line break, \\ = backslash,
    // {F101} = the character U+F101 (the game replaces those with dates, names and numbers).
    using Texts = std::unordered_map<std::string, std::u16string>;
    Texts ParseTexts(std::string_view utf8);
    // Rebuilds a common_<language>.txb with `texts` in place of its own; with no texts, the result is the input.
    // Empty if the file is not in the expected format.
    std::vector<uint8_t> BuildTextFile(std::span<const uint8_t> english, const Texts& texts, size_t* used = nullptr);
    // The language screen: "Svenska" becomes "Português" and its flag the one of Brazil. Input and output are
    // the unpacked file. False if it is not in the expected format.
    bool PatchLanguageScreen(std::vector<uint8_t>& file);
    // The images with words (file name without the language: "spani/my_room/my_room.dat"): the words in
    // translation_words.inc, written with the game's font (font/font.bin, unpacked). False if some could not be written.
    bool HasWords(std::string_view name);
    bool PatchWords(std::string_view name, std::vector<uint8_t>& file, const std::vector<uint8_t>& font);
    std::vector<uint8_t> Unpack(std::span<const uint8_t> file); // XMemCompress; empty on error

    // --- for the subtitles (gpu/subtitle_overlay.cpp) ---
    // A file of the player's archive, unpacked. `media`: the folder with d00.bin. Empty if it is not there.
    std::vector<uint8_t> GameFile(const std::filesystem::path& media, std::string_view name);
    // The letters of the game's text font, enlarged with smooth edges and packed in one image: each letter and, to the
    // right of it, its shadow. Sizes are in pixels of the image.
    struct Letters
    {
        static constexpr int kMargin = 12; // around each letter
        int width = 0, height = 0, capTop = 0, baseline = 0; // rows from the top of a letter's box
        int boxHeight = 0, space = 0;
        std::vector<uint8_t> alpha;
        struct Glyph { int x = 0, y = 0, width = 0; }; // width 0: the font does not have it
        std::array<Glyph, 256> glyphs{};
        std::vector<int8_t> gaps; // 256 x 256, between one letter and the next
    };
    bool MakeLetters(const std::vector<uint8_t>& font, Letters& out);
    // The drawing over the frame of the speech balloon (spani/window/window.dat): 0-255, w x h.
    std::vector<uint8_t> BalloonPattern(const std::vector<uint8_t>& window, int& w, int& h);
}
