#include "app/frontend_shortcuts.h"
#include "recompilation_launcher.h"
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <stdexcept>
#include <string_view>
#ifdef _WIN32
#include <tlhelp32.h>
#else
#include <SDL3/SDL.h>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace sgt::host
{
namespace
{
namespace fs = std::filesystem;
namespace rl = recompilation_launcher;

std::string read_file(const fs::path& path)
{
    const auto size = fs::file_size(path);
    if (size > 32 * 1024 * 1024) throw std::runtime_error("Unexpected shortcut file size.");
    std::string bytes(static_cast<size_t>(size), '\0');
    if (!std::ifstream(path, std::ios::binary).read(bytes.data(), bytes.size()))
        throw std::runtime_error("Cannot read the shortcut file.");
    return bytes;
}

// Never overwrite an unrelated file or follow a link at the destination.
void write_new(const fs::path& path, const std::string& data)
{
#ifdef _WIN32
    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot create shortcut. Check folder permissions and existing files.");
    DWORD written = 0;
    const bool ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &written, nullptr) && written == data.size();
    const bool closed = CloseHandle(file) != 0;
#else
    const int file = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (file < 0) throw std::runtime_error("Cannot create shortcut. Check folder permissions and existing files.");
    const bool ok = write(file, data.data(), data.size()) == static_cast<ssize_t>(data.size());
    const bool closed = close(file) == 0;
#endif
    if (!ok || !closed)
    {
        fs::remove(path);
        throw std::runtime_error("Cannot finish writing the shortcut.");
    }
}

fs::path create_play_file(const fs::path& exe)
{
#ifdef _WIN32
    const auto path = exe.parent_path() / (exe.stem().wstring() + L"_play.exe");
    auto resource = FindResourceW(nullptr, MAKEINTRESOURCEW(103), MAKEINTRESOURCEW(10));
    const DWORD size = resource ? SizeofResource(nullptr, resource) : 0;
    const auto* bytes = size ? static_cast<const char*>(LockResource(LoadResource(nullptr, resource))) : nullptr;
    if (!bytes) throw std::runtime_error("Missing embedded Play executable.");
    const std::string data(bytes, size);
#else
    const fs::path path = exe.string() + "_play";
    const std::string data = "#!/bin/sh\ncase \"$0\" in\n  *_play) exec \"${0%_play}\" --play ;;\n  *) exit 1 ;;\nesac\n";
#endif
    if (!fs::exists(path))
        write_new(path, data);
    else if (fs::is_symlink(path) || !fs::is_regular_file(path) || read_file(path) != data)
        throw std::runtime_error("A different file already exists at " + path.u8string() + ". Move it before creating a new one.");
#ifndef _WIN32
    fs::permissions(path, fs::perms::owner_exec, fs::perm_options::add);
#endif
    return path;
}

fs::path steam_directory()
{
#ifdef _WIN32
    wchar_t path[32768]{};
    DWORD size = sizeof(path);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ,
                     nullptr, path, &size) == ERROR_SUCCESS && fs::is_directory(fs::path(path) / "userdata"))
        return path;
#else
    if (const auto* home = std::getenv("HOME"))
    {
        for (auto* subdir : {".steam/steam", ".local/share/Steam", ".var/app/com.valvesoftware.Steam/.local/share/Steam"})
        {
            const auto path = fs::path(home) / subdir;
            if (fs::is_directory(path / "userdata")) return path;
        }
    }
#endif
    throw std::runtime_error("Cannot find Steam. Sign in to the desktop client once, then exit Steam and try again.");
}

bool steam_running()
{
#ifdef _WIN32
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot check whether Steam is running.");
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    bool found = false;
    if (Process32FirstW(snapshot, &entry))
    {
        do
        {
            if (_wcsicmp(entry.szExeFile, L"steam.exe") == 0)
            {
                found = true;
                break;
            }
        } while (Process32NextW(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return found;
#else
    for (const auto& entry : fs::directory_iterator("/proc"))
    {
        if (entry.path().filename().string().find_first_not_of("0123456789") != std::string::npos) continue;
        std::string name;
        if (std::getline(std::ifstream(entry.path() / "comm"), name) && name == "steam") return true;
    }
    return false;
#endif
}

fs::path steam_shortcuts(const fs::path& steam)
{
    // Steam stores a 64-bit Steam ID in loginusers.vdf, but names userdata folders by account ID.
    std::ifstream users(steam / "config/loginusers.vdf");
    std::string token, value;
    uint64_t recent = 0;
    if (users >> std::quoted(token) && token == "users" && users >> token && token == "{")
    {
        while (users >> std::quoted(token) && token != "}")
        {
            uint64_t id = 0;
            const auto end = token.data() + token.size();
            const auto parsed = std::from_chars(token.data(), end, id);
            if (parsed.ec != std::errc() || parsed.ptr != end || !(users >> token) || token != "{") break;
            while (users >> std::quoted(token) && token != "}" && users >> std::quoted(value))
            {
                if (token == "MostRecent" && value == "1")
                {
                    if (recent) throw std::runtime_error("Steam has multiple recent accounts. Sign in again to select one.");
                    recent = id;
                }
            }
        }
    }
    const auto folder = steam / "userdata" / std::to_string(static_cast<uint32_t>(recent)) / "config";
    if (!recent || !fs::is_directory(folder))
        throw std::runtime_error("Cannot identify the last Steam account. Sign in to Steam, then exit Steam and try again.");
    return folder / "shortcuts.vdf";
}

// Read only enough binary KeyValues to find existing shortcuts and the end of the list.
// Everything already in the file, including tags and custom launch options, stays byte-identical.
struct ShortcutReader
{
    std::string_view bytes;

    static void require(bool valid)
    {
        if (!valid) throw std::runtime_error("Unrecognized Steam shortcuts.vdf. No shortcuts were changed.");
    }

    unsigned char byte()
    {
        require(!bytes.empty());
        const unsigned char result = bytes.front();
        bytes.remove_prefix(1);
        return result;
    }

    std::string_view string()
    {
        const size_t end = bytes.find('\0');
        require(end != bytes.npos);
        const auto result = bytes.substr(0, end);
        bytes.remove_prefix(end + 1);
        return result;
    }

    void object(std::string_view& exe, std::string_view& options, unsigned depth = 0)
    {
        require(depth < 16);
        for (auto type = byte(); type != 8; type = byte())
        {
            const auto key = string();
            if (type == 0)
                object(exe, options, depth + 1);
            else if (type == 1)
            {
                const auto value = string();
                if (!depth && (key == "Exe" || key == "exe")) exe = value;
                if (!depth && key == "LaunchOptions") options = value;
            }
            else
            {
                require(type == 2 || type == 3 || type == 7);
                const size_t count = type == 7 ? 8 : 4;
                require(bytes.size() >= count);
                bytes.remove_prefix(count);
            }
        }
    }
};

bool append_shortcut(std::string& data, const fs::path& game)
{
    const std::string path = game.u8string();
    if (path.find_first_of("\"\r\n") != path.npos)
        throw std::runtime_error("Steam cannot quote this game path. Move the game to another folder first.");
    const auto exe = '"' + path + '"';
    ShortcutReader reader{data};
    reader.require(reader.byte() == 0 && reader.string() == "shortcuts");
    unsigned index = 0;
    for (auto type = reader.byte(); type != 8; type = reader.byte())
    {
        reader.require(type == 0 && reader.string() == std::to_string(index++));
        std::string_view existing, options;
        reader.object(existing, options);
        if ((existing == exe || existing == path) && options == "--play") return false;
    }
    reader.require(reader.byte() == 8 && reader.bytes.empty());

    const std::string name = "Sega GT Online";
    // Steam's non-Steam app ID is the high bit plus the CRC32 of the quoted path and title.
    uint32_t crc = 0xffffffffu;
    for (unsigned char c : exe + name)
    {
        crc ^= c;
        for (int i = 0; i < 8; ++i)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0u);
    }
    data.resize(data.size() - 2);
    auto key = [&](char type, const std::string& field) { data += type; data += field; data += '\0'; };
    auto text = [&](const char* field, const std::string& value) { key(1, field); data += value; data += '\0'; };
    auto number = [&](const char* field, uint32_t value)
    {
        key(2, field);
        for (int i = 0; i < 4; ++i) data += static_cast<char>(value >> (8 * i));
    };
    key(0, std::to_string(index));
    number("appid", ~crc | 0x80000000u);
    text("AppName", name);
    text("Exe", exe);
    text("StartDir", '"' + game.parent_path().u8string() + '"');
    text("icon", "");
    text("ShortcutPath", "");
    text("LaunchOptions", "--play");
    number("IsHidden", 0);
    number("AllowDesktopConfig", 1);
    number("AllowOverlay", 1);
    number("OpenVR", 0);
    number("Devkit", 0);
    text("DevkitGameID", "");
    number("DevkitOverrideAppID", 0);
    number("LastPlayTime", 0);
    text("FlatpakAppID", "");
    key(0, "tags");
    data.append(4, '\x08');
    return true;
}

bool add_to_steam(const fs::path& steam, const fs::path& game, bool (*is_running)())
{
    auto ensure_closed = [&] {
        if (is_running()) throw std::runtime_error("Exit Steam completely, then choose Add to Steam again.");
    };
    ensure_closed();
    const auto shortcuts = steam_shortcuts(steam);
    if (fs::is_symlink(shortcuts)) throw std::runtime_error("Steam shortcuts.vdf is a symbolic link. No changes made.");
    const bool exists = fs::exists(shortcuts);
    const std::string original = exists ? read_file(shortcuts) : std::string("\0shortcuts\0\x08\x08", 13);
    auto updated = original;
    if (!append_shortcut(updated, game)) return false;

    auto pending = shortcuts;
    pending += ".sgt.tmp";
    write_new(pending, updated);
    try
    {
        if (exists)
        {
            auto backup = shortcuts;
            backup += ".sgt.bak";
            fs::copy_file(shortcuts, backup, fs::copy_options::skip_existing);
        }
        ensure_closed();
        if (fs::exists(shortcuts) != exists || (exists && read_file(shortcuts) != original))
            throw std::runtime_error("Steam shortcuts changed. Try again after Steam has exited.");
        fs::rename(pending, shortcuts);
    }
    catch (...)
    {
        std::error_code ignored;
        fs::remove(pending, ignored);
        throw;
    }
    return true;
}
} // namespace

int create_frontend_shortcut(bool steam, bool show_dialog)
{
    std::string message;
    bool success = true;
    try
    {
        if (steam)
            message = add_to_steam(steam_directory(), rl::executable(), steam_running)
                ? "Added Sega GT Online to Steam. Start Steam to play directly from your library."
                : "Sega GT Online is already set up for direct play in Steam.";
        else
            message = "Select this file in LaunchBox or another frontend to play with your saved settings.\n\n" +
                      create_play_file(rl::executable()).u8string();
    }
    catch (const std::exception& error)
    {
        success = false;
        message = error.what();
    }
    std::fprintf(success ? stdout : stderr, "%s\n", message.c_str());
    if (show_dialog)
    {
#ifdef _WIN32
        MessageBoxW(nullptr, rl::wide(message).c_str(), steam ? L"Add to Steam" : L"Direct play",
                    MB_OK | (success ? MB_ICONINFORMATION : MB_ICONWARNING));
#else
        SDL_ShowSimpleMessageBox(success ? SDL_MESSAGEBOX_INFORMATION : SDL_MESSAGEBOX_WARNING,
                                 steam ? "Add to Steam" : "Direct play", message.c_str(), nullptr);
#endif
    }
    return success ? 0 : 1;
}

void verify_frontend_shortcuts(const fs::path& directory)
{
    const auto game = directory / "Game with spaces.exe";
    const auto play = create_play_file(game);
    if (!fs::file_size(play) || create_play_file(game) != play)
        throw std::runtime_error("Play shortcut creation failed.");

    fs::create_directories(directory / "config");
    fs::create_directories(directory / "userdata/42/config");
    write_new(directory / "config/loginusers.vdf",
              "\"users\"\n{\n\"76561197960265770\"\n{\n\"MostRecent\" \"1\"\n}\n}\n");
    const auto shortcuts = directory / "userdata/42/config/shortcuts.vdf";
    const auto closed = [] { return false; };
    if (!add_to_steam(directory, game, closed)) throw std::runtime_error("Steam shortcut creation failed.");
    const auto first = read_file(shortcuts);
    if (first.find("--play") == first.npos || first.find(game.u8string()) == first.npos ||
        add_to_steam(directory, game, closed) || read_file(shortcuts) != first)
        throw std::runtime_error("Duplicate or incomplete Steam shortcut.");
    if (!add_to_steam(directory, directory / "another game.exe", closed) ||
        read_file(shortcuts).compare(0, first.size() - 2, first, 0, first.size() - 2) != 0 ||
        read_file(directory / "userdata/42/config/shortcuts.vdf.sgt.bak") != first)
        throw std::runtime_error("Existing Steam shortcuts were not preserved.");
    for (bool running : {true, false})
    {
        if (!running) fs::resize_file(shortcuts, 20);
        const auto before = read_file(shortcuts);
        try
        {
            add_to_steam(directory, game, running ? +[] { return true; } : +closed);
        }
        catch (const std::runtime_error&)
        {
            if (read_file(shortcuts) == before) continue;
        }
        throw std::runtime_error("Unsafe Steam shortcut write.");
    }
}
} // namespace sgt::host
