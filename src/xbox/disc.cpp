#include "xbox/runtime.h"
#include "xbox/disc.h"
#include "app/package_paths.h"
#include <algorithm>
#ifdef _WIN32
#include <windows.h>
#include <wincrypt.h>
#else
#include <strings.h>
#endif
#include <array>
#include <cstring>
#include <fstream>
#include <set>
#include <stdexcept>
#include <utility>

namespace
{
bool same_name(std::string_view a, std::string_view b)
{
#ifdef _WIN32
    return a.size() == b.size() && !_strnicmp(a.data(), b.data(), a.size());
#else
    return a.size() == b.size() && !strncasecmp(a.data(), b.data(), a.size());
#endif
}

std::string disc_name(const std::filesystem::path& path)
{
    const auto name = path.filename().u8string();
    return {name.begin(), name.end()};
}

uint32_t word(const uint8_t* data)
{
    uint32_t value;
    std::memcpy(&value, data, sizeof(value));
    return value;
}

void read_at(std::ifstream& disc, uint64_t offset, void* out, size_t size)
{
    if (!disc.seekg(offset).read(static_cast<char*>(out), size))
        throw XboxDiscError("Truncated or unreadable Xbox disc image");
}

std::string canonical_xbe_sha256(std::vector<uint8_t> normalized, size_t media_check_offset)
{
    // Normalize metadata and media-check fields commonly altered by Xbox ISO/HDD tools
    // (extract-xiso, Qwix, Craxtion, DVD2Xbox) while SHA-256-verifying the rest of the image:
    // - 0x0004..0x0103: 256-byte XBE RSA signature
    // - 0x0220..0x0227: Certificate AllowedMediaTypes & GameRegion flags
    // - 0x0394..0x03a7: .text section SHA-1 header digest
    // - Region-specific XDK media-check-2 opcode (0x7d retail Redump vs 0xeb extract-xiso)
    constexpr uint8_t media_check_retail = 0x7d;
    constexpr uint8_t media_check_patched = 0xeb;
    std::memset(normalized.data() + 0x0004, 0, 0x100);
    std::memset(normalized.data() + 0x0220, 0, 8);
    std::memset(normalized.data() + 0x0394, 0, 20);
    if (normalized[media_check_offset] == media_check_patched)
        normalized[media_check_offset] = media_check_retail;
    return sha256(normalized);
}
}

std::string sha256(const std::vector<uint8_t>& data)
{
    std::array<uint8_t, 32> digest{};
#ifdef _WIN32
    DWORD size = sizeof(digest);
    if (!CryptHashCertificate2(L"SHA256", 0, nullptr, data.data(), DWORD(data.size()), digest.data(), &size))
        throw std::runtime_error("Unable to calculate SHA-256");
#else
    static constexpr uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
    auto rotr = [](uint32_t x, unsigned n) { return (x >> n) | (x << (32 - n)); };
    auto compress = [&](const uint8_t* blk)
    {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i)
            w[i] = (uint32_t(blk[i * 4]) << 24) | (uint32_t(blk[i * 4 + 1]) << 16) |
                   (uint32_t(blk[i * 4 + 2]) << 8) | uint32_t(blk[i * 4 + 3]);
        for (int i = 16; i < 64; ++i)
        {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i)
        {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    };
    const size_t total = data.size();
    size_t pos = 0;
    while (pos + 64 <= total)
    {
        compress(data.data() + pos);
        pos += 64;
    }
    uint8_t tail[128]{};
    const size_t rem = total - pos;
    if (rem) std::memcpy(tail, data.data() + pos, rem);
    tail[rem] = 0x80;
    const size_t padded = (rem + 9 <= 64) ? 64 : 128;
    const uint64_t bits = uint64_t(total) * 8ull;
    for (int i = 0; i < 8; ++i)
        tail[padded - 8 + i] = uint8_t(bits >> (56 - i * 8));
    compress(tail);
    if (padded == 128) compress(tail + 64);
    for (int i = 0; i < 8; ++i)
    {
        digest[i * 4 + 0] = uint8_t(h[i] >> 24);
        digest[i * 4 + 1] = uint8_t(h[i] >> 16);
        digest[i * 4 + 2] = uint8_t(h[i] >> 8);
        digest[i * 4 + 3] = uint8_t(h[i]);
    }
#endif
    std::string hash;
    for (auto byte : digest)
    {
        constexpr char hex[] = "0123456789abcdef";
        hash += hex[byte >> 4];
        hash += hex[byte & 15];
    }
    return hash;
}

XboxDisc::XboxDisc(const std::filesystem::path& path) : input(path, std::ios::binary | std::ios::ate)
{
    if (!input || input.tellg() < 0) throw XboxDiscError("Cannot open the selected disc image or default.xbe");
    if (same_name(disc_name(path), "default.xbe"))
    {
        if (sgt::host::is_redirected_entry(path))
            throw XboxDiscError("Choose default.xbe directly in the extracted game folder.");
        length = uint64_t(input.tellg());
        if (length > UINT32_MAX) throw XboxDiscError("Invalid default.xbe size.");
        extracted_paths = {std::filesystem::absolute(path).parent_path(), path};
        extracted_files.emplace(1, std::move(input));
        root = {"", 0, 0, 16};
        return;
    }
    length = uint64_t(input.tellg());
    constexpr uint64_t descriptor_offset = 32ull * 2048;
    // Sector-zero XISO, full Redump Original Xbox (XGD1), and XGD2/XGD3 partition offsets.
    constexpr std::array<uint64_t, 4> partition_offsets{0ull, 0x18300000ull, 0x0FD90000ull, 0x02080000ull};
    std::array<uint8_t, 2048> descriptor{};
    bool found = false;
    for (const uint64_t offset : partition_offsets)
    {
        if (offset + descriptor_offset + descriptor.size() > length) continue;
        read_at(input, offset + descriptor_offset, descriptor.data(), descriptor.size());
        if (!std::memcmp(descriptor.data(), "MICROSOFT*XBOX*MEDIA", 20) &&
            !std::memcmp(descriptor.data() + 2028, "MICROSOFT*XBOX*MEDIA", 20))
        {
            partition_offset = offset;
            found = true;
            break;
        }
    }
    if (!found)
    {
        if (length >= 4)
        {
            std::array<uint8_t, 4> magic{};
            read_at(input, 0, magic.data(), magic.size());
            if (!std::memcmp(magic.data(), "CISO", 4))
                throw XboxDiscError("Compressed Xbox images (.cci/.cso) are not supported. Decompress to an .iso or .xiso.iso first.");
            if (!std::memcmp(magic.data(), "XBEH", 4))
                throw XboxDiscError("Select default.xbe in the root of the extracted Sega GT Online disc.");
            if (!std::memcmp(magic.data(), "PK\x03\x04", 4) || !std::memcmp(magic.data(), "7z\xBC\xAF", 4) ||
                !std::memcmp(magic.data(), "Rar!", 4))
                throw XboxDiscError("The selected file is a compressed archive. Extract the disc image or the complete game folder first.");
        }
        throw XboxDiscError("Unrecognized Xbox disc image (no Xbox game partition found). Select an Xbox ISO, XISO or extracted default.xbe.");
    }
    std::memcpy(&timestamp, descriptor.data() + 28, sizeof(timestamp));
    root = {"", word(descriptor.data() + 20), word(descriptor.data() + 24), 16};
}

void XboxDisc::read(const DiscEntry& file, uint32_t offset, void* out, uint32_t bytes)
{
    if (uint64_t(offset) + bytes > file.size)
        throw std::runtime_error("Xbox disc entry out of bounds");
    if (!extracted_paths.empty())
    {
        auto& stream = extracted_files.try_emplace(file.sector, extracted_paths.at(file.sector), std::ios::binary).first->second;
        if (!stream.seekg(offset).read(static_cast<char*>(out), bytes))
            throw XboxDiscError("Cannot read extracted game file " + file.name + ". Check the disc extraction.");
        return;
    }
    const uint64_t base = partition_offset + uint64_t(file.sector) * 2048;
    if (base + file.size > length)
        throw std::runtime_error("Xbox disc entry out of bounds");
    if (bytes) read_at(input, base + offset, out, bytes);
}

std::vector<DiscEntry> XboxDisc::list_extracted(const DiscEntry& directory)
{
    // Index actual entries once. Never append guest-provided path components to a host path.
    std::vector<DiscEntry> entries;
    try
    {
        // Always verify the exact file selected, including on case-sensitive filesystems.
        if (directory.sector == 0)
            entries.push_back({disc_name(extracted_paths[1]), 1, uint32_t(length), 0x80});
        for (const auto& item : std::filesystem::directory_iterator(extracted_paths.at(directory.sector)))
        {
            const auto name = disc_name(item.path());
            if (directory.sector == 0 && same_name(name, "default.xbe")) continue;
            if (sgt::host::is_redirected_entry(item.path())) continue;
            const bool dir = item.is_directory();
            if (!dir && !item.is_regular_file()) continue;
            const auto size = dir ? 0 : item.file_size();
            if (size > UINT32_MAX || name.size() > 255) continue;
            entries.push_back({name, uint32_t(extracted_paths.size()), uint32_t(size), uint8_t(dir ? 16 : 0x80)});
            extracted_paths.push_back(item.path());
        }
    }
    catch (const std::filesystem::filesystem_error&)
    {
        throw XboxDiscError("Cannot read the extracted game folder. Check its contents and permissions.");
    }
    std::sort(entries.begin(), entries.end(), [](const DiscEntry& a, const DiscEntry& b) { return a.name < b.name; });
    return entries;
}

std::vector<DiscEntry> XboxDisc::list(const DiscEntry& directory)
{
    if (!directory.directory() || directory.size > 16 * 1024 * 1024)
        throw std::runtime_error("Invalid Xbox disc directory");
    if (!directory.size && extracted_paths.empty()) return {};
    const uint64_t key = (uint64_t(directory.sector) << 32) | directory.size;
    if (const auto cached = directory_cache.find(key); cached != directory_cache.end())
        return cached->second;
    if (!extracted_paths.empty())
        return directory_cache.emplace(key, list_extracted(directory)).first->second;
    std::vector<uint8_t> data(directory.size);
    read(directory, 0, data.data(), directory.size);
    std::vector<uint32_t> pending{0};
    std::set<uint32_t> visited;
    while (!pending.empty())
    {
        const auto offset = pending.back();
        pending.pop_back();
        if (!visited.insert(offset).second || offset + 14 > data.size())
            throw std::runtime_error("Invalid Xbox disc directory link");
        const auto* h = data.data() + offset;
        if (!h[13] || offset + 14 + h[13] > data.size())
            throw std::runtime_error("Invalid Xbox disc entry name");
        for (unsigned field : {0u, 2u})
        {
            const auto child = 4u * (h[field] | h[field + 1] << 8);
            if (child) pending.push_back(child);
        }
    }
    std::vector<DiscEntry> result;
    result.reserve(visited.size());
    for (auto offset : visited)
    {
        const auto* h = data.data() + offset;
        result.push_back({std::string(reinterpret_cast<const char*>(h + 14), h[13]),
                          word(h + 4), word(h + 8), h[12]});
    }
    directory_cache.emplace(key, result);
    return result;
}

std::optional<DiscEntry> XboxDisc::find(std::string_view path, DiscEntry directory)
{
    while (!path.empty())
    {
        const auto split = path.find_first_of("/\\");
        const auto part = path.substr(0, split);
        if (!part.empty())
        {
            if (!directory.directory()) return {};
            auto entries = list(directory);
            auto entry = std::find_if(entries.begin(), entries.end(), [&](const DiscEntry& item) {
                return same_name(item.name, part);
            });
            if (entry == entries.end()) return {};
            directory = *entry;
        }
        if (split == path.npos) break;
        path.remove_prefix(split + 1);
    }
    return directory;
}

XboxExecutable XboxDisc::executable()
{
    struct Release
    {
        XboxRegion region;
        uint32_t size, media_check_offset, allowed_media, game_region;
        const char* retail_hash;
        const char* canonical_hash;
    };
    constexpr std::array releases{
        Release{XboxRegion::europe, 8065024, 0x17be46, 0x2, 4, XBE_SHA256,
            "51ce274cdbf8c7b2d98df07f40daccfd140c867bebb436c1d68231b5380b31bd"},
        Release{XboxRegion::us, 8056832, 0x17a556, 0x202, 1,
            "5be11442d61efbea94b4e5cf19d44dcc7af4771203208fa2d7fe86a2a03ac7e4",
            "8b7f18eef68a5afd01bdb6dba1f2e6eaa094110e5c2edab96b69a8fc36a45d68"},
        Release{XboxRegion::japan, 8056832, 0x17a0c6, 0x202, 2,
            "0dfc75333e053f7b506a8bbdab328fd836ab12fc680d02495d6ff2a99c91608e",
            "c60d82310175c20f484a5b91208ec05084ae739d6652ebefb17515d59b7b8fae"}};
    constexpr uint8_t media_check_retail = 0x7d;
    constexpr uint8_t media_check_patched = 0xeb;

    auto entry = find("default.xbe", root);
    if (!entry || entry->directory())
        throw XboxDiscError("Missing default.xbe in Xbox disc root. Select the European, US or Japanese Sega GT Online disc.");
    if (std::none_of(releases.begin(), releases.end(), [&](const Release& r) { return r.size == entry->size; }))
        throw XboxDiscError("Unsupported default.xbe (size " + std::to_string(entry->size) + " bytes). Select the European, US or Japanese Sega GT Online disc.");
    std::vector<uint8_t> xbe(entry->size);
    read(*entry, 0, xbe.data(), entry->size);
    const std::string raw_hash = sha256(xbe);
    // The US and Japanese executables have the same size, so only the hash tells them apart.
    const auto verified = std::find_if(releases.begin(), releases.end(), [&](const Release& r)
    {
        if (r.size != xbe.size()) return false;
        if (raw_hash == r.retail_hash) return true;
        const auto opcode = xbe[r.media_check_offset];
        return (opcode == media_check_retail || opcode == media_check_patched) &&
               canonical_xbe_sha256(xbe, r.media_check_offset) == r.canonical_hash;
    });
    if (verified == releases.end())
        throw XboxDiscError("Unsupported default.xbe (SHA-256: " + raw_hash + "). Select the European, US or Japanese Sega GT Online disc.");
    if (!extracted_paths.empty())
    {
        for (const char* asset : {"afs/common.afs", "afs/game01.afs", "adx/race08.adx", "aix/open.aix", "movie/gt_op.sfd"})
        {
            const auto file = find(asset, root);
            if (!file || file->directory() || !file->size)
                throw XboxDiscError(std::string("Missing ") + asset + ". Extract the entire disc and keep its folders beside default.xbe.");
        }
    }
    // Keep guest certificate flags identical across unmodified Redump and patched XISOs.
    std::memcpy(xbe.data() + 0x0220, &verified->allowed_media, sizeof(verified->allowed_media));
    std::memcpy(xbe.data() + 0x0224, &verified->game_region, sizeof(verified->game_region));
    return {std::move(xbe), verified->region};
}
