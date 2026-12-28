#include "audio/music_folder.h"
#include "recompilation_launcher.h"
#include <algorithm>
#include <stdexcept>
#include <string_view>
#include <system_error>
#ifdef _WIN32
#include <shellapi.h>
#else
#include <SDL3/SDL.h>
#endif

namespace sgt::host
{
namespace fs = std::filesystem;

namespace
{
// The game's own song table (0x59eb34) has 0x400 entries.
constexpr size_t max_songs = 0x400;

std::u16string folded(const fs::path& path)
{
    auto text = path.u16string();
    for (auto& c : text)
    {
        if (c >= u'A' && c <= u'Z') c += u'a' - u'A';
    }
    return text;
}

bool is_song(const fs::path& path)
{
    // macOS leaves "._name.mp3" companions that hold no audio.
    if (path.filename().u16string().front() == u'.') return false;
    const auto extension = folded(path.extension());
    for (const std::u16string_view known : {u".mp3", u".flac", u".ogg", u".wav", u".wma"})
    {
        if (extension == known) return true;
    }
    return false;
}
}

const fs::path& music_directory()
{
    static const auto path = recompilation_launcher::package() / "music";
    return path;
}

std::vector<MusicAlbum> scan_music_folder()
{
    const auto& root = music_directory();
    std::vector<fs::path> songs;
    std::error_code error;
    fs::recursive_directory_iterator entry(root, fs::directory_options::skip_permission_denied, error);
    for (const fs::recursive_directory_iterator end; !error && entry != end; entry.increment(error))
    {
        std::error_code ignored;
        if (entry->is_regular_file(ignored) && is_song(entry->path())) songs.push_back(entry->path());
    }
    std::sort(songs.begin(), songs.end(), [&](const fs::path& a, const fs::path& b)
    {
        const auto folder_a = a.parent_path(), folder_b = b.parent_path();
        if (folder_a != folder_b)
        {
            if (folder_a == root || folder_b == root) return folder_a == root;
            const auto key_a = folded(folder_a), key_b = folded(folder_b);
            return key_a != key_b ? key_a < key_b : folder_a < folder_b;
        }
        const auto key_a = folded(a.filename()), key_b = folded(b.filename());
        return key_a != key_b ? key_a < key_b : a < b;
    });
    if (songs.size() > max_songs) songs.resize(max_songs);

    std::vector<MusicAlbum> albums;
    fs::path folder;
    for (auto& song : songs)
    {
        if (albums.empty() || song.parent_path() != folder)
        {
            folder = song.parent_path();
            albums.push_back({folder == root ? u"My Music" : folder.filename().u16string(), {}});
        }
        albums.back().songs.push_back(std::move(song));
    }
    return albums;
}

void open_music_folder()
{
    const auto& root = music_directory();
    std::error_code error;
    fs::create_directories(root, error);
    if (!fs::is_directory(root)) throw std::runtime_error("Cannot create the music folder; check folder permissions");
#ifdef _WIN32
    if (reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", root.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
        throw std::runtime_error("Windows could not open the music folder");
#else
    if (!SDL_OpenURL(("file://" + root.string()).c_str())) throw std::runtime_error(SDL_GetError());
#endif
}
}
