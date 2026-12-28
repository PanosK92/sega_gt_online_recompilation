#include "xbox/files.h"
#include "xbox/memory.h"
#include "xbox/threads.h"
#include "app/package_paths.h"
#ifdef _WIN32
#include <winternl.h>
#else
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#endif
#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <algorithm>
#include <array>
#include <cstdlib>
#include <format>
#include <fstream>
#include <ostream>

namespace
{
constexpr std::string_view utility = "\\Device\\Harddisk0\\Partition3";
constexpr uint32_t config_begin = 8 * 512, config_end = 32 * 512;
#ifdef _WIN32
constexpr uint32_t no_intermediate_buffering = 0x8;
#endif
std::filesystem::path utility_directory() { return sgt::host::cache_directory() / "xbox-utility"; }

#ifdef _WIN32
NTSTATUS complete_io(NTSTATUS result, HANDLE completion, const IO_STATUS_BLOCK& io)
{
    if (result != 0x103) return result;
    if (WaitForSingleObject(completion, INFINITE) != WAIT_OBJECT_0)
        throw std::runtime_error("Waiting for Xbox file I/O failed");
    return io.Status;
}
#else
constexpr uint32_t FILE_SUPERSEDE = 0;
constexpr uint32_t FILE_OPEN = 1;
constexpr uint32_t FILE_CREATE = 2;
constexpr uint32_t FILE_OPEN_IF = 3;
constexpr uint32_t FILE_OVERWRITE = 4;
constexpr uint32_t FILE_OVERWRITE_IF = 5;
constexpr uint32_t FILE_SUPERSEDED = 0;
constexpr uint32_t FILE_OPENED = 1;
constexpr uint32_t FILE_CREATED = 2;
constexpr uint32_t FILE_OVERWRITTEN = 3;
constexpr uint32_t GENERIC_WRITE = 0x40000000u;
constexpr uint32_t FILE_WRITE_DATA = 0x00000002u;
constexpr uint32_t FILE_APPEND_DATA = 0x00000004u;
constexpr uint32_t DELETE_ACCESS = 0x00010000u;
constexpr uint32_t FILE_DIRECTORY_FILE = 0x00000001u;
constexpr uint32_t FILE_NON_DIRECTORY_FILE = 0x00000040u;
constexpr uint32_t FILE_DELETE_ON_CLOSE = 0x00001000u;

int ci_cmp(const char* a, const char* b) { return strcasecmp(a, b); }
int ci_ncmp(const char* a, const char* b, size_t n) { return strncasecmp(a, b, n); }

uint64_t timespec_to_filetime(const timespec& ts)
{
    constexpr uint64_t epoch_bias = 116444736000000000ull;
    return epoch_bias + uint64_t(ts.tv_sec) * 10000000ull + uint64_t(ts.tv_nsec) / 100ull;
}

uint32_t errno_to_ntstatus(int err)
{
    switch (err)
    {
    case 0: return 0;
    case ENOENT: return 0xc0000034;  // STATUS_OBJECT_NAME_NOT_FOUND
    case ENOTDIR: return 0xc0000103; // STATUS_NOT_A_DIRECTORY
    case EISDIR: return 0xc00000ba;  // STATUS_FILE_IS_A_DIRECTORY
    case EEXIST: return 0xc0000035;  // STATUS_OBJECT_NAME_COLLISION
    case EACCES:
    case EPERM: return 0xc0000022;   // STATUS_ACCESS_DENIED
    case EROFS: return 0xc00000a2;   // STATUS_MEDIA_WRITE_PROTECTED
    case ENOSPC: return 0xc000007f;  // STATUS_DISK_FULL
    case ENOTEMPTY: return 0xc0000101; // STATUS_DIRECTORY_NOT_EMPTY
    default: return 0xc0000001;      // STATUS_UNSUCCESSFUL
    }
}

void fill_network_open_info(const struct stat& st, uint8_t out[56])
{
    std::memset(out, 0, 56);
    const uint64_t ctime = timespec_to_filetime(st.st_ctim);
    const uint64_t atime = timespec_to_filetime(st.st_atim);
    const uint64_t mtime = timespec_to_filetime(st.st_mtim);
    const uint64_t size = S_ISDIR(st.st_mode) ? 0ull : uint64_t(st.st_size);
    const uint64_t alloc = (size + 4095ull) & ~4095ull;
    const uint32_t attrs = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
    std::memcpy(out + 0, &ctime, 8);
    std::memcpy(out + 8, &atime, 8);
    std::memcpy(out + 16, &mtime, 8);
    std::memcpy(out + 24, &mtime, 8);
    std::memcpy(out + 32, &alloc, 8);
    std::memcpy(out + 40, &size, 8);
    std::memcpy(out + 48, &attrs, 4);
}

std::filesystem::path find_case_insensitive_child(const std::filesystem::path& dir, const std::string& part)
{
    std::error_code ec;
    const auto exact = dir / part;
    if (std::filesystem::exists(exact, ec))
        return exact;
    if (std::filesystem::is_directory(dir, ec))
    {
        for (const auto& entry : std::filesystem::directory_iterator(dir, ec))
        {
            const std::string name = entry.path().filename().string();
            if (name.size() == part.size() && ci_cmp(name.c_str(), part.c_str()) == 0)
                return entry.path();
        }
    }
    return exact;
}
#endif

bool matches_disc_name(std::string_view pattern, std::string_view name)
{
    size_t p = 0, n = 0, star = pattern.npos, retry = 0;
    while (n < name.size())
    {
        if (p < pattern.size() && (pattern[p] == '?' || pattern[p] == name[n])) { ++p; ++n; }
        else if (p < pattern.size() && pattern[p] == '*') { star = p++; retry = n; }
        else if (star != pattern.npos) { p = star + 1; n = ++retry; }
        else return false;
    }
    while (p < pattern.size() && pattern[p] == '*') ++p;
    return p == pattern.size();
}

bool has_redirected_cache_ancestor(const std::filesystem::path& volume)
{
    const auto& cache = sgt::host::cache_directory();
    if (sgt::host::is_redirected_entry(cache))
        return true;
    std::filesystem::path current = cache;
    for (const auto& part : volume.lexically_relative(cache))
    {
        if (part.empty() || part == ".")
            continue;
        current /= part;
        if (sgt::host::is_redirected_entry(current))
            return true;
    }
    return false;
}
}

#ifndef _WIN32
void XboxFiles::PosixFile::close_now()
{
    if (fd >= 0)
    {
        ::close(fd);
        fd = -1;
    }
    if (delete_on_close && !path.empty())
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
        delete_on_close = false;
    }
}
#endif

void XboxFiles::mount_utility(bool clear)
{
    const auto dir = utility_directory();
    sgt::host::check_cache_tree(dir);
    if (clear)
    {
        created_volumes.erase(dir);
        std::filesystem::remove_all(dir);
    }
    std::filesystem::create_directories(dir);
    created_volumes.insert(dir);
    symbolic_links["\\??\\z:"] = std::string(utility);
}

std::string XboxFiles::resolve(std::string path) const
{
    const auto end = path.find(':');
    if (end == std::string::npos) return path;
    auto key = path.substr(0, end + 1);
    for (auto& c : key) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    const auto link = symbolic_links.find(key);
    if (link != symbolic_links.end()) path.replace(0, end + 1, link->second);
    return path;
}

std::optional<uint32_t> XboxFiles::open_disc(Cpu& cpu, const std::string& path, uint32_t parent,
                                            uint32_t options, uint32_t disposition, uint32_t& handle)
{
    std::string_view tail(path);
    constexpr std::string_view prefix = "\\Device\\CdRom0\\";
    const auto dir = disc_files.find(parent);
#ifdef _WIN32
    if (!_strnicmp(path.c_str(), "D:", 2)) tail.remove_prefix(2);
    else if (!_strnicmp(path.c_str(), prefix.data(), prefix.size())) tail.remove_prefix(prefix.size());
    else if (dir == disc_files.end()) return {};
    const uint32_t write_access = GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE;
#else
    if (!ci_ncmp(path.c_str(), "D:", 2)) tail.remove_prefix(2);
    else if (!ci_ncmp(path.c_str(), prefix.data(), prefix.size())) tail.remove_prefix(prefix.size());
    else if (dir == disc_files.end()) return {};
    const uint32_t write_access = GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA | DELETE_ACCESS;
#endif
    // The disc is read-only. An overlapped handle may complete a cached read
    // immediately. The read service still has to honor its completion object.
    const auto access = cpu.rd32(cpu.r[4] + 8);
    if ((access & write_access) ||
        (disposition != FILE_OPEN && disposition != FILE_OPEN_IF)) return 0xc00000a2;
    auto entry = disc.find(tail, dir == disc_files.end() ? disc.root : dir->second.entry);
    if (!entry) return 0xc0000034;
    if ((options & 1) && !entry->directory()) return 0xc0000103;
    if ((options & 0x40) && entry->directory()) return 0xc00000ba;
    handle = next_handle++;
    disc_files.emplace(handle, DiscFile{*entry});
    return 0;
}

#ifdef _WIN32
uint32_t XboxFiles::storage_name(const std::string& path, uint32_t parent, bool config, std::wstring& native_name,
                                 UNICODE_STRING& unicode, OBJECT_ATTRIBUTES& attrs, std::filesystem::path* resolved_path)
{
    std::string_view name = path;
    HANDLE root = nullptr;
    std::filesystem::path host_path;
    if (parent)
    {
        auto file = files.find(parent);
        if (file == files.end()) throw std::runtime_error("Unknown Xbox parent handle for " + path);
        root = file->second.get();
        if (auto parent_path = file_paths.find(parent); parent_path != file_paths.end())
            host_path = parent_path->second;
    }
    else
    {
        constexpr std::string_view partition = "\\Device\\Harddisk0\\partition1\\";
        std::filesystem::path volume;
        if (name.size() >= partition.size() && !_strnicmp(name.data(), partition.data(), partition.size()))
        {
            name.remove_prefix(partition.size());
            volume = sgt::host::cache_directory() / "userdata" / "xbox" / "partition1";
        }
        else if (config)
        {
            volume = sgt::host::cache_directory() / "userdata" / "xbox";
            name = "config-sectors.bin";
        }
        else if (name.size() >= utility.size() && !_strnicmp(name.data(), utility.data(), utility.size()) &&
                 (name.size() == utility.size() || name[utility.size()] == '\\'))
        {
            name.remove_prefix(utility.size());
            if (!name.empty()) name.remove_prefix(1);
            volume = utility_directory();
        }
        else throw std::runtime_error("Xbox file device has no native implementation yet: " + path);
        if (has_redirected_cache_ancestor(volume))
            return 0xc000050b;
        if (created_volumes.insert(volume).second)
            std::filesystem::create_directories(volume);
        host_path = volume;
        native_name = L"\\??\\" + volume.wstring();
    }
    while (!name.empty())
    {
        const auto end = name.find('\\');
        const auto part = name.substr(0, end);
        if (part.empty() || part == "." || part == ".." || part.back() == ' ' || part.back() == '.' ||
            part.find_first_of("/:*?\"<>|") != part.npos || part.find('\0') != part.npos)
            throw std::runtime_error("Invalid Xbox storage path");
        std::wstring wide_part;
        wide_part.reserve(part.size());
        for (unsigned char ch : part) wide_part.push_back(wchar_t(ch));
        if (!native_name.empty()) native_name += L'\\';
        native_name += wide_part;
        if (!host_path.empty())
        {
            host_path /= wide_part;
            if (sgt::host::is_redirected_entry(host_path))
                return 0xc000050b;
        }
        if (end == name.npos) break;
        name.remove_prefix(end + 1);
    }
    if (native_name.size() > 32766) return 0xc0000106;
    if (resolved_path) *resolved_path = std::move(host_path);
    unicode.Buffer = native_name.data();
    unicode.Length = unicode.MaximumLength = static_cast<USHORT>(native_name.size() * sizeof(wchar_t));
    InitializeObjectAttributes(&attrs, &unicode, OBJ_CASE_INSENSITIVE, root, nullptr);
    return 0;
}
#else
uint32_t XboxFiles::storage_resolve(const std::string& path, uint32_t parent, bool config,
                                    std::filesystem::path& resolved_path)
{
    std::string_view name = path;
    std::filesystem::path host_path;
    if (parent)
    {
        auto file = files.find(parent);
        if (file == files.end()) throw std::runtime_error("Unknown Xbox parent handle for " + path);
        host_path = file->second.path;
    }
    else
    {
        constexpr std::string_view partition = "\\Device\\Harddisk0\\partition1\\";
        std::filesystem::path volume;
        if (name.size() >= partition.size() && !ci_ncmp(name.data(), partition.data(), partition.size()))
        {
            name.remove_prefix(partition.size());
            volume = sgt::host::cache_directory() / "userdata" / "xbox" / "partition1";
        }
        else if (config)
        {
            volume = sgt::host::cache_directory() / "userdata" / "xbox";
            name = "config-sectors.bin";
        }
        else if (name.size() >= utility.size() && !ci_ncmp(name.data(), utility.data(), utility.size()) &&
                 (name.size() == utility.size() || name[utility.size()] == '\\'))
        {
            name.remove_prefix(utility.size());
            if (!name.empty()) name.remove_prefix(1);
            volume = utility_directory();
        }
        else throw std::runtime_error("Xbox file device has no native implementation yet: " + path);
        if (has_redirected_cache_ancestor(volume))
            return 0xc000050b;
        if (created_volumes.insert(volume).second)
            std::filesystem::create_directories(volume);
        host_path = volume;
    }
    while (!name.empty())
    {
        const auto end = name.find('\\');
        const auto part = name.substr(0, end);
        if (part.empty() || part == "." || part == ".." || part.back() == ' ' || part.back() == '.' ||
            part.find_first_of("/:*?\"<>|") != part.npos || part.find('\0') != part.npos)
            throw std::runtime_error("Invalid Xbox storage path");
        host_path = find_case_insensitive_child(host_path, std::string(part));
        if (sgt::host::is_redirected_entry(host_path))
            return 0xc000050b;
        if (end == name.npos) break;
        name.remove_prefix(end + 1);
    }
    resolved_path = std::move(host_path);
    return 0;
}
#endif

uint32_t XboxFiles::create(Cpu& cpu, const std::string& path, uint32_t parent, bool open_only)
{
    const auto sp = cpu.r[4], iosb = cpu.rd32(sp + 16);
    uint32_t handle = 0;
    const auto options = cpu.rd32(sp + (open_only ? 24 : 36));
    const uint32_t disposition = open_only ? FILE_OPEN : cpu.rd32(sp + 32);
#ifdef _WIN32
    const bool disk_config = !parent && !_stricmp(path.c_str(), "\\Device\\Harddisk0\\partition0");
#else
    const bool disk_config = !parent && !ci_cmp(path.c_str(), "\\Device\\Harddisk0\\partition0");
#endif
    if (auto rc = open_disc(cpu, path, parent, options, disposition, handle))
    {
        if (!*rc) cpu.wr32(cpu.rd32(sp + 4), handle);
        cpu.wr32(iosb, *rc);
        cpu.wr32(iosb + 4, *rc ? 0 : 1);
        return *rc;
    }
    const auto record_error = [&](uint32_t code)
    {
        if (int32_t(code) < 0)
            last_storage_failure = std::format("{} {} -> 0x{:08x}", open_only ? "NtOpenFile" : "NtCreateFile", path, code);
        return code;
    };
#ifdef _WIN32
    std::wstring native_name;
    UNICODE_STRING unicode{};
    OBJECT_ATTRIBUTES attrs{};
    std::filesystem::path resolved_path;
    if (const auto rc = storage_name(path, parent, disk_config && open_only && disposition == FILE_OPEN,
                                     native_name, unicode, attrs, &resolved_path)) return record_error(rc);
    std::filesystem::path temporary;
    if (!parent && (backup_enabled || backup_view))
    {
        if (const auto rc = career_path(native_name, cpu.rd32(sp + 8), temporary)) return record_error(rc);
        if (native_name.starts_with(L"\\??\\"))
        {
            resolved_path = native_name.substr(4);
            if (sgt::host::is_redirected_entry(resolved_path))
            {
                if (!temporary.empty()) DeleteFileW(temporary.c_str());
                return record_error(0xc000050b);
            }
        }
        unicode.Buffer = native_name.data();
        unicode.Length = unicode.MaximumLength = static_cast<USHORT>(native_name.size() * sizeof(wchar_t));
    }
    IO_STATUS_BLOCK status{};
    HANDLE result = nullptr;
    LARGE_INTEGER allocation{};
    auto size_ptr = open_only ? 0u : cpu.rd32(sp + 20);
    if (size_ptr) allocation.QuadPart = cpu.rd64(size_ptr);
    static auto create_file = reinterpret_cast<decltype(&NtCreateFile)>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtCreateFile"));
    if (!create_file) throw std::runtime_error("Windows NtCreateFile unavailable");
    const auto attributes = open_only ? 0u : cpu.rd32(sp + 24) & ~0x08u;
    // Unbuffered Xbox transfers are aligned to its 512-byte sectors. Windows would
    // reject them with STATUS_INVALID_PARAMETER on drives with 4096-byte sectors.
    const uint32_t host_options = options & ~no_intermediate_buffering;
    const auto rc = create_file(&result, cpu.rd32(sp + 8) | FILE_READ_ATTRIBUTES | (temporary.empty() ? 0 : DELETE), &attrs, &status,
        size_ptr ? &allocation : nullptr, attributes,
        cpu.rd32(sp + (open_only ? 20 : 28)), disk_config ? FILE_OPEN_IF : disposition, host_options | (temporary.empty() ? 0 : FILE_DELETE_ON_CLOSE), nullptr, 0);
    if (rc < 0 && !temporary.empty()) DeleteFileW(temporary.c_str());
    cpu.wr32(iosb, rc);
    cpu.wr32(iosb + 4, static_cast<uint32_t>(status.Information));
    if (rc >= 0)
    {
        File file(result, CloseHandle);
        if (options & no_intermediate_buffering) unbuffered_files.insert(next_handle);
        if (!(options & (0x10 | 0x20))) overlapped_files.insert(next_handle);
        if (disk_config)
        {
            LARGE_INTEGER size{};
            if (!GetFileSizeEx(result, &size)) throw std::runtime_error("Cannot size Xbox config sectors");
            if (size.QuadPart < config_end - config_begin)
            {
                FILE_END_OF_FILE_INFO end{};
                end.EndOfFile.QuadPart = config_end - config_begin;
                if (!SetFileInformationByHandle(result, FileEndOfFileInfo, &end, sizeof(end)))
                    throw std::runtime_error("Cannot extend Xbox config sectors");
            }
            disk_config_handles.insert(next_handle);
            cpu.wr32(iosb + 4, 1);
        }
        files.emplace(next_handle, std::move(file));
        if (!resolved_path.empty())
            file_paths.emplace(next_handle, std::move(resolved_path));
        cpu.wr32(cpu.rd32(sp + 4), next_handle++);
    }
    return record_error(static_cast<uint32_t>(rc));
#else
    std::filesystem::path resolved_path;
    if (const auto rc = storage_resolve(path, parent, disk_config && open_only && disposition == FILE_OPEN, resolved_path))
        return record_error(rc);
    std::filesystem::path temporary;
    if (!parent && (backup_enabled || backup_view))
    {
        std::wstring native_name = resolved_path.wstring();
        if (const auto rc = career_path(native_name, cpu.rd32(sp + 8), temporary)) return record_error(rc);
        resolved_path = std::filesystem::path(native_name);
        if (sgt::host::is_redirected_entry(resolved_path))
        {
            if (!temporary.empty()) { std::error_code ec; std::filesystem::remove(temporary, ec); }
            return record_error(0xc000050b);
        }
    }

    const uint32_t eff_disp = disk_config ? FILE_OPEN_IF : disposition;
    const bool want_dir = (options & FILE_DIRECTORY_FILE) != 0;
    const bool want_non_dir = (options & FILE_NON_DIRECTORY_FILE) != 0;
    const bool delete_on_close = ((options & FILE_DELETE_ON_CLOSE) != 0) || !temporary.empty();
    const uint32_t access = cpu.rd32(sp + 8);
    const bool need_write = (access & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA | 0x10000000u)) != 0 || disk_config;

    struct stat st{};
    const bool exists = (stat(resolved_path.c_str(), &st) == 0);
    const bool is_existing_dir = exists && S_ISDIR(st.st_mode);
    uint32_t rc = 0;
    uint32_t info = 0;
    int fd = -1;
    bool opened_dir = false;

    if (want_dir)
    {
        if (exists && !is_existing_dir)
        {
            rc = 0xc0000103; // STATUS_NOT_A_DIRECTORY
        }
        else if (eff_disp == FILE_CREATE)
        {
            if (exists) rc = 0xc0000035;
            else if (mkdir(resolved_path.c_str(), 0755) != 0) rc = errno_to_ntstatus(errno);
            else info = FILE_CREATED;
        }
        else if (eff_disp == FILE_OPEN_IF)
        {
            if (!exists)
            {
                if (mkdir(resolved_path.c_str(), 0755) != 0) rc = errno_to_ntstatus(errno);
                else info = FILE_CREATED;
            }
            else info = FILE_OPENED;
        }
        else if (eff_disp == FILE_OPEN)
        {
            if (!exists) rc = 0xc0000034;
            else info = FILE_OPENED;
        }
        else
        {
            rc = 0xc000000d;
        }
        if (rc == 0)
        {
            fd = ::open(resolved_path.c_str(), O_RDONLY | O_DIRECTORY);
            if (fd < 0) rc = errno_to_ntstatus(errno);
            else opened_dir = true;
        }
    }
    else if (is_existing_dir && !want_non_dir && eff_disp == FILE_OPEN)
    {
        fd = ::open(resolved_path.c_str(), O_RDONLY | O_DIRECTORY);
        if (fd < 0) rc = errno_to_ntstatus(errno);
        else { opened_dir = true; info = FILE_OPENED; }
    }
    else
    {
        if (is_existing_dir)
        {
            rc = 0xc00000ba; // STATUS_FILE_IS_A_DIRECTORY
        }
        else
        {
            int oflags = need_write ? O_RDWR : O_RDONLY;
            switch (eff_disp)
            {
            case FILE_OPEN:
                if (!exists) rc = 0xc0000034;
                info = FILE_OPENED;
                break;
            case FILE_CREATE:
                oflags |= O_CREAT | O_EXCL;
                if (!need_write) oflags = O_RDWR | O_CREAT | O_EXCL;
                info = FILE_CREATED;
                break;
            case FILE_OPEN_IF:
                oflags |= O_CREAT;
                if (!need_write && !exists) oflags = O_RDWR | O_CREAT;
                info = exists ? FILE_OPENED : FILE_CREATED;
                break;
            case FILE_OVERWRITE:
                if (!exists) rc = 0xc0000034;
                oflags = O_RDWR | O_TRUNC;
                info = FILE_OVERWRITTEN;
                break;
            case FILE_OVERWRITE_IF:
                oflags = O_RDWR | O_CREAT | O_TRUNC;
                info = exists ? FILE_OVERWRITTEN : FILE_CREATED;
                break;
            case FILE_SUPERSEDE:
                oflags = O_RDWR | O_CREAT | O_TRUNC;
                info = exists ? FILE_SUPERSEDED : FILE_CREATED;
                break;
            default:
                rc = 0xc000000d;
                break;
            }
            if (rc == 0)
            {
                fd = ::open(resolved_path.c_str(), oflags, 0644);
                if (fd < 0 && need_write && !exists && errno == ENOENT)
                    rc = 0xc000003a; // STATUS_OBJECT_PATH_NOT_FOUND
                else if (fd < 0)
                    rc = errno_to_ntstatus(errno);
                else if (access & FILE_APPEND_DATA)
                    lseek(fd, 0, SEEK_END);
            }
        }
    }

    if (int32_t(rc) < 0 && !temporary.empty())
    {
        std::error_code ec;
        std::filesystem::remove(temporary, ec);
    }
    cpu.wr32(iosb, rc);
    cpu.wr32(iosb + 4, int32_t(rc) < 0 ? 0 : info);
    if (int32_t(rc) >= 0)
    {
        PosixFile pf;
        pf.fd = fd;
        pf.path = resolved_path;
        pf.is_dir = opened_dir;
        pf.delete_on_close = delete_on_close;
        pf.options = options;
        if (!(options & (0x10 | 0x20))) overlapped_files.insert(next_handle);
        if (disk_config)
        {
            struct stat cst{};
            if (fstat(fd, &cst) != 0) throw std::runtime_error("Cannot size Xbox config sectors");
            if (uint64_t(cst.st_size) < config_end - config_begin)
            {
                if (ftruncate(fd, off_t(config_end - config_begin)) != 0)
                    throw std::runtime_error("Cannot extend Xbox config sectors");
            }
            disk_config_handles.insert(next_handle);
            cpu.wr32(iosb + 4, 1);
        }
        files.emplace(next_handle, std::move(pf));
        file_paths.emplace(next_handle, resolved_path);
        cpu.wr32(cpu.rd32(sp + 4), next_handle++);
    }
    return record_error(rc);
#endif
}

uint32_t XboxFiles::query(Cpu& cpu)
{
    const auto sp = cpu.r[4], iosb = cpu.rd32(sp + 8), type = cpu.rd32(sp + 20);
    const auto asset = disc_files.find(cpu.rd32(sp + 4));
    if (asset != disc_files.end())
    {
        const auto& entry = asset->second.entry;
        const auto out = cpu.rd32(sp + 12), capacity = cpu.rd32(sp + 16);
        uint32_t bytes = 0;
        if (type == 34) bytes = 56; // FileNetworkOpenInformation
        else if (type == 5) bytes = 24; // FileStandardInformation
        else if (type == 14) bytes = 8; // FilePositionInformation
        else throw std::runtime_error("Unhandled Xbox disc file information class " + std::to_string(type));
        const uint32_t rc = capacity < bytes ? 0xc0000004 : 0;
        cpu.wr32(iosb, rc);
        cpu.wr32(iosb + 4, rc ? 0 : bytes);
        if (rc) return rc;
        std::memset(cpu.host(out), 0, bytes);
        if (type == 14) cpu.wr64(out, asset->second.position);
        else
        {
            const auto times = type == 34 ? 32u : 0u;
            for (unsigned i = 0; i < times; i += 8) cpu.wr64(out + i, disc.timestamp);
            cpu.wr64(out + times, (uint64_t(entry.size) + 2047) & ~uint64_t(2047));
            cpu.wr64(out + times + 8, entry.size);
            if (type == 34) cpu.wr32(out + 48, entry.attributes ? entry.attributes : 0x80);
            else { cpu.wr32(out + 16, 1); cpu.wr8(out + 21, entry.directory()); }
        }
        return rc;
    }
    // The XDK WMA reader queries FileModeInformation on an existing song handle.
    if (type != 34 && type != 14 && type != 16)
        throw std::runtime_error(std::format("Xbox file information class {} at guest PC 0x{:08x} has no native implementation yet", type, cpu.eip));
    auto it = files.find(cpu.rd32(sp + 4));
    if (it == files.end()) return 0xc0000008;
#ifdef _WIN32
    using QueryFile = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, void*, ULONG, FILE_INFORMATION_CLASS);
    static auto query_file = reinterpret_cast<QueryFile>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile"));
    if (!query_file) throw std::runtime_error("Windows NtQueryInformationFile unavailable");
    IO_STATUS_BLOCK status{};
    uint64_t info[7]{};
    const auto submitted = query_file(it->second.get(), &status, info,
        (std::min)(cpu.rd32(sp + 16), static_cast<uint32_t>(sizeof(info))), static_cast<FILE_INFORMATION_CLASS>(type));
    const auto rc = complete_io(submitted, it->second.get(), status);
    // FileModeInformation still reports the mode the game asked for.
    if (rc >= 0 && type == 16 && unbuffered_files.contains(it->first)) info[0] |= no_intermediate_buffering;
    if (rc >= 0) std::memcpy(cpu.host(cpu.rd32(sp + 12)), info, status.Information);
    cpu.wr32(iosb, rc);
    cpu.wr32(iosb + 4, static_cast<uint32_t>(status.Information));
    return rc;
#else
    const auto out = cpu.rd32(sp + 12), capacity = cpu.rd32(sp + 16);
    uint32_t bytes = (type == 34) ? 56u : (type == 14) ? 8u : 4u;
    if (capacity < bytes)
    {
        cpu.wr32(iosb, 0xc0000004);
        cpu.wr32(iosb + 4, 0);
        return 0xc0000004;
    }
    uint32_t rc = 0;
    if (type == 34)
    {
        struct stat st{};
        if (fstat(it->second.fd, &st) != 0) rc = errno_to_ntstatus(errno);
        else
        {
            uint8_t info[56];
            fill_network_open_info(st, info);
            std::memcpy(cpu.host(out), info, 56);
        }
    }
    else if (type == 14)
    {
        const off_t pos = lseek(it->second.fd, 0, SEEK_CUR);
        if (pos < 0) rc = errno_to_ntstatus(errno);
        else cpu.wr64(out, uint64_t(pos));
    }
    else if (type == 16)
    {
        cpu.wr32(out, it->second.options & 0x0000003eu);
    }
    cpu.wr32(iosb, rc);
    cpu.wr32(iosb + 4, rc ? 0 : bytes);
    return rc;
#endif
}

uint32_t XboxFiles::query_storage_directory(Cpu& cpu)
{
    const auto sp = cpu.r[4], handle = cpu.rd32(sp + 4), iosb = cpu.rd32(sp + 20);
    const auto length = cpu.rd32(sp + 28);
    auto finish = [&](uint32_t status, uint32_t transferred = 0) {
        cpu.wr32(iosb, status);
        cpu.wr32(iosb + 4, transferred);
        return status;
    };
    const auto file = files.find(handle);
    if (file == files.end()) return finish(0xc0000008);
    if (length < 64) return finish(0xc0000004);
#ifdef _WIN32
    using QueryDir = NTSTATUS (NTAPI*)(HANDLE, HANDLE, PIO_APC_ROUTINE, void*, PIO_STATUS_BLOCK,
        void*, ULONG, FILE_INFORMATION_CLASS, BOOLEAN, PUNICODE_STRING, BOOLEAN);
    static const auto query_dir = reinterpret_cast<QueryDir>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryDirectoryFile"));
    if (!query_dir) throw std::runtime_error("Windows NtQueryDirectoryFile unavailable");
    auto& scan = storage_scans[handle];
    bool restart = cpu.rd8(sp + 40) != 0;
    if (restart) scan.pending.clear();
    std::wstring pattern;
    UNICODE_STRING filter{};
    if (!scan.started && cpu.rd32(sp + 36))
    {
        for (unsigned char ch : xbox_string(cpu, cpu.rd32(sp + 36))) pattern.push_back(wchar_t(ch));
        if (pattern == L"*.*") pattern = L"*";
        if (pattern.size() > 32767) return finish(0xc0000106);
        filter.Buffer = pattern.data();
        filter.Length = filter.MaximumLength = USHORT(pattern.size() * 2);
    }
    const bool first = !scan.started;
    while (scan.pending.empty())
    {
        alignas(8) std::array<uint8_t, 1024> entry{};
        IO_STATUS_BLOCK io{};
        const auto submitted = query_dir(file->second.get(), nullptr, nullptr, nullptr, &io,
            entry.data(), ULONG(entry.size()), FileDirectoryInformation, TRUE,
            !scan.started && filter.Length ? &filter : nullptr, restart);
        const auto rc = complete_io(submitted, file->second.get(), io);
        scan.started = true;
        restart = false;
        if (rc != 0) return finish(first && uint32_t(rc) == 0x80000006 ? 0xc000000f : uint32_t(rc));
        uint32_t name_bytes;
        std::memcpy(&name_bytes, entry.data() + 60, 4);
        if ((name_bytes & 1) || io.Information < 64 || name_bytes > io.Information - 64)
            throw std::runtime_error("Invalid Windows directory record");
        std::wstring_view name(reinterpret_cast<const wchar_t*>(entry.data() + 64), name_bytes / 2);
        if (name == L"." || name == L".." || std::any_of(name.begin(), name.end(), [](wchar_t ch) { return ch > 255; }))
            continue;
        scan.pending.assign(entry.begin(), entry.begin() + 64);
        const uint32_t size = uint32_t(name.size());
        std::memcpy(scan.pending.data() + 60, &size, 4);
        for (auto ch : name) scan.pending.push_back(uint8_t(ch));
    }
    const auto bytes = (std::min)(length, uint32_t(scan.pending.size()));
    std::memcpy(cpu.host(cpu.rd32(sp + 24)), scan.pending.data(), bytes);
    if (bytes < scan.pending.size()) return finish(0x80000005, bytes);
    scan.pending.clear();
    return finish(0, bytes);
#else
    auto& scan = storage_scans[handle];
    const bool first = !scan.started;
    const bool restart = cpu.rd8(sp + 40) != 0;
    if (first || restart)
    {
        scan.pending.clear();
        if (first)
        {
            const auto filter = cpu.rd32(sp + 36);
            scan.pattern = filter ? path_key(xbox_string(cpu, filter)) : "*";
            if (scan.pattern.empty() || scan.pattern == "*.*") scan.pattern = "*";
            scan.started = true;
        }
        scan.entries.clear();
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(file->second.path, ec))
            scan.entries.push_back(e.path());
        std::sort(scan.entries.begin(), scan.entries.end());
        scan.index = 0;
    }
    while (scan.pending.empty())
    {
        if (scan.index >= scan.entries.size())
            return finish(first ? 0xc000000f : 0x80000006);
        const auto p = scan.entries[scan.index++];
        const std::string name = p.filename().string();
        if (name == "." || name == ".." ||
            std::any_of(name.begin(), name.end(), [](char ch) { return static_cast<unsigned char>(ch) > 127; }))
            continue;
        if (!matches_disc_name(scan.pattern, path_key(name)))
            continue;
        struct stat st{};
        if (stat(p.c_str(), &st) != 0)
            continue;
        scan.pending.assign(64, 0);
        const uint64_t ctime = timespec_to_filetime(st.st_ctim);
        const uint64_t atime = timespec_to_filetime(st.st_atim);
        const uint64_t mtime = timespec_to_filetime(st.st_mtim);
        const uint64_t fsize = S_ISDIR(st.st_mode) ? 0ull : uint64_t(st.st_size);
        const uint64_t alloc = (fsize + 4095ull) & ~4095ull;
        const uint32_t attrs = S_ISDIR(st.st_mode) ? 0x10u : 0x80u;
        const uint32_t nlen = uint32_t(name.size());
        std::memcpy(scan.pending.data() + 8, &ctime, 8);
        std::memcpy(scan.pending.data() + 16, &atime, 8);
        std::memcpy(scan.pending.data() + 24, &mtime, 8);
        std::memcpy(scan.pending.data() + 32, &mtime, 8);
        std::memcpy(scan.pending.data() + 40, &fsize, 8);
        std::memcpy(scan.pending.data() + 48, &alloc, 8);
        std::memcpy(scan.pending.data() + 56, &attrs, 4);
        std::memcpy(scan.pending.data() + 60, &nlen, 4);
        scan.pending.insert(scan.pending.end(), name.begin(), name.end());
    }
    const auto bytes = (std::min)(length, uint32_t(scan.pending.size()));
    std::memcpy(cpu.host(cpu.rd32(sp + 24)), scan.pending.data(), bytes);
    if (bytes < scan.pending.size()) return finish(0x80000005, bytes);
    scan.pending.clear();
    return finish(0, bytes);
#endif
}

uint32_t XboxFiles::query_directory(Cpu& cpu, std::ostream& log)
{
    const auto sp = cpu.r[4], iosb = cpu.rd32(sp + 20), out = cpu.rd32(sp + 24);
    const auto length = cpu.rd32(sp + 28), filter = cpu.rd32(sp + 36);
    if (cpu.rd32(sp + 8) || cpu.rd32(sp + 12) || cpu.rd32(sp + 32) != 1)
        return cpu.stop(cpu.eip, "Xbox directory query mode");
    const auto found = disc_files.find(cpu.rd32(sp + 4));
    if (found == disc_files.end()) return query_storage_directory(cpu);
    auto& dir = found->second;
    const bool first = !dir.scanned;
    if (first || cpu.rd8(sp + 40))
    {
        if (first)
        {
            dir.pattern = filter ? path_key(xbox_string(cpu, filter)) : "*";
            if (dir.pattern.empty() || dir.pattern == "*.*") dir.pattern = "*";
            dir.entries = disc.list(dir.entry);
            dir.scanned = true;
        }
        dir.position = 0;
    }
    uint32_t rc = first ? 0xc000000f : 0x80000006, bytes = 0;
    while (dir.position < dir.entries.size())
    {
        const auto& file = dir.entries[dir.position];
        if (!matches_disc_name(dir.pattern, path_key(file.name))) { ++dir.position; continue; }
        if (length < 64) { rc = 0xc0000004; break; }
        const auto name_size = uint32_t(file.name.size());
        bytes = 64 + (std::min)(length - 64, name_size);
        std::memset(cpu.host(out), 0, 64);
        for (unsigned offset : {8u, 16u, 24u, 32u}) cpu.wr64(out + offset, disc.timestamp);
        cpu.wr64(out + 40, file.size);
        cpu.wr64(out + 48, (uint64_t(file.size) + 2047) & ~uint64_t(2047));
        cpu.wr32(out + 56, file.attributes ? file.attributes : 0x80);
        cpu.wr32(out + 60, name_size);
        std::memcpy(cpu.host(out + 64), file.name.data(), bytes - 64);
        if (bytes < 64 + name_size) rc = 0x80000005;
        else { ++dir.position; rc = 0; }
        break;
    }
    if (rc == 0x80000006)
        log << "Scanned Xbox disc directory " << dir.entry.name << " (" << dir.entries.size() << " entries).\n";
    cpu.wr32(iosb, rc);
    cpu.wr32(iosb + 4, bytes);
    return rc;
}

uint32_t XboxFiles::transfer(Cpu& cpu, bool write)
{
    const auto sp = cpu.r[4], iosb = cpu.rd32(sp + 20);
    if (const auto apc = cpu.rd32(sp + 12); apc && apc != 0x800000e8)
        return cpu.stop(cpu.eip, "Xbox raw file transfer APC");
    const auto asset = disc_files.find(cpu.rd32(sp + 4));
    if (asset != disc_files.end())
    {
        auto& file = asset->second;
        const auto pos = cpu.rd32(sp + 32), wanted = cpu.rd32(sp + 28);
        auto offset = pos ? cpu.rd64(pos) : file.position;
        if (offset == UINT64_MAX - 1) offset = file.position;
        const auto rc = write ? 0xc00000a2u : file.entry.directory() ? 0xc00000bau :
                        wanted && offset >= file.entry.size ? 0xc0000011u : 0u;
        uint32_t bytes = 0;
        if (!rc && wanted)
        {
            bytes = (std::min)(wanted, file.entry.size - uint32_t(offset));
            const auto target = cpu.rd32(sp + 24);
            xbox_prepare_guest_memory(cpu, target, bytes, true);
            disc.read(file.entry, uint32_t(offset), cpu.host(target), bytes);
            file.position = uint32_t(offset) + bytes;
        }
        cpu.wr32(iosb, rc);
        cpu.wr32(iosb + 4, bytes);
        return rc;
    }
    auto it = files.find(cpu.rd32(sp + 4));
    if (it == files.end()) return 0xc0000008;
    const auto pos = cpu.rd32(sp + 32);
    const auto transfer_buffer = cpu.rd32(sp + 24);
    const auto transfer_bytes = cpu.rd32(sp + 28);
    xbox_prepare_guest_memory(cpu, transfer_buffer, transfer_bytes, !write);
#ifdef _WIN32
    using Transfer = NTSTATUS (NTAPI*)(HANDLE, HANDLE, PIO_APC_ROUTINE, void*, PIO_STATUS_BLOCK,
        void*, ULONG, LARGE_INTEGER*, ULONG*);
    const auto ntdll = GetModuleHandleW(L"ntdll.dll");
    static auto read_file = reinterpret_cast<Transfer>(GetProcAddress(ntdll, "NtReadFile"));
    static auto write_file = reinterpret_cast<Transfer>(GetProcAddress(ntdll, "NtWriteFile"));
    auto transfer_file = write ? write_file : read_file;
    if (!transfer_file) throw std::runtime_error("Windows NT file transfer unavailable");
    LARGE_INTEGER offset{};
    if (pos) offset.QuadPart = cpu.rd64(pos);
    if (disk_config_handles.contains(cpu.rd32(sp + 4)))
    {
        if (!pos || offset.QuadPart < config_begin || offset.QuadPart > config_end ||
            transfer_bytes > config_end - offset.QuadPart || (offset.QuadPart | transfer_bytes) % 512)
            return cpu.stop(cpu.eip, "Xbox raw disk outside configuration sectors or unaligned transfer");
        offset.QuadPart -= config_begin;
    }
    IO_STATUS_BLOCK status{};
    File completed(nullptr, CloseHandle);
    if (overlapped_files.contains(it->first))
    {
        completed.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!completed) throw std::runtime_error("Cannot create Xbox file transfer completion event");
    }
    const auto submitted = transfer_file(it->second.get(), completed.get(), nullptr, nullptr, &status,
        cpu.host(transfer_buffer), transfer_bytes, pos ? &offset : nullptr, nullptr);
    const auto rc = complete_io(submitted, completed ? completed.get() : it->second.get(), status);
    cpu.wr32(iosb, rc);
    cpu.wr32(iosb + 4, static_cast<uint32_t>(status.Information));
    return rc;
#else
    bool has_offset = false;
    uint64_t offset = 0;
    if (pos)
    {
        offset = cpu.rd64(pos);
        if (offset != UINT64_MAX - 1 && offset != UINT64_MAX)
            has_offset = true;
    }
    if (disk_config_handles.contains(cpu.rd32(sp + 4)))
    {
        if (!has_offset || offset < config_begin || offset > config_end ||
            transfer_bytes > config_end - offset || (offset | transfer_bytes) % 512)
            return cpu.stop(cpu.eip, "Xbox raw disk outside configuration sectors or unaligned transfer");
        offset -= config_begin;
    }
    uint8_t* buf = cpu.host(transfer_buffer);
    uint32_t total = 0;
    uint32_t rc = 0;
    const bool sync_handle = !overlapped_files.contains(it->first);
    while (total < transfer_bytes)
    {
        ssize_t n = 0;
        if (write)
            n = has_offset ? pwrite(it->second.fd, buf + total, transfer_bytes - total, off_t(offset + total))
                           : ::write(it->second.fd, buf + total, transfer_bytes - total);
        else
            n = has_offset ? pread(it->second.fd, buf + total, transfer_bytes - total, off_t(offset + total))
                           : ::read(it->second.fd, buf + total, transfer_bytes - total);
        if (n < 0)
        {
            if (errno == EINTR) continue;
            rc = errno_to_ntstatus(errno);
            break;
        }
        if (n == 0)
        {
            if (!write && total == 0) rc = 0xc0000011; // STATUS_END_OF_FILE
            break;
        }
        total += uint32_t(n);
    }
    if (has_offset && sync_handle && total > 0)
        lseek(it->second.fd, off_t(offset + total), SEEK_SET);
    cpu.wr32(iosb, rc);
    cpu.wr32(iosb + 4, total);
    return rc;
#endif
}

std::string xbox_string(Cpu& cpu, uint32_t string)
{
    const auto length = cpu.rd16(string);
    if (length > cpu.rd16(string + 2)) throw std::runtime_error("Invalid Xbox counted string");
    return {reinterpret_cast<const char*>(cpu.host(cpu.rd32(string + 4))), length};
}

std::string path_key(std::string path)
{
    for (auto& c : path)
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return path;
}

uint32_t XboxFiles::open_host_file(const std::filesystem::path& path)
{
#ifdef _WIN32
    File file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                          OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr), CloseHandle);
    if (file.get() == INVALID_HANDLE_VALUE)
    {
        (void)file.release();
        return 0xffffffffu;
    }
#else
    PosixFile file;
    file.fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (file.fd < 0) return 0xffffffffu;
    file.path = path;
    file.options = 0x20; // Synchronous, like the game's own song handles.
#endif
    files.emplace(next_handle, std::move(file));
    file_paths.emplace(next_handle, path);
    return next_handle++;
}

bool XboxFiles::close(uint32_t handle)
{
    storage_scans.erase(handle);
    overlapped_files.erase(handle);
#ifdef _WIN32
    unbuffered_files.erase(handle);
#endif
    disk_config_handles.erase(handle);
    file_paths.erase(handle);
    if (handle == disc_handle && disc_open) { disc_open = false; return true; }
    if (handle == save_volume_handle && save_volume_open) { save_volume_open = false; return true; }
    return open_links.erase(handle) || disc_files.erase(handle) || files.erase(handle);
}

bool XboxFiles::dispatch(Cpu& c, uint32_t next, XboxThreads& threads, std::ostream& log)
{
    if (next == 0x800000cf)
    {
        c.r[0] = query_directory(c, log);
        c.eip = c.pop32();
        c.r[4] += 40;
        return true;
    }
    if (next == 0x800000cb) // NtOpenSymbolicLinkObject
    {
        const auto sp = c.r[4], attrs = c.rd32(sp + 8);
        if (c.rd32(attrs)) c.stop(c.eip, "Relative Xbox symbolic link");
        const auto link = symbolic_links.find(path_key(xbox_string(c, c.rd32(attrs + 4))));
        c.r[0] = 0xc0000034;
        if (link != symbolic_links.end())
        {
            open_links.emplace(link_handle, link->second);
            c.wr32(c.rd32(sp + 4), link_handle++);
            c.r[0] = 0;
        }
        c.eip = c.pop32();
        c.r[4] += 8;
        return true;
    }
    if (next == 0x800000d7) // NtQuerySymbolicLinkObject
    {
        const auto sp = c.r[4], out = c.rd32(sp + 8), actual = c.rd32(sp + 12);
        const auto link = open_links.find(c.rd32(sp + 4));
        c.r[0] = 0xc0000008;
        if (link != open_links.end())
        {
            const auto size = static_cast<uint16_t>(link->second.size());
            if (actual) c.wr32(actual, size + 1);
            c.r[0] = 0xc0000023;
            if (size <= c.rd16(out + 2))
            {
                std::memcpy(c.host(c.rd32(out + 4)), link->second.data(), size);
                c.wr16(out, size);
                c.r[0] = 0;
            }
        }
        c.eip = c.pop32();
        c.r[4] += 12;
        return true;
    }
    if (next == 0x80000043 || next == 0x80000045) // IoCreate/DeleteSymbolicLink
    {
        const auto sp = c.r[4];
        const auto name = path_key(xbox_string(c, c.rd32(sp + 4)));
        if (next == 0x80000043)
        {
            const auto target = xbox_string(c, c.rd32(sp + 8));
            c.r[0] = symbolic_links.emplace(name, target).second ? 0 : 0xc0000035;
        }
        else c.r[0] = symbolic_links.erase(name) ? 0 : 0xc0000034;
        c.eip = c.pop32();
        c.r[4] += next == 0x80000043 ? 8 : 4;
        return true;
    }
    if (next == 0x800000d3 || next == 0x800000db || next == 0x800000ec)
    {
        const bool query = next == 0x800000d3; // NtQueryInformationFile, NtReadFile, NtWriteFile
        const auto event = query ? 0 : c.rd32(c.r[4] + 8) & ~1u;
        if (event && !threads.set_event(event, false)) c.r[0] = 0xc0000008;
        else
        {
            c.r[0] = query ? this->query(c) : transfer(c, next == 0x800000ec);
            if (event && int32_t(c.r[0]) >= 0) threads.set_event(event, true);
            if (!query && c.rd32(c.r[4] + 12) && int32_t(c.r[0]) >= 0)
                threads.queue_io_apc(c.rd32(c.r[4] + 16), c.rd32(c.r[4] + 20));
        }
        if (c.r[0]) log << std::format("Xbox file operation {} returned 0x{:08x}\n", next & 0xffff, c.r[0]);
        c.eip = c.pop32();
        c.r[4] += query ? 20 : 32;
        return true;
    }
    if (next == 0x800000c6) // NtFlushBuffersFile
    {
        const auto sp = c.r[4], handle = c.rd32(sp + 4), iosb = c.rd32(sp + 8);
        const auto file = files.find(handle);
        c.r[0] = 0xc0000008;
        if (file != files.end())
        {
#ifdef _WIN32
            using Flush = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK);
            static const auto flush = reinterpret_cast<Flush>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtFlushBuffersFile"));
            if (!flush) throw std::runtime_error("Windows NtFlushBuffersFile unavailable");
            IO_STATUS_BLOCK status{};
            c.r[0] = complete_io(flush(file->second.get(), &status), file->second.get(), status);
#else
            c.r[0] = (fsync(file->second.fd) == 0) ? 0u : errno_to_ntstatus(errno);
#endif
        }
        else if (disc_files.contains(handle)) c.r[0] = 0xc00000a2;
        c.wr32(iosb, c.r[0]);
        c.wr32(iosb + 4, 0);
        c.eip = c.pop32();
        c.r[4] += 8;
        return true;
    }
    if (next == 0x800000e2) // NtSetInformationFile
    {
        const auto sp = c.r[4], handle = c.rd32(sp + 4), iosb = c.rd32(sp + 8);
        const auto type = c.rd32(sp + 20);
        uint32_t size = 0;
        switch (type)
        {
        case 4: size = 40; break; // FILE_BASIC_INFO
        case 13: size = 1; break; // FileDispositionInformation
        case 14: case 19: case 20: size = 8; break;
        default: c.stop(c.eip, "Xbox set file information class");
        }
        const auto buffer = c.rd32(sp + 12);
        uint32_t rc = 0;
        if (c.rd32(sp + 16) < size) rc = 0xc0000004;
        else if (size == 8 && int64_t(c.rd64(buffer)) < 0) rc = 0xc000000d;
        else if (auto file = files.find(handle); file != files.end())
        {
#ifdef _WIN32
            alignas(8) std::array<uint8_t, sizeof(FILE_BASIC_INFO)> info{};
            std::memcpy(info.data(), c.host(buffer), size);
            using SetFile = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, void*, ULONG, FILE_INFORMATION_CLASS);
            static const auto set_file = reinterpret_cast<SetFile>(
                GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile"));
            if (!set_file) throw std::runtime_error("Windows NtSetInformationFile unavailable");
            IO_STATUS_BLOCK status{};
            rc = complete_io(set_file(file->second.get(), &status, info.data(), size,
                static_cast<FILE_INFORMATION_CLASS>(type)), file->second.get(), status);
#else
            if (type == 4)
            {
                rc = 0; // Timestamps/attributes: no-op on POSIX
            }
            else if (type == 13)
            {
                file->second.delete_on_close = (c.rd8(buffer) != 0);
                rc = 0;
            }
            else if (type == 14)
            {
                const off_t p = lseek(file->second.fd, off_t(c.rd64(buffer)), SEEK_SET);
                rc = (p < 0) ? errno_to_ntstatus(errno) : 0u;
            }
            else if (type == 19 || type == 20)
            {
                rc = (ftruncate(file->second.fd, off_t(c.rd64(buffer))) == 0) ? 0u : errno_to_ntstatus(errno);
            }
#endif
        }
        else if (auto asset = disc_files.find(handle); asset != disc_files.end())
        {
            if (asset->second.entry.directory() && type != 4 && type != 13) rc = 0xc0000008;
            else if (type != 14) rc = 0xc00000a2; // The mounted disc is read-only.
            else asset->second.position = c.rd64(buffer);
        }
        else rc = 0xc0000008;
        if (first_cache_trace && handle == first_cache_trace && !rc && type == 20)
            log << "First cache archive EOF " << c.rd64(c.rd32(sp + 12)) << ".\n" << std::flush;
        c.wr32(iosb, rc);
        c.wr32(iosb + 4, 0);
        c.r[0] = rc;
        c.eip = c.pop32();
        c.r[4] += 20;
        return true;
    }
    if (next == 0x800000d2) // NtQueryFullAttributesFile
    {
        const auto sp = c.r[4], object = c.rd32(sp + 4), out = c.rd32(sp + 8);
        auto parent = c.rd32(object);
        auto path = xbox_string(c, c.rd32(object + 4));
        if (parent == 0xfffffffdu)
        {
            path = "\\??\\" + path;
            parent = 0;
        }
        path = resolve(std::move(path));
        constexpr std::string_view cd = "\\Device\\CdRom0\\";
        const auto dir = disc_files.find(parent);
#ifdef _WIN32
        const bool is_cd = dir != disc_files.end() || !_strnicmp(path.c_str(), cd.data(), cd.size());
#else
        const bool is_cd = dir != disc_files.end() || !ci_ncmp(path.c_str(), cd.data(), cd.size());
#endif
        if (is_cd)
        {
            const auto tail = std::string_view(path).substr(dir != disc_files.end() ? 0 : cd.size());
            const auto entry = disc.find(tail, dir != disc_files.end() ? dir->second.entry : disc.root);
            c.r[0] = entry ? 0 : 0xc0000034;
            if (entry)
            {
                std::memset(c.host(out), 0, 56);
                for (unsigned i = 0; i < 32; i += 8) c.wr64(out + i, disc.timestamp);
                c.wr64(out + 32, (uint64_t(entry->size) + 2047) & ~uint64_t(2047));
                c.wr64(out + 40, entry->size);
                c.wr32(out + 48, entry->attributes ? entry->attributes : 0x80);
            }
        }
        else
        {
#ifdef _WIN32
            std::wstring name;
            UNICODE_STRING unicode{};
            OBJECT_ATTRIBUTES attrs{};
            c.r[0] = storage_name(path, parent, false, name, unicode, attrs);
            if (!c.r[0])
            {
                using Query = NTSTATUS (NTAPI*)(POBJECT_ATTRIBUTES, void*);
                static const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryFullAttributesFile"));
                if (!query) throw std::runtime_error("Windows NtQueryFullAttributesFile unavailable");
                uint64_t info[7]{};
                c.r[0] = query(&attrs, info);
                if (!c.r[0]) std::memcpy(c.host(out), info, sizeof(info));
            }
#else
            std::filesystem::path resolved_path;
            c.r[0] = storage_resolve(path, parent, false, resolved_path);
            if (!c.r[0])
            {
                struct stat st{};
                if (stat(resolved_path.c_str(), &st) != 0)
                    c.r[0] = errno_to_ntstatus(errno);
                else
                {
                    uint8_t info[56];
                    fill_network_open_info(st, info);
                    std::memcpy(c.host(out), info, 56);
                    c.r[0] = 0;
                }
            }
#endif
        }
        c.eip = c.pop32();
        c.r[4] += 8;
        return true;
    }
    if (next == 0x800000be) // NtCreateFile
    {
        const auto attrs = c.rd32(c.r[4] + 12);
        auto parent = c.rd32(attrs);
        auto name = xbox_string(c, c.rd32(attrs + 4));
        if (parent == 0xfffffffdu) // ObDosDevicesDirectory
        {
            name = "\\??\\" + name;
            parent = 0;
        }
        name = resolve(std::move(name));
        c.r[0] = create(c, name, parent);
        if (!c.r[0] && !first_cache_trace &&
#ifdef _WIN32
            GetEnvironmentVariableA("SGT_VERIFY_SCENES", nullptr, 0) > 0 &&
#else
            std::getenv("SGT_VERIFY_SCENES") != nullptr &&
#endif
            path_key(name) == "\\device\\harddisk0\\partition3\\afs\\impreza_ver3.afs")
            first_cache_trace = c.rd32(c.rd32(c.r[4] + 4));
        log << std::format("NtCreateFile {} -> 0x{:08x}\n", name, c.r[0]);
        c.eip = c.pop32();
        c.r[4] += 36;
        return true;
    }
    if (next == 0x800000ca) // NtOpenFile on the mounted XISO device
    {
        const auto sp = c.r[4], attrs = c.rd32(sp + 12), name = c.rd32(attrs + 4);
        auto path = xbox_string(c, name);
        auto parent = c.rd32(attrs);
        if (parent == 0xfffffffdu)
        {
            path = "\\??\\" + path;
            parent = 0;
        }
        path = resolve(std::move(path));
        uint32_t handle, rc = 0;
        const auto options = c.rd32(sp + 24);
#ifdef _WIN32
        const bool is_cdrom_dev = !_stricmp(path.c_str(), "\\Device\\CdRom0");
        const bool is_save_vol = !_stricmp(path.c_str(), "\\Device\\Harddisk0\\partition1\\");
#else
        const bool is_cdrom_dev = !ci_cmp(path.c_str(), "\\Device\\CdRom0");
        const bool is_save_vol = !ci_cmp(path.c_str(), "\\Device\\Harddisk0\\partition1\\");
#endif
        if (auto result = open_disc(c, path, parent, options, FILE_OPEN, handle))
        {
            rc = *result;
            if (!rc && disc_files.at(handle).entry.directory()) log << "Opened Xbox disc directory " << path << "\n";
        }
        else if (!c.rd32(attrs) && is_cdrom_dev &&
            c.rd32(sp + 8) == 0x80100000 && c.rd32(sp + 20) == 1 && c.rd32(sp + 24) == 0x20 && !disc_open)
        {
            disc_open = true;
            handle = disc_handle;
        }
        else if (!c.rd32(attrs) && is_save_vol &&
                 c.rd32(sp + 8) == 0x100001 && c.rd32(sp + 20) == 3 && c.rd32(sp + 24) == 0x800021 && !save_volume_open)
        {
            std::filesystem::create_directories(sgt::host::cache_directory() / "userdata");
            save_volume_open = true;
            handle = save_volume_handle;
        }
        else
        {
            c.r[0] = create(c, path, parent, true);
            c.eip = c.pop32();
            c.r[4] += 24;
            return true;
        }
        if (!rc) c.wr32(c.rd32(sp + 4), handle);
        const auto iosb = c.rd32(sp + 16);
        c.wr32(iosb, rc);
        c.wr32(iosb + 4, rc ? 0 : 1); // FILE_OPENED
        c.r[0] = rc;
        c.eip = c.pop32();
        c.r[4] += 24;
        return true;
    }
    if (next == 0x800000da) // NtQueryVolumeInformationFile
    {
        const auto sp = c.r[4], iosb = c.rd32(sp + 8), out = c.rd32(sp + 12);
        const auto handle = c.rd32(sp + 4);
        if ((!files.contains(handle) && !(save_volume_open && handle == save_volume_handle)) ||
            c.rd32(sp + 20) != 3)
            c.stop(c.eip, "Xbox volume information class or device");
        if (c.rd32(sp + 16) < 24)
        {
            c.r[0] = 0xc0000004; // STATUS_INFO_LENGTH_MISMATCH
            c.wr32(iosb + 4, 0);
        }
        else
        {
            const auto space = std::filesystem::space(sgt::host::cache_directory() / "userdata");
            constexpr uint32_t sector_size = 512, sectors_per_unit = 32;
            c.wr64(out, space.capacity / (sector_size * sectors_per_unit));
            c.wr64(out + 8, space.available / (sector_size * sectors_per_unit));
            c.wr32(out + 16, sectors_per_unit);
            c.wr32(out + 20, sector_size);
            c.wr32(iosb + 4, 24);
            c.r[0] = 0;
        }
        c.wr32(iosb, c.r[0]);
        c.eip = c.pop32();
        c.r[4] += 20;
        return true;
    }
    if (next == 0x800000c4) // NtDeviceIoControlFile
    {
        const auto sp = c.r[4], control = c.rd32(sp + 24);
        if (!disc_open || c.rd32(sp + 4) != disc_handle || c.rd32(sp + 8) ||
            c.rd32(sp + 12) || control != 0x4d014)
            throw std::runtime_error(std::format("Xbox device control 0x{:08x} has no native implementation yet", control));
        const auto iosb = c.rd32(sp + 20);
        c.r[0] = 0xc0000010; // STATUS_INVALID_DEVICE_REQUEST
        c.wr32(iosb, c.r[0]);
        c.wr32(iosb + 4, 0);
        c.eip = c.pop32();
        c.r[4] += 40;
        return true;
    }
    return false;
}
