#include "app/package_paths.h"
#include "app/runtime_bundle.h"
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <zlib.h>
extern "C" const unsigned char sgt_runtime_bundle_begin[];
extern "C" const unsigned char sgt_runtime_bundle_end[];
#endif
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <stdexcept>
#include <vector>

namespace sgt::host
{
#ifdef _WIN32
namespace
{
// Self-contained RFC 1950 (zlib) + RFC 1951 (DEFLATE) inflater.
// Avoids Windows cabinet.dll Compression API (CreateDecompressor), which is an
// unimplemented stub under Wine/Proton and crashes immediately on Linux/SteamOS.
struct BitReader
{
    const unsigned char* data = nullptr;
    std::size_t size = 0;
    std::size_t pos = 0;
    std::uint64_t bits = 0;
    int count = 0;

    void refill()
    {
        if (count <= 32 && pos + 4 <= size)
        {
            std::uint32_t word = 0;
            std::memcpy(&word, data + pos, 4);
            bits |= static_cast<std::uint64_t>(word) << count;
            pos += 4;
            count += 32;
            return;
        }
        while (count <= 56 && pos < size)
        {
            bits |= static_cast<std::uint64_t>(data[pos++]) << count;
            count += 8;
        }
    }

    std::uint32_t read_bits(int n)
    {
        if (n == 0)
            return 0;
        if (count < n)
        {
            refill();
            if (count < n)
                throw std::runtime_error("Truncated deflate stream");
        }
        const std::uint32_t value = static_cast<std::uint32_t>(bits & ((1ull << n) - 1ull));
        bits >>= n;
        count -= n;
        return value;
    }

    void align_to_byte()
    {
        const int skip = count & 7;
        bits >>= skip;
        count -= skip;
        const std::size_t unread_bytes = static_cast<std::size_t>(count / 8);
        pos -= unread_bytes;
        bits = 0;
        count = 0;
    }
};

struct HuffmanTable
{
    static constexpr int fast_bits = 10;
    static constexpr int fast_size = 1 << fast_bits;
    static constexpr int fast_mask = fast_size - 1;

    std::uint16_t fast[fast_size]{};
    int count[16]{};
    std::uint16_t symbols[320]{};
};

int reverse_bits(int value, int length)
{
    int out = 0;
    for (int i = 0; i < length; ++i)
    {
        out = (out << 1) | (value & 1);
        value >>= 1;
    }
    return out;
}

int build_huffman(HuffmanTable& table, const std::uint8_t* lengths, int num_symbols, bool allow_incomplete_single)
{
    std::memset(table.fast, 0, sizeof(table.fast));
    std::memset(table.count, 0, sizeof(table.count));

    for (int i = 0; i < num_symbols; ++i)
    {
        if (lengths[i] > 15)
            return -1;
        ++table.count[lengths[i]];
    }

    const int non_zero = num_symbols - table.count[0];
    if (non_zero == 0)
        return 0;

    int left = 1;
    int max_len = 0;
    for (int len = 1; len <= 15; ++len)
    {
        left <<= 1;
        left -= table.count[len];
        if (left < 0)
            return -1;
        if (table.count[len] > 0)
            max_len = len;
    }
    if (left > 0 && !(allow_incomplete_single && non_zero == 1 && max_len == 1))
        return -1;

    int offsets[16]{};
    int next_code[16]{};
    int code = 0;
    for (int len = 1; len <= 15; ++len)
    {
        if (len > 1)
            code = (code + table.count[len - 1]) << 1;
        next_code[len] = code;
        if (len < 15)
            offsets[len + 1] = offsets[len] + table.count[len];
    }

    for (int sym = 0; sym < num_symbols; ++sym)
    {
        const int len = lengths[sym];
        if (len == 0)
            continue;
        table.symbols[offsets[len]++] = static_cast<std::uint16_t>(sym);
        const int canonical = next_code[len]++;
        if (len <= HuffmanTable::fast_bits)
        {
            const int rev = reverse_bits(canonical, len);
            const std::uint16_t entry = static_cast<std::uint16_t>((len << 12) | sym);
            const int step = 1 << len;
            for (int idx = rev; idx < HuffmanTable::fast_size; idx += step)
                table.fast[idx] = entry;
        }
    }
    return 0;
}

int decode_huffman(BitReader& reader, const HuffmanTable& table)
{
    if (reader.count < HuffmanTable::fast_bits)
        reader.refill();

    const std::uint16_t fast_entry = table.fast[reader.bits & HuffmanTable::fast_mask];
    const int fast_len = fast_entry >> 12;
    if (fast_len != 0 && fast_len <= reader.count)
    {
        reader.bits >>= fast_len;
        reader.count -= fast_len;
        return fast_entry & 0x0fff;
    }

    int code = 0;
    int first = 0;
    int index = 0;
    for (int len = 1; len <= 15; ++len)
    {
        code |= static_cast<int>(reader.read_bits(1));
        const int count = table.count[len];
        if (code - count < first)
            return table.symbols[index + (code - first)];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    throw std::runtime_error("Invalid deflate Huffman code");
}

void decode_block_codes(BitReader& reader, unsigned char* output, std::size_t output_size,
                        std::size_t& out_pos, const HuffmanTable& litlen_table, const HuffmanTable& dist_table)
{
    static constexpr std::uint16_t length_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static constexpr std::uint8_t length_extra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static constexpr std::uint16_t dist_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
    };
    static constexpr std::uint8_t dist_extra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };

    for (;;)
    {
        const int sym = decode_huffman(reader, litlen_table);
        if (sym < 256)
        {
            if (out_pos >= output_size)
                throw std::runtime_error("Deflate output overflow");
            output[out_pos++] = static_cast<unsigned char>(sym);
            continue;
        }
        if (sym == 256)
            return;

        const int len_idx = sym - 257;
        if (len_idx < 0 || len_idx >= 29)
            throw std::runtime_error("Invalid deflate length code");
        const std::size_t length = length_base[len_idx] + reader.read_bits(length_extra[len_idx]);

        const int dist_idx = decode_huffman(reader, dist_table);
        if (dist_idx < 0 || dist_idx >= 30)
            throw std::runtime_error("Invalid deflate distance code");
        const std::size_t distance = dist_base[dist_idx] + reader.read_bits(dist_extra[dist_idx]);

        if (distance == 0 || distance > out_pos || length > output_size - out_pos)
            throw std::runtime_error("Deflate back-reference out of bounds");

        if (distance >= length)
        {
            std::memcpy(output + out_pos, output + out_pos - distance, length);
        }
        else if (distance == 1)
        {
            std::memset(output + out_pos, output[out_pos - 1], length);
        }
        else
        {
            for (std::size_t i = 0; i < length; ++i)
                output[out_pos + i] = output[out_pos + i - distance];
        }
        out_pos += length;
    }
}

std::uint32_t compute_adler32(const unsigned char* data, std::size_t size)
{
    constexpr std::uint32_t mod_adler = 65521u;
    std::uint32_t s1 = 1u;
    std::uint32_t s2 = 0u;
    std::size_t i = 0;
    while (i < size)
    {
        const std::size_t chunk_end = (size - i > 5552u) ? (i + 5552u) : size;
        for (; i < chunk_end; ++i)
        {
            s1 += data[i];
            s2 += s1;
        }
        s1 %= mod_adler;
        s2 %= mod_adler;
    }
    return (s2 << 16) | s1;
}

bool inflate_zlib(const unsigned char* src, std::size_t src_size, unsigned char* dst, std::size_t dst_size)
{
    if (src_size < 6)
        return false;
    const unsigned cmf = src[0];
    const unsigned flg = src[1];
    if ((cmf & 0x0fu) != 8u || (cmf >> 4) > 7u || (((cmf << 8) | flg) % 31u) != 0u || (flg & 0x20u) != 0u)
        return false;

    BitReader reader{src + 2, src_size - 6, 0, 0, 0};
    std::size_t out_pos = 0;
    std::uint32_t is_last = 0;

    static const HuffmanTable fixed_litlen = []()
    {
        HuffmanTable t{};
        std::uint8_t lens[288];
        int i = 0;
        for (; i < 144; ++i) lens[i] = 8;
        for (; i < 256; ++i) lens[i] = 9;
        for (; i < 280; ++i) lens[i] = 7;
        for (; i < 288; ++i) lens[i] = 8;
        build_huffman(t, lens, 288, false);
        return t;
    }();
    static const HuffmanTable fixed_dist = []()
    {
        HuffmanTable t{};
        std::uint8_t lens[32];
        for (int i = 0; i < 32; ++i) lens[i] = 5;
        build_huffman(t, lens, 32, false);
        return t;
    }();

    do
    {
        is_last = reader.read_bits(1);
        const std::uint32_t block_type = reader.read_bits(2);
        if (block_type == 0)
        {
            reader.align_to_byte();
            if (reader.pos + 4 > reader.size)
                return false;
            const std::uint16_t len = static_cast<std::uint16_t>(reader.data[reader.pos] | (reader.data[reader.pos + 1] << 8));
            const std::uint16_t nlen = static_cast<std::uint16_t>(reader.data[reader.pos + 2] | (reader.data[reader.pos + 3] << 8));
            reader.pos += 4;
            if (static_cast<std::uint16_t>(~len) != nlen)
                return false;
            if (reader.pos + len > reader.size || len > dst_size - out_pos)
                return false;
            std::memcpy(dst + out_pos, reader.data + reader.pos, len);
            reader.pos += len;
            out_pos += len;
        }
        else if (block_type == 1)
        {
            decode_block_codes(reader, dst, dst_size, out_pos, fixed_litlen, fixed_dist);
        }
        else if (block_type == 2)
        {
            static constexpr std::uint8_t code_order[19] = {
                16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
            };
            const int num_litlen = static_cast<int>(reader.read_bits(5)) + 257;
            const int num_dist = static_cast<int>(reader.read_bits(5)) + 1;
            const int num_code = static_cast<int>(reader.read_bits(4)) + 4;
            if (num_litlen > 286 || num_dist > 30)
                return false;

            std::uint8_t code_lengths[19]{};
            for (int i = 0; i < num_code; ++i)
                code_lengths[code_order[i]] = static_cast<std::uint8_t>(reader.read_bits(3));

            HuffmanTable code_table{};
            if (build_huffman(code_table, code_lengths, 19, false) != 0)
                return false;

            std::uint8_t lengths[320]{};
            const int total = num_litlen + num_dist;
            for (int idx = 0; idx < total;)
            {
                const int sym = decode_huffman(reader, code_table);
                if (sym < 16)
                {
                    lengths[idx++] = static_cast<std::uint8_t>(sym);
                    continue;
                }
                std::uint8_t value = 0;
                int repeat = 0;
                if (sym == 16)
                {
                    if (idx == 0)
                        return false;
                    value = lengths[idx - 1];
                    repeat = static_cast<int>(reader.read_bits(2)) + 3;
                }
                else if (sym == 17)
                {
                    repeat = static_cast<int>(reader.read_bits(3)) + 3;
                }
                else if (sym == 18)
                {
                    repeat = static_cast<int>(reader.read_bits(7)) + 11;
                }
                else
                {
                    return false;
                }
                if (idx + repeat > total)
                    return false;
                while (repeat-- > 0)
                    lengths[idx++] = value;
            }
            if (lengths[256] == 0)
                return false;

            HuffmanTable litlen_table{};
            HuffmanTable dist_table{};
            if (build_huffman(litlen_table, lengths, num_litlen, true) != 0 ||
                build_huffman(dist_table, lengths + num_litlen, num_dist, true) != 0)
            {
                return false;
            }
            decode_block_codes(reader, dst, dst_size, out_pos, litlen_table, dist_table);
        }
        else
        {
            return false;
        }
    }
    while (!is_last);

    reader.align_to_byte();
    if (reader.pos != reader.size || out_pos != dst_size)
        return false;

    const unsigned char* trailer = src + src_size - 4;
    const std::uint32_t expected_adler = (static_cast<std::uint32_t>(trailer[0]) << 24) |
                                         (static_cast<std::uint32_t>(trailer[1]) << 16) |
                                         (static_cast<std::uint32_t>(trailer[2]) << 8) |
                                         static_cast<std::uint32_t>(trailer[3]);
    return compute_adler32(dst, dst_size) == expected_adler;
}
} // namespace
#endif

void ensure_runtime_bundle(bool sdl_only)
{
#ifdef _WIN32
    const auto module = GetModuleHandleW(nullptr);
    const auto resource = FindResourceW(module, MAKEINTRESOURCEW(102), MAKEINTRESOURCEW(10));
    if (!resource)
        throw RuntimeBundleError("Missing embedded support files");
    const auto loaded = LoadResource(module, resource);
    const auto* bytes = static_cast<const unsigned char*>(LockResource(loaded));
    const auto size = SizeofResource(module, resource);
#else
    const unsigned char* bytes = sgt_runtime_bundle_begin;
    const std::size_t size = static_cast<std::size_t>(sgt_runtime_bundle_end - sgt_runtime_bundle_begin);
#endif
    if (!bytes || size < 44 || std::memcmp(bytes, "SGTRUN02", 8))
        throw RuntimeBundleError("Invalid embedded runtime bundle");
    std::string identity;

    for (unsigned i = 8; i < 40; ++i)
    {
        identity += "0123456789abcdef"[bytes[i] >> 4];
        identity += "0123456789abcdef"[bytes[i] & 15];
    }

    const char* base = sgt::host::cache_utf8();
    if (!base)
        throw std::runtime_error("Cannot locate game folder");
    const auto root = std::filesystem::u8path(base), marker = root / "runtime/bundle.version";
    std::string installed;
    {
        std::ifstream f(marker);
        f >> installed;
    }

    std::size_t offset = 40;
    auto word = [&]()
    {
        if (offset > size || size - offset < 4)
            throw RuntimeBundleError("Truncated runtime bundle");
        unsigned n = 0;
        std::memcpy(&n, bytes + offset, 4);
        offset += 4;
        return n;
    };
    const unsigned count = word();
    if (!count || count > 10000)
        throw RuntimeBundleError("Invalid runtime file count");

    unsigned restored = 0;
    bool announced = false;

    for (unsigned i = 0; i < count; ++i)
    {
        const auto name_size = word(), raw_size = word(), compressed_size = word();
        if (!name_size || name_size > 1024 || raw_size > 512 * 1024 * 1024 || offset > size ||
            name_size > size - offset)
            throw RuntimeBundleError("Invalid embedded runtime entry");
        const std::string name(reinterpret_cast<const char*>(bytes + offset), name_size);
        offset += name_size;
        const auto relative = std::filesystem::u8path(name);
        if (relative.is_absolute() || relative.has_root_name())
            throw RuntimeBundleError("Invalid runtime path");
        for (const auto& part : relative)
            if (part == "..")
                throw RuntimeBundleError("Invalid runtime path traversal");
        if (compressed_size > size - offset || (raw_size == 0) != (compressed_size == 0))
            throw RuntimeBundleError("Invalid embedded file size for " + name);
        if (sdl_only && name != "SDL3.dll")
        {
            offset += compressed_size;
            continue;
        }
        const auto destination = root / relative;
        std::error_code error;
        const auto actual = std::filesystem::file_size(destination, error);
        if (sdl_only || installed != identity || error || actual != raw_size)
        {
            if (!sdl_only && !announced)
            {
                announced = true;
                std::puts("Preparing bundled support files in cache...");
                std::fflush(stdout);
            }
            std::vector<unsigned char> output(raw_size);
            if (raw_size)
            {
#ifdef _WIN32
                bool valid;
                try
                {
                    valid = inflate_zlib(bytes + offset, compressed_size, output.data(), output.size());
                }
                catch (const std::runtime_error& error)
                {
                    throw RuntimeBundleError("Cannot unpack " + name + " (" + error.what() + ")");
                }
#else
                uLongf dest_len = static_cast<uLongf>(raw_size);
                const int result = uncompress(output.data(), &dest_len, bytes + offset, compressed_size);
                if (result == Z_MEM_ERROR)
                    throw std::bad_alloc();
                const bool valid = result == Z_OK && dest_len == raw_size;
#endif
                if (!valid)
                    throw RuntimeBundleError("Cannot unpack " + name + " (invalid data or checksum)");
            }
            // A new bundle often changes only scripts or shaders. Preserve
            // identical DLLs rather than reopening potentially loaded files.
            if (!error && actual == raw_size)
            {
                std::ifstream current(destination, std::ios::binary);
                std::vector<unsigned char> existing(raw_size);
                if (current.read(reinterpret_cast<char*>(existing.data()), existing.size()) &&
                    existing == output)
                {
                    offset += compressed_size;
                    continue;
                }
            }

            // If a later entry fails, the previous executable must not reuse a partially updated cache.
            if (!restored && !installed.empty())
                std::filesystem::remove(marker);
            std::filesystem::create_directories(destination.parent_path());
            std::ofstream file(destination, std::ios::binary | std::ios::trunc);
            if (!file.write(reinterpret_cast<const char*>(output.data()), output.size()))
                throw std::runtime_error("Cannot install support file: " + name +
                                         "; game folder must be writable");
            file.close();
            if (!file)
                throw std::runtime_error("Cannot finish support file: " + name);
            ++restored;
        }
        offset += compressed_size;
    }
    if (offset != size)
        throw RuntimeBundleError("Trailing runtime bundle data");
    if (!sdl_only && (restored || installed != identity))
    {
        std::filesystem::create_directories(marker.parent_path());
        std::ofstream f(marker);
        if (!(f << identity << '\n'))
            throw std::runtime_error("Cannot record installed runtime version");
        std::printf("Bundled support ready: %u files restored.\n", restored);
    }
}
} // namespace sgt::host
