#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace sgt::host
{
struct MusicAlbum
{
    std::u16string name;
    std::vector<std::filesystem::path> songs;
};

// The player's own songs: music/ beside the executable, outside the cache so Clear never deletes it.
const std::filesystem::path& music_directory();
// Every folder holding songs is one album. Songs placed directly in music/ form the first one.
std::vector<MusicAlbum> scan_music_folder();
// Creates music/ if needed and shows it in the file manager.
void open_music_folder();
}
