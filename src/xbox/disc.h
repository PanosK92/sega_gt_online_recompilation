#pragma once
#include <cstdint>
#include <fstream>
#include <filesystem>
#include <string_view>
#include <optional>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

struct XboxDiscError : std::runtime_error
{
    using std::runtime_error::runtime_error;
};

struct DiscEntry
{
    std::string name;
    uint32_t sector, size;
    uint8_t attributes;
    bool directory() const { return (attributes & 16) != 0; }
};

enum class XboxRegion
{
    europe,
    us,
    japan
};

struct XboxExecutable
{
    std::vector<uint8_t> bytes;
    XboxRegion region;
};

class XboxDisc
{
    std::ifstream input;
    uint64_t length = 0;
    uint64_t partition_offset = 0;
    std::unordered_map<uint64_t, std::vector<DiscEntry>> directory_cache;
    // On an extracted disc, sectors index the host paths discovered by list().
    std::vector<std::filesystem::path> extracted_paths;
    std::unordered_map<uint32_t, std::ifstream> extracted_files;
    std::vector<DiscEntry> list_extracted(const DiscEntry& directory);
public:
    explicit XboxDisc(const std::filesystem::path& path);
    DiscEntry root;
    uint64_t timestamp = 0;
    std::vector<DiscEntry> list(const DiscEntry& directory);
    std::optional<DiscEntry> find(std::string_view path, DiscEntry directory);
    void read(const DiscEntry& file, uint32_t offset, void* out, uint32_t bytes);
    XboxExecutable executable();
};
