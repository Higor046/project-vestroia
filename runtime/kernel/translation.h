// Project Vestroia - Brazilian Portuguese, in the place of the game's Swedish.
// The player's files are never changed: while the game reads its archive (media\d00.bin = index, d00.arc = data),
// the Swedish entries are answered with a text file built in memory (the player's own English texts with the
// translations of config\lang\pt-BR.txt on top) and with the English voices, videos and menu images.
#pragma once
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
}
