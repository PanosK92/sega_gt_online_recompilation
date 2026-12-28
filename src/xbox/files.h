#pragma once
#include "cpu.h"
#include "xbox/disc.h"
#include "xbox/save.h"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winternl.h>
#else
#include <filesystem>
#include <optional>
#include <vector>
#endif
#include <map>
#include <set>
#include <iosfwd>
#include <memory>
#include <string>

std::string xbox_string(Cpu& cpu, uint32_t string);
std::string path_key(std::string path);
class XboxThreads;

class XboxFiles
{
#ifdef _WIN32
    using File = std::unique_ptr<void, decltype(&CloseHandle)>;
    std::map<uint32_t, File> files;
    std::set<uint32_t> unbuffered_files;
    uint32_t storage_name(const std::string& path, uint32_t parent, bool config, std::wstring& name,
                          UNICODE_STRING& unicode, OBJECT_ATTRIBUTES& attrs,
                          std::filesystem::path* resolved_path = nullptr);
#else
    struct PosixFile
    {
        int fd = -1;
        std::filesystem::path path;
        bool is_dir = false;
        bool delete_on_close = false;
        uint32_t options = 0;
        PosixFile() = default;
        PosixFile(const PosixFile&) = delete;
        PosixFile& operator=(const PosixFile&) = delete;
        PosixFile(PosixFile&& other) noexcept
            : fd(other.fd), path(std::move(other.path)), is_dir(other.is_dir),
              delete_on_close(other.delete_on_close), options(other.options)
        {
            other.fd = -1;
            other.delete_on_close = false;
        }
        PosixFile& operator=(PosixFile&& other) noexcept
        {
            if (this != &other)
            {
                close_now();
                fd = other.fd;
                path = std::move(other.path);
                is_dir = other.is_dir;
                delete_on_close = other.delete_on_close;
                options = other.options;
                other.fd = -1;
                other.delete_on_close = false;
            }
            return *this;
        }
        void close_now();
        ~PosixFile() { close_now(); }
    };
    std::map<uint32_t, PosixFile> files;
    uint32_t storage_resolve(const std::string& path, uint32_t parent, bool config,
                             std::filesystem::path& resolved_path);
#endif
    std::set<uint32_t> disk_config_handles;
    std::set<uint32_t> overlapped_files;
    XboxDisc& disc;
    sgt::host::XboxSaveKeys backup_keys{};
    bool backup_enabled = false, backup_button_down = false;
    unsigned backup_view = 0, last_storage_phase = 0;
    std::filesystem::path protected_slot, browsed_slot;
    std::vector<std::filesystem::path> backup_choices;
    void protect_career(const std::filesystem::path& slot);
    uint32_t career_path(std::wstring& name, uint32_t access, std::filesystem::path& temporary);
    struct DiscFile
    {
        DiscEntry entry;
        uint64_t position = 0;
        std::vector<DiscEntry> entries;
        std::string pattern;
        bool scanned = false;
    };
    std::map<uint32_t, DiscFile> disc_files;
    struct StorageScan
    {
        bool started = false;
        std::vector<uint8_t> pending;
#ifndef _WIN32
        std::string pattern;
        std::vector<std::filesystem::path> entries;
        size_t index = 0;
#endif
    };
    std::map<uint32_t, StorageScan> storage_scans;
    uint32_t query_storage_directory(Cpu& cpu);
    std::optional<uint32_t> open_disc(Cpu& cpu, const std::string& path, uint32_t parent, uint32_t options,
                                      uint32_t disposition, uint32_t& handle);
    uint32_t next_handle = 0x100;
    uint32_t first_cache_trace = 0;
    static constexpr uint32_t disc_handle = 8;
    bool disc_open = false;
    static constexpr uint32_t save_volume_handle = 12;
    bool save_volume_open = false;
    std::map<uint32_t, std::string> open_links;
    uint32_t link_handle = 0x40000000;
    std::map<std::string, std::string> symbolic_links;
    std::set<std::filesystem::path> created_volumes;
    std::map<uint32_t, std::filesystem::path> file_paths;
    std::string last_storage_failure;
public:
    explicit XboxFiles(XboxDisc& disc) : disc(disc) {}
    const std::string& last_storage_error() const { return last_storage_failure; }
    std::string storage_screen(Cpu& cpu, bool enabled, bool select_backup);
    void set_backup_keys(const uint8_t* title, const uint8_t* disk);
    void mount_utility(bool clear);
    bool dispatch(Cpu& cpu, uint32_t next, XboxThreads& threads, std::ostream& log);
    std::string resolve(std::string path) const;
    uint32_t create(Cpu& cpu, const std::string& path, uint32_t parent, bool open_only = false);
    uint32_t query(Cpu& cpu);
    uint32_t query_directory(Cpu& cpu, std::ostream& log);
    uint32_t transfer(Cpu& cpu, bool write);
    // Opens a file of the player's for reading. Returns a guest handle, or 0xffffffff.
    uint32_t open_host_file(const std::filesystem::path& path);
    bool close(uint32_t handle);
    bool is_known_handle(uint32_t handle) const
    {
        return handle == disc_handle || handle == save_volume_handle ||
               (handle >= 0x100u && handle < next_handle) ||
               (handle >= 0x40000000u && handle < link_handle);
    }
};
