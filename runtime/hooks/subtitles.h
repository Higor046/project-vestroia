// What the characters are saying right now in the cutscenes and the opening (subtitles.cpp), for the subtitles.
#pragma once
#include <filesystem>
#include <string>

namespace rt::voices
{
    struct Voice
    {
        std::string file;   // "vcm0001", "intro_4_3"; empty: nobody is talking
        double seconds = 0; // of it already played
    };
    Voice Playing();
    // The name the player gave to the character, as the game shows it (Latin-1); empty before there is one.
    std::string PlayerName();
    void FileOpened(const std::filesystem::path& path); // any file of the game (kernel/file.cpp)
    void MoviePicture();                                // the movie player draws one (hooks/movie_player.cpp)
}
