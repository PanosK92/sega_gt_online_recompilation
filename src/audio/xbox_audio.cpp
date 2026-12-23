#include "audio/xbox_audio.h"
#include "xbox/memory.h"
#include "xbox/dispatch.h"
#include "xbox/runtime.h"
#include <ostream>
#include <stdexcept>
#include <string>
#include <algorithm>
#include <array>
#include <cmath>
#include <utility>

namespace
{
// The Xbox pitch register covers 48 kHz * 2^(-32767/4096) through nearly
// 192 kHz. A 12 kHz SDL reference keeps the entire range inside its 0.01..100 ratio.
constexpr int mix_reference_hz = 12000;
// Two PAL vblanks of queued audio.
constexpr int max_queued_frames = 1920;
constexpr int64_t mix_delay_100ns = 60000;

// GetVoiceData passes four separate stack locals to the I3DL2 calculator.
std::array<uint32_t, 4> environmental_voice_words(Cpu& cpu, float distance, float rolloff, float reference, uint32_t source)
{
    const auto gains = sgt::host::xbox_i3dl2_voice(
        distance, rolloff, reference,
        int32_t(cpu.rd32(source + 4)), int32_t(cpu.rd32(source + 8)), int32_t(cpu.rd32(source + 12)),
        cpu.rdf32(source + 0x14), int32_t(cpu.rd32(source + 0x18)), cpu.rdf32(source + 0x1c),
        int32_t(cpu.rd32(source + 0x20)), cpu.rdf32(source + 0x24));
    return {uint32_t(gains.direct), uint32_t(gains.reverb), gains.direct_filter, gains.reverb_filter};
}

// Listener and emitter state used by the SDL spatial mixer. The SDK stores
// changes separately from the mask of derived values it has already computed.
bool calculate_spatial_position(Cpu& cpu, uint32_t listener, uint32_t emitter)
{
    using namespace sgt::host;
    if (!emitter || (cpu.rd32(cpu.fs_base + 0x58) && !cpu.rd32(0x240644)) ||
        cpu.rd32(0x240ccc) != 0x226284 || cpu.rd32(0x240cd0) != 0x2262cd ||
        cpu.rd32(0x240cd4) != 0x226430 || cpu.rd32(0x240cd8) != 0x2264c6) return false;
    const auto vector = [&](uint32_t address) {
        std::array<float, 3> result;
        std::memcpy(result.data(), cpu.host(address), sizeof(result));
        return result;
    };
    auto dirty = cpu.rd32(listener) | cpu.rd32(emitter);
    auto valid = cpu.rd32(listener + 4) | cpu.rd32(emitter + 4);
    const auto set_vector = [&](uint32_t address, uint32_t bit, const std::array<float, 3>& v) {
        if (std::memcmp(cpu.host(address), v.data(), sizeof(v)))
        {
            std::memcpy(cpu.host(address), v.data(), sizeof(v));
            dirty |= bit;
        }
    };
    const auto set_float = [&](uint32_t address, uint32_t bit, float value) {
        if (cpu.rdf32(address) != value)
        {
            std::memcpy(cpu.host(address), &value, sizeof(value));
            dirty |= bit;
        }
    };
    if ((dirty & 4) || !(valid & 0x40))
    {
        set_vector(listener + 0x44, 0x40, xbox_listener_right(vector(listener + 0x20), vector(listener + 0x2c)));
        valid |= 0x40;
    }
    const auto mode = cpu.rd32(emitter + 0x40);
    if (dirty & 0x400000) dirty = mode == 2 ? 0x400000 : dirty | 0x7ff0000;
    if (mode != 2)
    {
        if ((dirty & 0x410001) || (valid & 0x18000000) != 0x18000000)
        {
            const auto position = xbox_sound_position(mode, vector(listener + 8), vector(emitter + 8));
            set_vector(emitter + 0x5c, 0x08000000, position.direction);
            set_float(emitter + 0x68, 0x10000000, position.distance);
            valid |= 0x18000000;
        }
        const SoundRelativePosition position{vector(emitter + 0x5c), cpu.rdf32(emitter + 0x68)};
        if ((dirty & 0x18400044) || !(valid & 0x20000000))
        {
            const auto angles = xbox_sound_angles(mode, vector(listener + 0x20), vector(listener + 0x2c),
                                                  vector(listener + 0x44), position);
            if (angles.azimuth != cpu.rdf32(emitter + 0x74) || angles.elevation != cpu.rdf32(emitter + 0x78))
            {
                std::memcpy(cpu.host(emitter + 0x74), &angles.azimuth, sizeof(float));
                std::memcpy(cpu.host(emitter + 0x78), &angles.elevation, sizeof(float));
                dirty |= 0x20000000;
            }
            valid |= 0x20000000;
        }
        if ((dirty & 0x8080000) || !(valid & 0x40000000))
        {
            set_float(emitter + 0x70, 0x40000000, xbox_sound_cone_angle(vector(emitter + 0x28), position.direction));
            valid |= 0x40000000;
        }
        if ((dirty & 0x8420002) || !(valid & 0x80000000))
        {
            set_float(emitter + 0x6c, 0x80000000, xbox_radial_velocity(mode, vector(listener + 0x14),
                                                                       vector(emitter + 0x14), position.direction));
            valid |= 0x80000000;
        }
    }
    if (dirty & 0x7f) cpu.wr32(listener, dirty & 0x7f);
    if (valid & 0x7f) cpu.wr32(listener + 4, valid & 0x7f);
    if (dirty & 0xffff0000) cpu.wr32(emitter, dirty & 0xffff0000);
    if (valid & 0xffff0000) cpu.wr32(emitter + 4, valid & 0xffff0000);
    return true;
}

struct GuestFloatTable
{
    Cpu& cpu;
    uint32_t address, count;
    bool empty() const { return !address || !count; }
    size_t size() const { return count; }
    float operator[](size_t index) const { return cpu.rdf32(address + uint32_t(index) * 4); }
};

// 0x223b2e publishes fourteen MCPX voice words. Keep each dirty group
// independent so an unrelated listener update preserves the other words.
bool spatial_voice_words(Cpu& cpu, uint32_t listener, uint32_t emitter, uint32_t room,
                         uint32_t source, std::array<uint32_t, 14>& words, bool& environment)
{
    using namespace sgt::host;
    // Other callback tables and outermost kernel FPU saves run through the SDK.
    if ((cpu.rd32(cpu.fs_base + 0x58) && !cpu.rd32(0x240644)) ||
        cpu.rd32(0x240cdc) != 0x226511 || cpu.rd32(0x240ce0) != 0x226622 ||
        cpu.rd32(0x240ce4) != 0x2266b2 || cpu.rd32(0x240ce8) != 0x226781 ||
        cpu.rd32(0x240cec) != 0x226823) return false;

    uint32_t dirty = cpu.rd32(listener) | cpu.rd32(emitter);
    if (dirty & 0x400000) dirty |= 0xffff0000;
    const bool directional = cpu.rd32(emitter + 0x40) != 2;
    const auto options = cpu.rd32(emitter + 0x58);
    const float distance = cpu.rdf32(emitter + 0x68);
    const float scale = cpu.rdf32(listener + 0x38) * cpu.rdf32(emitter + 0x44);
    const SoundSpatialAngles angles = directional ?
        SoundSpatialAngles{cpu.rdf32(emitter + 0x74), cpu.rdf32(emitter + 0x78)} : SoundSpatialAngles{};
    if (!std::isfinite(angles.azimuth) || !std::isfinite(angles.elevation) ||
        std::abs(angles.azimuth) > 180.f || std::abs(angles.elevation) > 90.f) return false;
    const auto set = [&](unsigned index, uint32_t mask, uint32_t value) {
        if (words[index] != value) { words[0] |= mask; words[index] = value; }
    };
    if (dirty & 0x15200010)
    {
        const GuestFloatTable curve{cpu, cpu.rd32(emitter + 0x50), cpu.rd32(emitter + 0x54)};
        set(1, 1, directional ? xbox_sound_distance(cpu.rdf32(listener + 0x3c) * cpu.rdf32(emitter + 0x48),
            cpu.rdf32(emitter + 0x38), cpu.rdf32(emitter + 0x3c), distance, (options & 4) != 0, curve) : 0);
    }
    if (dirty & 0x40140000)
        set(2, 2, directional ? xbox_sound_cone(cpu.rd32(emitter + 0x20), cpu.rd32(emitter + 0x24),
            int32_t(cpu.rd32(emitter + 0x34)), cpu.rdf32(emitter + 0x70)) : 0);
    if (dirty & 0x34800008)
    {
        const auto pair = directional ? xbox_sound_front_rear(scale, distance, angles, (options & 1) != 0)
                                      : std::array<int, 2>{};
        set(3, 4, pair[0]);
        set(4, 4, pair[1]);
    }
    if (dirty & 0x24000000)
    {
        // Retail center and side gain curves used by the installed 0x226781 callback.
        struct { GuestFloatTable center_side, center; } tables{{cpu, 0x22deb0, 45}, {cpu, 0x22df68, 45}};
        const auto pair = directional && (options & 2) ? xbox_sound_center(angles, true, tables)
                                                       : std::array<int, 2>{};
        set(5, 8, pair[0]);
        set(6, 8, pair[1]);
    }
    if (dirty & 0x82800028)
        set(9, 0x20, directional ? xbox_doppler_pitch(scale, cpu.rdf32(listener + 0x40) * cpu.rdf32(emitter + 0x4c),
                                                       cpu.rdf32(emitter + 0x6c)) : 0);
    if ((dirty & 0x20000000) && (angles.azimuth != xbox_float_bits(words[10]) ||
                                 angles.elevation != xbox_float_bits(words[11])))
    {
        words[0] |= 0x40;
        std::memcpy(&words[10], &angles.azimuth, sizeof(float));
        std::memcpy(&words[11], &angles.elevation, sizeof(float));
    }
    if (room && source && ((dirty & 0x14000000) || ((cpu.rd32(room) | cpu.rd32(source)) & 0x7f0804)))
    {
        const auto gains = directional ? environmental_voice_words(cpu, distance, cpu.rdf32(room + 12),
                                                                    cpu.rdf32(room + 0x30), source)
                                       : std::array<uint32_t, 4>{};
        set(7, 0x10, gains[0]);
        set(8, 0x10, gains[1]);
        set(12, 0x80, gains[2]);
        set(13, 0x80, options & 2 ? gains[2] : gains[3]);
        environment = directional;
    }
    return true;
}

std::vector<uint8_t> decode_xbox_adpcm(Cpu& cpu, uint32_t source, uint32_t size, unsigned channels)
{
    constexpr int adjust[] = {-1, -1, -1, -1, 2, 4, 6, 8};
    const auto block_size = 36 * channels;
    if (size % block_size) cpu.stop(cpu.eip, "Partial Xbox ADPCM block");
    std::vector<uint8_t> pcm(size_t(size / block_size) * 64 * channels * 2);
    size_t output = 0;
    for (uint32_t base = 0; base < size; base += block_size)
    {
        for (unsigned channel = 0; channel < channels; ++channel)
        {
            const auto header = source + base + channel * 4;
            int predictor = int16_t(cpu.rd16(header));
            int index = std::clamp(int(cpu.rd8(header + 2)), 0, 88);
            for (unsigned frame = 0; frame < 64; ++frame)
            {
                if (frame)
                {
                    const auto n = frame - 1;
                    const auto byte = cpu.rd8(header + 4 * channels * (1 + n / 8) + (n % 8) / 2);
                    const auto code = (byte >> (4 * (n & 1))) & 15;
                    const int step = cpu.rd16(0x22ddf0 + index * 2); // Retail DirectSound IMA table.
                    const int delta = (step >> 3) + ((code & 1) ? step >> 2 : 0) +
                        ((code & 2) ? step >> 1 : 0) + ((code & 4) ? step : 0);
                    predictor = std::clamp(predictor + (code & 8 ? -delta : delta), -32768, 32767);
                    index = std::clamp(index + adjust[code & 7], 0, 88);
                }
                const int16_t sample = int16_t(predictor);
                std::memcpy(pcm.data() + output + (frame * channels + channel) * 2, &sample, 2);
            }
        }
        output += 64 * channels * 2;
    }
    return pcm;
}
}

XboxAudio::~XboxAudio()
{
    if (mix_thread.joinable())
    {
        mix_state.wait(mix_pending, std::memory_order_acquire);
        mix_state.store(mix_exit, std::memory_order_release);
        mix_state.notify_all();
        mix_thread.join();
    }
    if (mix_output) SDL_DestroyAudioStream(mix_output);
    packet_streams.clear();
    voices.clear();
    if (device) SDL_CloseAudioDevice(device);
}

uint32_t XboxAudio::download_effects(Cpu& cpu, std::ostream& log)
{
    const auto src = cpu.rd32(cpu.r[4] + 4), size = cpu.rd32(cpu.r[4] + 8);
    if (src != 0x426b98 || size != 0x5ab4)
        return cpu.stop(cpu.eip, "Unknown DirectSound effects image");
    const auto image = memory.allocate_pool(cpu, size + 8);
    if (!image) throw std::runtime_error("Cannot allocate DirectSound effect memory");
    std::memcpy(cpu.host(image), cpu.host(src), size);
    const auto descriptor = 0x818ull + 4ull * (uint64_t(cpu.rd32(image + 0x804)) + cpu.rd32(image + 0x80c));
    if (descriptor + 8 > size) return cpu.stop(cpu.eip, "DirectSound effects descriptor bounds");
    const auto table = image + uint32_t(descriptor), count = cpu.rd32(table);
    if (count != 16 || descriptor + 8 + 40ull * count > size)
        return cpu.stop(cpu.eip, "DirectSound effects table bounds");
    const auto keys = table + 8 + 32 * count, master = image + size;
    // 0x22c2a3 shifts the 64-bit effects register once per output byte.
    const auto advance = [](uint64_t value) {
        const uint64_t feedback = value ^ (value >> 2) ^ (value >> 3) ^ (value >> 63);
        return (value >> 1) | (feedback << 63);
    };
    uint64_t seed = 0x7fa49bca49de12baull;
    for (unsigned step = 0; step < 81; ++step) seed = advance(seed);
    cpu.wr64(master, seed);
    uint64_t state;
    const auto decode = [&](uint64_t key, uint32_t address, uint32_t bytes) {
        // The effects loader uses the in-place, separate-key mode of 0x22c349.
        state = advance(seed);
        auto* data = cpu.host(address);
        for (uint32_t i = 0; i < bytes; ++i)
        {
            const unsigned shift = 8 * (i & 7);
            const auto factor = uint8_t(seed >> shift);
            const auto product = uint8_t(uint8_t(key >> shift) * factor);
            state = advance(state);
            data[i] = uint8_t(data[i] - product) ^ factor ^ uint8_t(state);
        }
    };
    decode(seed, keys, 8 * count);
    uint32_t program = image + 0x818;
    for (unsigned i = 0; i < count; ++i)
    {
        const auto bytes = cpu.rd32(table + 12 + 32 * i);
        if (!bytes || bytes > table - program) return cpu.stop(cpu.eip, "DirectSound program bounds");
        decode(cpu.rd64(keys + 8 * i), program, bytes);
        program += bytes;
    }
    cpu.wr64(0x240d70, state);
    const auto hash = sha256({cpu.host(image), cpu.host(image) + size});
    if (hash != "660be3e3a04a0b6e71ad62234e2df0c174a7065a616c10db634ed88f6d335fd0")
        throw std::runtime_error("Decoded Xbox effects image differs from the original: " + hash);
    log << "DirectSound decoded all 16 effects programs. Image SHA-256 " << hash << ".\n" << std::flush;
    if (effect_image) return cpu.stop(cpu.eip, "Replacing an active DirectSound effects image");
    const auto scratch_bytes = cpu.rd32(table + 4);
    const auto live = memory.allocate_pool(cpu, size);
    const auto scratch = memory.allocate_pool(cpu, scratch_bytes);
    uint32_t y_bytes = 0;
    for (unsigned i = 0; i < count; ++i)
    {
        const auto map = table + 8 + 32 * i;
        y_bytes = (std::max)(y_bytes, cpu.rd32(map + 16) + cpu.rd32(map + 20));
    }
    const auto y = memory.allocate_pool(cpu, y_bytes);
    if (!live || !scratch || !y) throw std::runtime_error("Cannot allocate DirectSound effects storage");
    std::memcpy(cpu.host(live), cpu.host(image), size);
    // Each entry of DSEFFECTIMAGEDESC contains four address/size pairs:
    // program, live X state, Y memory and delay scratch. Preserve aliasing.
    for (unsigned i = 0; i < count; ++i)
    {
        const auto map = table + 8 + 32 * i;
        cpu.wr32(map, image + cpu.rd32(map));
        cpu.wr32(map + 8, live + cpu.rd32(map + 8));
        cpu.wr32(map + 16, y + cpu.rd32(map + 16));
        cpu.wr32(map + 24, scratch + cpu.rd32(map + 24) - 0xc000);
    }
    effect_image = image;
    live_image = live;
    effect_table = table;
    state_begin = 0x818 + 4 * cpu.rd32(image + 0x804);
    state_end = uint32_t(descriptor);
    const auto output = cpu.rd32(cpu.r[4] + 12);
    if (output) cpu.wr32(output, table);
    log << "Installed DirectSound effect state and " << scratch_bytes << " bytes of delay scratch.\n";
    cpu.r[0] = 0;
    const auto caller = cpu.pop32();
    cpu.r[4] += 12;
    return caller;
}

uint32_t XboxAudio::effect_data(Cpu& cpu, std::ostream& log)
{
    if (!effect_image) return cpu.stop(cpu.eip, "DirectSound effect access before download");
    const auto sp = cpu.r[4], first = cpu.rd32(sp + 4), second = cpu.rd32(sp + 8);
    uint32_t args, result = 0;
    if (cpu.eip == 0x226c57)
    {
        args = 8;
        const auto start = second ? first : dirty_begin;
        const auto end = second ? uint64_t(first) + second : dirty_end;
        if (start < end)
        {
            if (start < state_begin || end > state_end) return cpu.stop(cpu.eip, "DirectSound effect commit range");
            std::memcpy(cpu.host(live_image + start), cpu.host(effect_image + start), size_t(end - start));
        }
        const auto listener = effect_table + 8 + 32 * 10;
        const auto address = cpu.rd32(listener + 8), bytes = cpu.rd32(listener + 12);
        if (!reported_listener && start == address - live_image + 0x10 && end == address - live_image + 0x220)
        {
            log << "DirectSound first listener state SHA-256 "
                << sha256({cpu.host(address), cpu.host(address) + bytes}) << "\n" << std::flush;
            reported_listener = true;
        }
        dirty_begin = UINT32_MAX;
        dirty_end = 0;
    }
    else
    {
        const bool write = cpu.eip == 0x226dc1;
        args = write ? 20 : 16;
        if (first >= cpu.rd32(effect_table)) result = 0x88780032;
        else
        {
            const auto entry = effect_table + 8 + 32 * first;
            const auto data = cpu.rd32(sp + 12), bytes = cpu.rd32(sp + 16);
            const auto live = cpu.rd32(entry + 8) + second, offset = live - live_image;
            if (uint64_t(second) + bytes > cpu.rd32(entry + 12))
                return cpu.stop(cpu.eip, "DirectSound effect state range");
            if (!write) std::memmove(cpu.host(data), cpu.host(live), bytes);
            else
            {
                std::memmove(cpu.host(effect_image + offset), cpu.host(data), bytes);
                if (cpu.rd32(sp + 20) & 1)
                {
                    dirty_begin = (std::min)(dirty_begin, offset);
                    dirty_end = (std::max)(dirty_end, offset + bytes);
                }
                else std::memmove(cpu.host(live), cpu.host(effect_image + offset), bytes);
            }
        }
    }
    cpu.r[0] = result;
    const auto caller = cpu.pop32();
    cpu.r[4] += args;
    return caller;
}

std::array<uint16_t, 8> XboxAudio::voice_attenuation(Cpu& cpu, uint32_t client, int* pitch) const
{
    // The host mixer consumes one hardware voice, so the eight 12-bit
    // attenuations can be used directly before the SDK packs its three words.
    if (cpu.rd8(client + 0x64) != 1) cpu.stop(cpu.eip, "Xbox mixer voice group count");
    const auto settings = cpu.rd32(client + 0x70);
    const auto flags = cpu.rd32(settings + 8), spatial = cpu.rd32(settings + 0xb8);
    const auto volume = [](uint32_t n) { return std::clamp(int32_t(n), -10000, 0); };
    std::array<int, 11> spatial_gain{};
    if (spatial && (flags & 0x1000000))
    {
        const auto base = volume(cpu.rd32(spatial + 8) + cpu.rd32(spatial + 4));
        const auto common = cpu.rd32(spatial + 0x1c) + base;
        spatial_gain.fill(base);
        spatial_gain[2] = volume(common + cpu.rd32(spatial + 0x18) + cpu.rd32(spatial + 0xc));
        spatial_gain[6] = spatial_gain[7] = volume(common + cpu.rd32(spatial + 0x14) + cpu.rd32(spatial + 0xc));
        spatial_gain[8] = spatial_gain[9] = volume(common + cpu.rd32(spatial + 0x10));
        spatial_gain[10] = volume(cpu.rd32(spatial + 0x20) + base);
    }
    std::array<uint16_t, 8> gain;
    gain.fill(0xfff);
    const auto bins = (std::min)(8u, cpu.rd32(settings + 0x24));
    const auto master = cpu.rd32(settings + 0x1c);
    for (unsigned i = 0; i < bins; ++i)
    {
        const unsigned bin = cpu.rd8(settings + 0x28 + i);
        const uint32_t attenuation = 0u - master - cpu.rd32(settings + 0x30 + bin * 4)
            - spatial_gain[bin < spatial_gain.size() ? bin : 0];
        gain[i] = uint16_t((std::min)(0xfffu, (attenuation << 6) / 100));
    }
    if (pitch)
    {
        uint32_t value = 0;
        if (!(flags & 0x182000))
        {
            value = cpu.rd32(settings + 0x18);
            if (spatial && (flags & 0x1000000)) value += cpu.rd32(spatial + 0x24);
            const auto output = cpu.rd32(settings + 0xb0);
            if (const auto parent = output ? cpu.rd32(output + 0x20) : 0)
            {
                const auto params = cpu.rd32(parent + 0x80);
                value += cpu.rd32(params + 0x18);
                if (const auto result = cpu.rd32(params + 0xb8)) value += cpu.rd32(result + 0x24);
            }
        }
        *pitch = std::clamp(int32_t(value), -0x7fff, 0x1fff);
    }
    if (!check_voice_registers) return gain;

    // Compare the native values with the original SDK register image when requested.
    Cpu call = cpu;
    call.r[1] = client;
    call.r[4] -= 36;
    const auto registers = call.r[4];
    call.push32(registers);
    constexpr uint32_t done = 0xffffffd0;
    call.push32(done);
    call.eip = 0x22925c;
    while (call.eip != done) call.eip = run_page(pages, call);
    if (call.r[4] != registers) throw std::runtime_error("Xbox volume packer stack mismatch");
    std::array<uint16_t, 8> q{};
    for (unsigned i = 0; i < 3; ++i)
    {
        const auto word = call.rd32(registers + i * 12);
        q[2*i] = (word >> 4) & 0xfff;
        q[2*i + 1] = word >> 20;
        q[6] |= uint16_t((word & 15) << (4*i));
        q[7] |= uint16_t(((word >> 16) & 15) << (4*i));
    }
    if (pitch)
    {
        call.r[1] = client;
        call.push32(registers);
        call.push32(done);
        call.eip = 0x2294b0;
        while (call.eip != done) call.eip = run_page(pages, call);
        if (call.r[4] != registers) throw std::runtime_error("Xbox pitch packer stack mismatch");
        if (*pitch != int16_t(call.rd32(registers) >> 16)) cpu.stop(cpu.eip, "Native Xbox voice pitch mismatch");
    }
    if (gain != q) cpu.stop(cpu.eip, "Native Xbox voice attenuation mismatch");
    return gain;
}

// MCPX advances the amplitude envelope once per 32 output samples at 48 kHz.
float XboxAudio::Voice::advance_envelope(double output_frames)
{
    if (!attack_frames && !release_frames) return envelope_level;
    const double block = std::floor(envelope_frame / 32) * 32;
    if (release_frames)
    {
        if (block >= release_frames)
        {
            playing = false;
            envelope_level = 0;
            release_frames = 0;
        }
        else envelope_level = release_level * float(std::pow(0.001, block / release_frames));
    }
    else
    {
        envelope_level = float(std::floor(255 * (std::min)(1.0, block / attack_frames)) / 255);
        if (block >= attack_frames) attack_frames = 0;
    }
    envelope_frame += output_frames;
    return envelope_level;
}

uint32_t XboxAudio::Voice::position_bytes() const
{
    const auto decoded = offset - play_start;
    return uint32_t(adpcm ? decoded / (128u * channels) * (36u * channels) : decoded);
}

const uint8_t* XboxAudio::Voice::take_source(size_t bytes)
{
    const auto* data = samples.data() + offset;
    offset += bytes;
    if (offset == end)
    {
        playing = loop;
        offset = loop ? loop_start : play_start;
    }
    return data;
}

size_t XboxAudio::Voice::read_source(uint8_t* out, size_t wanted)
{
    size_t used = 0;
    while (playing && used < wanted)
    {
        const auto bytes = (std::min)(end - offset, wanted - used);
        std::memcpy(out + used, take_source(bytes), bytes);
        used += bytes;
    }
    return used;
}

namespace
{
// Standard ITU-R BS.775 stereo downmix for Xbox's 6 speaker mixbins
// (FL, FR, FC, LFE, BL, BR). SDL3's built-in 5.1->2.0 matrix scales FL/FR to
// 0.295 (-10.6 dB) and FC to 0.208 (-13.6 dB), making race audio far too quiet.
constexpr std::array<std::array<float, 2>, 6> speaker_stereo_weights
{{
    {1.0f, 0.0f},
    {0.0f, 1.0f},
    {0.70710678f, 0.70710678f},
    {0.5f, 0.5f},
    {0.70710678f, 0.0f},
    {0.0f, 0.70710678f},
}};

float bin_gain(unsigned attenuation, unsigned headroom)
{
    return attenuation == 0xfff ? 0.f :
        std::ldexp(std::pow(10.f, -float(attenuation) / 1280.f), -int(headroom));
}

int q23(float sample)
{
    return int(std::clamp(sample, -1.f, 8388607.f / 8388608.f) * 8388608.f);
}

bool read_submix_bins(const Cpu& cpu, uint32_t settings, bool spatial, uint8_t& count,
                      std::array<uint8_t, 8>& bins, std::ostream& log)
{
    const unsigned slots = cpu.rd32(settings + 0x24);
    if (spatial)
    {
        constexpr uint8_t spatial_bins[]{6, 8, 7, 9, 10};
        if (slots == 5 && !std::memcmp(cpu.host(settings + 0x28), spatial_bins, 5))
        {
            count = 5;
            std::copy_n(spatial_bins, 5, bins.begin());
            return true;
        }
    }
    else if (slots >= 1 && slots <= 8)
    {
        std::array<uint8_t, 8> read{};
        for (unsigned i = 0; i < slots; ++i)
            read[i] = cpu.rd8(settings + 0x28 + i);
        const bool effect_pair = slots == 2 && read[0] >= 11 && read[0] <= 15 && read[1] == 26;
        const bool direct_speakers = slots <= 6 &&
            std::all_of(read.begin(), read.begin() + slots, [](uint8_t bin) { return bin < 6; });
        if (effect_pair || direct_speakers)
        {
            count = uint8_t(slots);
            bins = read;
            return true;
        }
    }
    log << "Unsupported DirectSound mix-in output bins: spatial=" << spatial << ", slots=" << slots << ", bins";
    for (unsigned i = 0; i < (std::min)(8u, slots); ++i)
        log << ' ' << unsigned(cpu.rd8(settings + 0x28 + i));
    log << '\n' << std::flush;
    return false;
}
}

void SDLCALL XboxAudio::supply(void* user, SDL_AudioStream* stream, int additional, int)
{
    auto& voice = *static_cast<Voice*>(user);
    if (voice.paused) return;
    if (voice.parent && stream != voice.mix_stream) return;
    std::array<uint8_t, 4096> block;
    while (voice.playing && !voice.paused && additional > 0)
    {
        size_t used = 0;
        const auto want = (std::min)(block.size(), size_t(additional));
        const uint8_t* data = block.data();
        if (!voice.speaker_output)
        {
            if (want <= voice.end - voice.offset || !voice.loop)
            {
                used = (std::min)(want, voice.end - voice.offset);
                data = voice.take_source(used);
            }
            else used = voice.read_source(block.data(), want);
        }
        else
        {
            while (voice.playing && !voice.paused && used < want)
            {
                std::array<float, 2> output{};
                if (used + sizeof(output) > block.size()) break;
                std::array<int16_t, 2> source{};
                const size_t frame_bytes = voice.channels * 2;
                voice.read_source(reinterpret_cast<uint8_t*>(source.data()), frame_bytes);
                float stall = 1.f;
                if (voice.pcm_source)
                {
                    if (voice.pcm_fresh_bytes >= frame_bytes)
                    {
                        voice.pcm_fresh_bytes -= frame_bytes;
                        if (voice.pcm_stall_gain < 1.f)
                            voice.pcm_stall_gain = (std::min)(1.f, voice.pcm_stall_gain + (1.f / 256.f));
                    }
                    else
                    {
                        voice.pcm_fresh_bytes = 0;
                        if (voice.pcm_stall_gain > 0.f)
                            voice.pcm_stall_gain = (std::max)(0.f, voice.pcm_stall_gain - (1.f / 256.f));
                    }
                    stall = voice.pcm_stall_gain;
                }
                const float envelope = voice.advance_envelope(voice.output_frames_per_source) * stall;
                for (unsigned ch = 0; ch < 2; ++ch)
                {
                    const float sample = (source[voice.channels == 1 ? 0 : ch] / 32768.f) * voice.speaker_gain[ch] * envelope;
                    const auto& w = speaker_stereo_weights[voice.speakers[ch]];
                    output[0] += sample * w[0];
                    output[1] += sample * w[1];
                }
                output[0] = std::clamp(output[0], -1.f, 1.f);
                output[1] = std::clamp(output[1], -1.f, 1.f);
                std::memcpy(block.data() + used, output.data(), sizeof(output));
                used += sizeof(output);
            }
        }
        if (!used) break;
        if (!SDL_PutAudioStreamData(stream, data, int(used))) { voice.playing = false; return; }
        if (!voice.playing && voice.parent && stream == voice.mix_stream)
            SDL_FlushAudioStream(stream);
        additional -= int(used);
    }
}

void XboxAudio::update_submix(Cpu& cpu, uint32_t client, Submix& mix, std::ostream& log)
{
    const auto settings = cpu.rd32(client + 0x70);
    if (mix.spatial)
    {
        const auto emitter = cpu.rd32(settings + 0xb4), result = cpu.rd32(settings + 0xb8);
        const auto listener = cpu.rd32(cpu.rd32(client + 8) + 12);
        if (!mix.filter.enabled || cpu.rd32(emitter) || cpu.rd32(emitter + 0x7c) ||
            cpu.rd32(listener + 0x30) || cpu.rd32(result))
        {
            Cpu calc = cpu;
            calc.r[6] = client;
            calc.eip = 0x22a451;
            for (unsigned steps = 0; calc.eip != 0x22a493; ++steps)
            {
                if (steps == 100000) cpu.stop(calc.eip, "DirectSound spatial calculation did not return");
                if (calc.eip == 0x224f91 && calc.rd32(calc.r[4]) == 0x22a469)
                {
                    std::array<uint8_t, 80> before_listener;
                    std::array<uint8_t, 124> before_emitter;
                    auto* listener_data = calc.host(listener + 0x30);
                    auto* emitter_data = calc.host(emitter);
                    if (check_voice_registers)
                    {
                        std::memcpy(before_listener.data(), listener_data, before_listener.size());
                        std::memcpy(before_emitter.data(), emitter_data, before_emitter.size());
                    }
                    if (calculate_spatial_position(calc, listener + 0x30, emitter))
                    {
                        if (check_voice_registers)
                        {
                            // Restore the original inputs, leaving the native outputs in the arrays.
                            std::swap_ranges(before_listener.begin(), before_listener.end(), listener_data);
                            std::swap_ranges(before_emitter.begin(), before_emitter.end(), emitter_data);
                            Cpu reference = calc;
                            do { reference.eip = run_page(pages, reference); } while (reference.eip != 0x22a469);
                            if (std::memcmp(before_listener.data(), listener_data, before_listener.size()) ||
                                std::memcmp(before_emitter.data(), emitter_data, before_emitter.size()))
                                cpu.stop(calc.eip, "Native spatial position differs from the Xbox listener or emitter");
                            if (!verified_spatial_position)
                            {
                                verified_spatial_position = true;
                                log << "Native spatial position matched Xbox listener and emitter state.\n" << std::flush;
                            }
                        }
                        calc.eip = calc.pop32();
                        calc.r[4] += 8;
                        continue;
                    }
                }
                if (calc.eip == 0x223b2e && calc.rd32(calc.r[4]) == 0x22a493)
                {
                    std::array<uint32_t, 14> words;
                    std::memcpy(words.data(), calc.host(result), sizeof(words));
                    bool environment = false;
                    if (spatial_voice_words(calc, listener + 0x30, emitter, listener + 0x80, emitter + 0x7c,
                                            words, environment))
                    {
                        if (check_voice_registers)
                        {
                            Cpu reference = calc;
                            do { reference.eip = run_page(pages, reference); } while (reference.eip != 0x22a493);
                            for (unsigned i = 0; i < words.size(); ++i)
                                if (words[i] != calc.rd32(result + 4 * i))
                                    cpu.stop(calc.eip, ("Native spatial voice mismatch at word " + std::to_string(i)).c_str());
                            if (!verified_spatial_voice)
                            {
                                verified_spatial_voice = true;
                                log << "Native spatial voice matched all 14 Xbox output words.\n" << std::flush;
                            }
                            if (environment && !verified_voice_environment)
                            {
                                verified_voice_environment = true;
                                log << "Native I3DL2 dry and reverb gains and shelf filters matched Xbox voice data.\n" << std::flush;
                            }
                        }
                        std::memcpy(calc.host(result), words.data(), sizeof(words));
                        calc.eip = calc.pop32();
                        calc.r[4] += 20;
                        continue;
                    }
                }
                if (calc.eip == 0x22bab5 && calc.rd32(calc.r[4]) == 0x223dae)
                {
                    const auto sp = calc.r[4];
                    const auto words = environmental_voice_words(calc, calc.rdf32(sp + 4), calc.rdf32(sp + 8),
                                                                calc.rdf32(sp + 12), calc.rd32(sp + 16));
                    if (check_voice_registers)
                    {
                        Cpu reference = calc;
                        do { reference.eip = run_page(pages, reference); } while (reference.eip != 0x223dae);
                        for (unsigned i = 0; i < words.size(); ++i)
                            if (words[i] != calc.rd32(calc.rd32(sp + 20 + 4 * i)))
                                cpu.stop(0x22bab5, "Native I3DL2 voice gain or filter mismatch");
                        if (!verified_voice_environment)
                        {
                            verified_voice_environment = true;
                            log << "Native I3DL2 dry and reverb gains and shelf filters matched Xbox voice data.\n" << std::flush;
                        }
                    }
                    for (unsigned i = 0; i < words.size(); ++i)
                        calc.wr32(calc.rd32(sp + 20 + 4 * i), words[i]);
                    calc.eip = calc.pop32();
                    calc.r[4] += 32;
                    continue;
                }
                calc.eip = run_page(pages, calc);
            }
            if (calc.r[4] != cpu.r[4]) cpu.stop(calc.eip, "DirectSound spatial calculation stack mismatch");
            std::array<uint32_t, 2> ears{0x2404d0, 0x2404d0};
            const bool directional = cpu.rd32(emitter + 0x40) != 2;
            if (directional)
            {
                const auto policy = cpu.rd32(0x240614);
                const sgt::host::SoundSpatialAngles angles{cpu.rdf32(result + 0x28), cpu.rdf32(result + 0x2c)};
                const bool full_hrtf = cpu.rd32(0x240cf0) == 0x22689c &&
                    std::abs(angles.azimuth) <= 180.f && std::abs(angles.elevation) <= 90.f;
                if (full_hrtf)
                {
                    const unsigned cell = sgt::host::xbox_hrir_cell(angles, policy);
                    const uint32_t first = 0x22e020 + 32u * cpu.rd16(0x23f5e0 + 2 * cell);
                    ears = {first, first + 32};
                    if (angles.azimuth < 0) std::swap(ears[0], ears[1]);
                }
                if (!full_hrtf || check_voice_registers)
                {
                    calc.r[4] -= 8;
                    const auto records = calc.r[4];
                    calc.push32(records);
                    calc.push32((policy & 0xffff) == 2 || (policy & 0x10000));
                    calc.push32(cpu.rd32(result + 0x2c));
                    calc.push32(cpu.rd32(result + 0x28));
                    constexpr uint32_t done = 0xffffffd0;
                    calc.push32(done);
                    calc.eip = 0x228f87;
                    while (calc.eip != done) calc.eip = run_page(pages, calc);
                    if (calc.r[4] != records) cpu.stop(calc.eip, "DirectSound HRTF lookup stack mismatch");
                    const std::array<uint32_t, 2> original{cpu.rd32(records), cpu.rd32(records + 4)};
                    if (full_hrtf && ears != original) cpu.stop(0x22689c, "Native full-HRTF record mismatch");
                    if (full_hrtf && !verified_hrtf_records)
                    {
                        verified_hrtf_records = true;
                        log << "Native full-HRTF ear records matched the Xbox selector.\n" << std::flush;
                    }
                    ears = original;
                }
            }
            sgt::host::SpatialFir fir{};
            fir.scale = 1;
            const unsigned delayed = cpu.rdf32(result + 0x28) < 0 ? 1 : 0;
            fir.delay[delayed] = cpu.rd8(ears[delayed] + 31);
            for (unsigned ear = 0; ear < 2; ++ear)
                for (unsigned tap = 0; tap < 31; ++tap)
                    fir.coeff[ear][tap] = int8_t(cpu.rd8(ears[ear] + tap)) / 128.f;
            mix.filter.apply(fir);
            cpu.wr32(emitter, 0);
            cpu.wr32(emitter + 0x7c, 0);
            cpu.wr32(result, 0);
        }
        // SetFilter selects the calculated I3DL2 words when the source flag is set.
        // Current engine parents use bypass. Surface a new shelf at its SDK boundary.
        const auto shelves = (cpu.rd8(settings + 0xb) & 1)
            ? (cpu.rd32(result + 0x34) << 16) | cpu.rd16(result + 0x30)
            : cpu.rd32(client + 0x3c);
        if (shelves) cpu.stop(0x229ca6, "DirectSound non-bypass dry/reverb source filters");
    }
    if (!read_submix_bins(cpu, settings, mix.spatial, mix.bin_count, mix.bins, log))
        cpu.stop(cpu.eip, "DirectSound mix-in output bins");
    const auto q = voice_attenuation(cpu, client);
    for (unsigned i = 0; i < mix.bin_count; ++i)
        mix.gain[i] = bin_gain(q[i], mixbin_headroom[mix.bins[i]]);
}

// Read every guest value the mixer needs. Returns true when DSP blocks are due.
bool XboxAudio::prepare_submixes(Cpu& cpu, std::ostream& log)
{
    // Effect 10 runs from the installed parameter words produced by the SDK.
    const auto state = [&](unsigned effect) { return cpu.rd32(effect_table + 16 + effect * 32); };
    const auto listener = state(10);
    if (!reverb || std::memcmp(listener_words.data(), cpu.host(listener + 0x118), sizeof(listener_words)))
    {
        std::memcpy(listener_words.data(), cpu.host(listener + 0x118), sizeof(listener_words));
        const auto value = [&](unsigned offset) { return int32_t(cpu.rd32(listener + offset)); };
        sgt::host::WetParameters params;
        for (unsigned i = 0; i < 5; ++i) params.taps[i] = value(0x118 + 4*i);
        constexpr int offsets[] = {0, 232, 536, 928};
        for (unsigned i = 0; i < 8; ++i)
        {
            params.taps[5 + i] = value(0x12c) + offsets[i % 4];
            params.feedback_taps[i] = value(0x130 + 4*i);
            params.reflection_matrix[i] = value(0x164 + 4*i);
        }
        for (unsigned i = 0; i < 4; ++i) params.taps[13 + i] = value(0x150 + 4*i);
        params.taps[17] = params.taps[18] = value(0x160);
        params.feedback_gain = value(0x184);
        params.additional_gain = value(0x188);
        for (unsigned i = 0; i < 6; ++i) params.wet_gains[i] = value(0x18c + 4*i);
        for (unsigned i = 0; i < 10; ++i)
            params.damping[i] = {value(0x1ac + 12*i), value(0x1b0 + 12*i)};
        if (reverb) reverb->parameters(params);
        else reverb = std::make_unique<sgt::host::WetProcessor>(params);
    }
    for (auto& entry : submixes) entry.second.fed = false;
    for (const auto& entry : voices)
    {
        const auto& voice = *entry.second;
        if (!voice.parent || !voice.playing || voice.paused) continue;
        if (const auto mix = submixes.find(voice.parent); mix != submixes.end()) mix->second.fed = true;
    }
    // Once the last source stops, drain the filter with its latched
    // coefficients. The SDK can already be dismantling the parent.
    for (auto& [client, mix] : submixes)
        if (mix.fed) update_submix(cpu, client, mix, log);
    for (auto& [client, voice] : voices)
    {
        if (!voice->parent || !voice->playing || voice->paused) continue;
        if (!submixes.count(voice->parent)) cpu.stop(cpu.eip, "Released active DirectSound output buffer");
        int pitch;
        const auto q = voice_attenuation(cpu, client, &pitch);
        const float rate = std::exp2(float(pitch) / 4096.f) * (48000.f / mix_reference_hz);
        const float gain = voice->parent == client ? 1.f : bin_gain(q[0], mixbin_headroom[31]);
        if (voice->mix_gain != gain)
        {
            if (!SDL_SetAudioStreamGain(voice->mix_stream, gain)) throw std::runtime_error(SDL_GetError());
            voice->mix_gain = gain;
        }
        if (voice->mix_rate != rate)
        {
            if (!SDL_SetAudioStreamFrequencyRatio(voice->mix_stream, rate)) throw std::runtime_error(SDL_GetError());
            voice->mix_rate = rate;
        }
    }
    const int queued = SDL_GetAudioStreamQueued(mix_output);
    if (queued < 0) throw std::runtime_error(SDL_GetError());
    mix_job.queued_frames = queued / int(2 * sizeof(float));
    if (mix_job.queued_frames >= max_queued_frames) return false;
    for (unsigned side = 0; side < 2; ++side)
    {
        mix_job.front_gains[side] = {int32_t(cpu.rd32(state(1 + side) + 32)), int32_t(cpu.rd32(state(1 + side) + 36))};
        mix_job.delay_gains[side] = int32_t(cpu.rd32(state(4 + side) + 36));
    }
    mix_job.echo_gain = int32_t(cpu.rd32(state(3) + 28));
    mix_job.center_gain = int32_t(cpu.rd32(state(9) + 32));
    mix_job.private572_gain = int32_t(cpu.rd32(state(9) + 36));
    return true;
}

// Runs on the mixing thread. checks and log are only supplied when the caller
// runs it inline, because neither may be touched beside the game thread.
void XboxAudio::mix_blocks(Cpu* checks, std::ostream* log)
{
    // The device drain determines how many new 32-frame DSP blocks are due,
    // including tails after a voice stops.
    constexpr int block_frames = 32, block_samples = 2 * block_frames;
    std::array<std::array<float, block_samples>, 8> output;
    unsigned output_blocks = 0;
    // These private SDL streams are pulled only here. Once a stopped stream
    // drains, no guest command can restart it until this mix finishes.
    mix_sources.clear();
    for (const auto& entry : voices)
    {
        auto& voice = *entry.second;
        if (voice.parent && !voice.paused) mix_sources.push_back({&voice, nullptr});
    }
    for (int buffered = mix_job.queued_frames; buffered < max_queued_frames; buffered += block_frames)
    {
        for (auto& entry : submixes) entry.second.mono.fill(0);
        size_t active = 0;
        for (auto source : mix_sources)
        {
            auto& v = *source.voice;
            if (source.block == source.blocks)
            {
                if (!v.playing)
                {
                    const int tail = SDL_GetAudioStreamAvailable(v.mix_stream);
                    if (tail < 0) throw std::runtime_error(SDL_GetError());
                    if (!tail) continue;
                }
                // SDL applies gain before or after resampling according to the
                // input frame count. Just above 48 kHz that choice can change
                // between consecutive 32-frame requests. Keep their boundaries.
                const float input_hz = v.mix_rate * mix_reference_hz;
                const bool stable_gain = v.mix_gain == 1.f || input_hz <= 48000.f ||
                                         input_hz >= 48000.f + 48000.f / block_frames + 1.f;
                const bool batch = !single_block_audio && source.primed && v.playing && v.loop &&
                                   !v.release_frames && !v.speaker_output && stable_gain && buffered >= 8 * block_frames;
                const int remaining = (max_queued_frames - buffered + block_frames - 1) / block_frames;
                const int blocks = batch ? (std::min)(8, remaining) : 1;
                constexpr int block_bytes = block_frames * sizeof(float);
                const int bytes = SDL_GetAudioStreamData(v.mix_stream, v.mix_samples.data(), blocks * block_bytes);
                if (bytes < 0) throw std::runtime_error(SDL_GetError());
                source.primed = bytes == blocks * block_bytes;
                if (log && verify_loop_pull && blocks > 1 && source.primed)
                {
                    *log << "SDL supplied " << blocks << " DSP blocks in one looping voice pull.\n" << std::flush;
                    verify_loop_pull = false;
                }
                source.block = 0;
                source.blocks = (std::max)(1, (bytes + block_bytes - 1) / block_bytes);
                if (!source.primed)
                    std::fill(v.mix_samples.begin() + bytes / sizeof(float),
                              v.mix_samples.begin() + source.blocks * block_frames, 0.f);
            }
            if (!source.bus) source.bus = &submixes.at(v.parent);
            const auto* samples = v.mix_samples.data() + source.block++ * block_frames;
            const float envelope = v.advance_envelope(block_frames);
            for (unsigned i = 0; i < block_frames; ++i) source.bus->mono[i] += samples[i] * envelope;
            mix_sources[active++] = source;
        }
        mix_sources.resize(active);
        sgt::host::WetProcessor::Output direct{};
        sgt::host::WetProcessor::Input send{}, echo_input{};
        std::array<std::array<float, 32>, 4> dry{};
        std::array<float, 32> wet{}, delayed{};
        std::array<std::array<float, 32>, 4> front_bins{};
        std::array<std::array<float, 32>, 6> direct_speakers{};
        for (auto& entry : submixes)
        {
            auto& mix = entry.second;
            for (float& sample : mix.mono) sample = std::clamp(sample, -1.f, 1.f);
            if (mix.spatial)
            {
                std::array<std::array<float, 32>, 2> reference;
                const bool compare = checks && check_spatial_block &&
                    std::any_of(mix.mono.begin(), mix.mono.end(), [](float x) { return x != 0; });
                if (compare)
                {
                    auto scalar = mix.filter;
                    for (unsigned i = 0; i < 32; ++i)
                    {
                        const auto ears = scalar.process(mix.mono[i]);
                        reference[0][i] = ears[0];
                        reference[1][i] = ears[1];
                    }
                }
                const auto ears = mix.filter.process_block(mix.mono);
                if (compare)
                {
                    if (std::memcmp(ears.data(), reference.data(), sizeof(ears)))
                        checks->stop(checks->eip, "Xbox spatial audio block differs from scalar FIR");
                    if (std::any_of(ears.begin(), ears.end(), [](const auto& ear) {
                            return std::any_of(ear.begin(), ear.end(), [](float x) { return x != 0; });
                        }))
                    {
                        check_spatial_block = false;
                        *log << "Native spatial audio matched 64 scalar ear samples on an audible submix block.\n" << std::flush;
                    }
                }
                for (unsigned i = 0; i < 32; ++i)
                {
                    dry[0][i] += ears[0][i] * mix.gain[0];
                    dry[1][i] += ears[1][i] * mix.gain[2];
                    dry[2][i] += ears[0][i] * mix.gain[1];
                    dry[3][i] += ears[1][i] * mix.gain[3];
                    wet[i] += mix.mono[i] * mix.gain[4];
                }
            }
            else
            {
                for (unsigned slot = 0; slot < mix.bin_count; ++slot)
                {
                    const uint8_t bin = mix.bins[slot];
                    const float gain = mix.gain[slot];
                    if (bin < 6)
                    {
                        for (unsigned i = 0; i < 32; ++i) direct_speakers[bin][i] += mix.mono[i] * gain;
                    }
                    else if (bin == 11)
                    {
                        for (unsigned i = 0; i < 32; ++i) delayed[i] += mix.mono[i] * gain;
                    }
                    else if (bin >= 12 && bin <= 15)
                    {
                        auto& bus = front_bins[bin - 12];
                        for (unsigned i = 0; i < 32; ++i) bus[i] += mix.mono[i] * gain;
                    }
                }
            }
        }
        sgt::host::EchoProcessor::Block private552{}, front{};
        std::array<sgt::host::EchoProcessor::Block, 2> private_front{};
        // Effects 1 and 2 mix bins 12/14 and 13/15 into private 572 and 592.
        for (unsigned side = 0; side < 2; ++side)
        {
            const auto [first, second] = mix_job.front_gains[side];
            for (unsigned i = 0; i < 32; ++i)
            {
                const auto sum = int64_t(q23(front_bins[side][i])) * first +
                                 int64_t(q23(front_bins[side + 2][i])) * second;
                private_front[side][i] = std::clamp(int(sum >> 23), -8388608, 8388607);
            }
        }
        for (unsigned i = 0; i < 32; ++i)
        {
            for (unsigned ch = 0; ch < 4; ++ch) direct[ch][i] = q23(dry[ch][i]);
            send[i] = q23(wet[i]);
            echo_input[i] = q23(delayed[i]);
        }
        sgt::host::WetHrtf::SpeakerBlock speakers{};
        echo.accumulate(echo_input, private552, mix_job.echo_gain);
        // Each stereo delay feeds identical left and right inputs and feedback
        // to two 4096-frame rings, yielding the same output on both channels.
        for (unsigned side = 0; side < 2; ++side)
            front_delay[side].accumulate(private_front[side], front, mix_job.delay_gains[side]);
        speakers[0] = speakers[1] = front;
        wet_hrtf.accumulate(reverb->process(send, direct), speakers);
        auto& pcm = output[output_blocks++];
        for (unsigned i = 0; i < 32; ++i)
        {
            const auto center = int64_t(private552[i]) * mix_job.center_gain + int64_t(private_front[0][i]) * mix_job.private572_gain;
            speakers[2][i] = std::clamp(speakers[2][i] + int(center >> 23), -8388608, 8388607);
            float left = 0.f, right = 0.f;
            for (unsigned ch = 0; ch < 6; ++ch)
            {
                const int mixed = std::clamp(speakers[ch][i] + q23(direct_speakers[ch][i]), -8388608, 8388607);
                const float sample = mixed / 8388608.f;
                left += sample * speaker_stereo_weights[ch][0];
                right += sample * speaker_stereo_weights[ch][1];
            }
            pcm[2 * i] = std::clamp(left, -1.f, 1.f);
            pcm[2 * i + 1] = std::clamp(right, -1.f, 1.f);
        }
        // Feed a nearly empty device immediately. Once it has headroom, submit
        // consecutive DSP blocks together without changing the 32-frame mix.
        if (buffered < int(output.size()) * block_frames || output_blocks == output.size() ||
            buffered + block_frames >= max_queued_frames)
        {
            if (!SDL_PutAudioStreamData(mix_output, output.data(), int(output_blocks * sizeof(pcm))))
                throw std::runtime_error(SDL_GetError());
            output_blocks = 0;
        }
        if (!mix_audible) mix_audible = std::any_of(pcm.begin(), pcm.end(), [](float x) { return x != 0; });
    }
}

void XboxAudio::start_mix()
{
    if (!mix_thread.joinable())
    {
        mix_thread = std::thread([this]
        {
            SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
            for (;;)
            {
                mix_state.wait(mix_idle, std::memory_order_acquire);
                if (mix_state.load(std::memory_order_acquire) == mix_exit) return;
                try
                {
                    mix_blocks(nullptr, nullptr);
                }
                catch (...)
                {
                    mix_error = std::current_exception();
                }
                mix_state.store(mix_idle, std::memory_order_release);
                mix_state.notify_all();
            }
        });
    }
    mix_state.store(mix_pending, std::memory_order_release);
    mix_state.notify_all();
}

// Voices, submixes and the effect chain belong to the mixing thread until
// this returns. Every guest audio call goes through it first.
void XboxAudio::finish_mix()
{
    mix_state.wait(mix_pending, std::memory_order_acquire);
    if (mix_error) std::rethrow_exception(std::exchange(mix_error, nullptr));
}

// The game makes its sound calls in the first few milliseconds after a
// retrace. Mixing after them keeps the game thread from waiting on the mixer.
void XboxAudio::mix_pending_blocks(Cpu& cpu, std::ostream& log)
{
    mix_deadline = 0;
    finish_mix();
    if (!prepare_submixes(cpu, log)) return;
    if (!threaded_mix || check_spatial_block || verify_loop_pull) mix_blocks(&cpu, &log);
    else start_mix();
}

void XboxAudio::refresh_pcm(Cpu& cpu, std::ostream& log, int64_t now)
{
    // An overloaded frame can reach the next retrace without mixing the last.
    if (mix_deadline) mix_pending_blocks(cpu, log);
    finish_mix();
    if (mix_audible && !reported_submix)
    {
        log << "DirectSound engine mix-in submitted nonzero six-channel PCM to SDL.\n" << std::flush;
        reported_submix = true;
    }
    if (!packet_streams.empty()) collect_stream_packets(cpu, log);
    if (mix_output) mix_deadline = now + mix_delay_100ns;
    // Refresh live volume/pitch on direct speaker voices and snapshot streaming
    // PCM rings on the guest thread so SDL's callback never races guest stores.
    for (auto& [object, voice] : voices)
    {
        if (!voice->playing || (!voice->speaker_output && !voice->pcm_source)) continue;
        float target_rate = voice->speaker_rate;
        std::array<uint8_t, 2> target_speakers = voice->speakers;
        std::array<float, 2> target_gain = voice->speaker_gain;
        double target_frames_per_source = voice->output_frames_per_source;
        if (voice->speaker_output)
        {
            const auto settings = cpu.rd32(object + 0x80);
            if (cpu.rd32(settings + 0x24) == 2)
            {
                const auto left_bin = cpu.rd8(settings + 0x28), right_bin = cpu.rd8(settings + 0x29);
                if (left_bin < 6 && right_bin < 6 && left_bin != right_bin)
                {
                    const auto attenuation = voice_attenuation(cpu, object);
                    target_speakers = {left_bin, right_bin};
                    for (unsigned i = 0; i < 2; ++i)
                        target_gain[i] = bin_gain(attenuation[i], mixbin_headroom[target_speakers[i]]);
                }
            }
            const auto source_rate = cpu.rd32(settings + 0x10);
            if (source_rate)
            {
                const float frequency = 48000.f * std::exp2(float(int32_t(cpu.rd32(settings + 0x18))) / 4096.f);
                target_frames_per_source = 48000.0 / frequency;
                target_rate = frequency / float(source_rate);
            }
        }
        if (!SDL_LockAudioStream(voice->stream)) throw std::runtime_error(SDL_GetError());
        if (voice->playing)
        {
            if (voice->speaker_output)
            {
                voice->speakers = target_speakers;
                voice->speaker_gain = target_gain;
                voice->output_frames_per_source = target_frames_per_source;
            }
            if (voice->pcm_source && !voice->paused)
            {
                const auto* guest = cpu.host(voice->pcm_source);
                const size_t bytes = voice->pcm_bytes;
                if (std::memcmp(voice->samples.data(), guest, bytes) != 0)
                {
                    // Find the furthest modified 4-byte frame ahead of the play cursor
                    // so a stalled load screen drains only unread decoded audio and
                    // never replays stale ring-buffer audio in a loop.
                    const size_t cursor = voice->offset < bytes ? voice->offset : 0;
                    size_t furthest = 0;
                    const auto* prev_u32 = reinterpret_cast<const uint32_t*>(voice->samples.data());
                    const auto* next_u32 = reinterpret_cast<const uint32_t*>(guest);
                    const size_t words = bytes / 4;
                    for (size_t i = 0; i < words; ++i)
                    {
                        if (prev_u32[i] != next_u32[i])
                        {
                            const size_t byte_pos = i * 4;
                            const size_t ahead = (byte_pos >= cursor ? byte_pos - cursor : bytes - cursor + byte_pos) + 4;
                            if (ahead > furthest) furthest = ahead;
                        }
                    }
                    std::memcpy(voice->samples.data(), guest, bytes);
                    voice->pcm_fresh_bytes = (std::min)(bytes, (std::max)(voice->pcm_fresh_bytes, furthest));
                    if (!voice->reported_pcm && SDL_getenv("SGT_VERIFY_SCENES") &&
                        std::any_of(voice->samples.begin(), voice->samples.end(), [](uint8_t byte) { return byte != 0; }))
                    {
                        log << "Movie PCM ring for bins " << int(voice->speakers[0]) << '/' << int(voice->speakers[1])
                            << " contains decoded audio.\n" << std::flush;
                        voice->reported_pcm = true;
                    }
                }
            }
        }
        SDL_UnlockAudioStream(voice->stream);
        if (voice->speaker_output && target_rate > 0.f && target_rate != voice->speaker_rate)
        {
            if (!SDL_SetAudioStreamFrequencyRatio(voice->stream, target_rate))
                throw std::runtime_error(SDL_GetError());
            voice->speaker_rate = target_rate;
        }
    }
}

void XboxAudio::release_pool(Cpu& cpu, uint32_t base, uint32_t size, std::ostream& log)
{
    finish_mix();
    // SDK allocations have a prefix before the client pointer. Destroy the
    // SDL stream before a later guest allocation can reuse the client's address.
    for (auto it = packet_streams.begin(); it != packet_streams.end();)
    {
        if (it->first - base >= size) { ++it; continue; }
        if (!it->second.packets.empty() || cpu.rd32(it->first + 0xb8) != it->first + 0xb8)
            cpu.stop(cpu.eip, "Freeing a DirectSound stream with pending packets");
        auto ready = std::find(completed_streams.begin(), completed_streams.end(), it->first);
        if (ready != completed_streams.end()) completed_streams.erase(ready);
        it = packet_streams.erase(it);
    }
    for (auto it = voices.begin(); it != voices.end();)
    {
        if (it->first - base < size)
        {
            submixes.erase(it->first);
            it = voices.erase(it);
        }
        else
        {
            if (it->second->pcm_source && it->second->pcm_source - base < size)
            {
                log << "Xbox pool release from 0x" << std::hex << cpu.rd32(cpu.r[4])
                    << " still bound to voice 0x" << it->first << std::dec << '\n' << std::flush;
                cpu.stop(cpu.eip, "Freeing a bound DirectSound PCM ring");
            }
            ++it;
        }
    }
}

// The original SDK owns the packet descriptors, page locks and completion
// callbacks. SDL consumes a copy of the PCM while each descriptor stays on
// the SDK's pending list. Only the guest thread touches that list.
uint32_t XboxAudio::stream(Cpu& cpu, std::ostream& log)
{
    if (cpu.eip == 0x227c48 || cpu.eip == 0x22872b)
    {
        const uint32_t object = cpu.r[1];
        const uint32_t arg = cpu.rd32(cpu.r[4] + 4);
        auto found = packet_streams.find(object);
        uint32_t result = 0;
        if (cpu.eip == 0x227c48)
        {
            uint32_t status = cpu.rd32(object + 0xb0) != object + 0xb0 ? 1u : 0u;
            if (found != packet_streams.end())
            {
                if (found->second.paused) status |= 0x20000u;
                else if (!found->second.packets.empty()) status |= 0x10000u;
            }
            if (arg) cpu.wr32(arg, status);
        }
        else
        {
            if (arg > 3) result = 0x80004005u;
            else if (found != packet_streams.end())
            {
                auto& stream = found->second;
                if (arg == 0 || (arg == 3 && !stream.packets.empty()))
                {
                    if (stream.paused)
                    {
                        stream.paused = false;
                        if (!SDL_BindAudioStream(device, stream.output))
                            throw std::runtime_error(SDL_GetError());
                    }
                }
                else if (arg == 1 || arg == 2)
                {
                    if (!stream.paused)
                    {
                        stream.paused = true;
                        SDL_UnbindAudioStream(stream.output);
                    }
                }
            }
        }
        cpu.r[0] = result;
        const auto caller = cpu.pop32();
        cpu.r[4] += 4;
        return caller;
    }
    const bool submitting = cpu.eip == 0x2283a5;
    const uint32_t object = cpu.r[submitting ? 1 : 6];
    if (cpu.eip == 0x2282d3)
    {
        auto found = packet_streams.find(object);
        if (found == packet_streams.end()) return 0x228383;
        auto& stream = found->second;
        if (!SDL_ClearAudioStream(stream.output)) throw std::runtime_error(SDL_GetError());
        stream.packets.clear();
        stream.submitted = 0;
        auto ready = std::find(completed_streams.begin(), completed_streams.end(), object);
        if (ready != completed_streams.end()) completed_streams.erase(ready);
        // Resume the SDK's flush with E_ABORT. It drains and unlocks the
        // pending list and preserves its original IRQL-dependent delivery.
        cpu.push32(cpu.r[3]);
        cpu.r[3] = 0x80004004;
        return 0x228333;
    }

    auto [it, created] = packet_streams.try_emplace(object);
    auto& stream = it->second;
    if (created)
    {
        const uint32_t settings = cpu.rd32(object + 0x80);
        const auto channels = cpu.rd8(settings + 0xe), bits = cpu.rd8(settings + 0xf);
        const auto rate = cpu.rd32(settings + 0x10);
        if (cpu.rd16(settings + 0xc) != 1 || bits != 16 || !channels || channels > 2 ||
            !rate || rate > 192000 || cpu.rd32(settings + 0x14) != channels * 2u)
            return cpu.stop(cpu.eip, "DirectSound packet stream format");
        const SDL_AudioSpec format{SDL_AUDIO_S16LE, channels, int(rate)};
        stream.output = SDL_CreateAudioStream(&format, nullptr);
        if (!stream.output || !SDL_BindAudioStream(device, stream.output))
            throw std::runtime_error(std::string("Opening DirectSound packet stream: ") + SDL_GetError());
        if (SDL_getenv("SGT_VERIFY_OPTIONS"))
            log << "DirectSound packet stream opened at " << rate << " Hz, " << unsigned(channels)
                << " channels, " << unsigned(bits) << " bits.\n" << std::flush;
    }
    if (cpu.eip == 0x227bca)
    {
        cpu.r[6] = cpu.pop32();
        cpu.r[3] = cpu.pop32();
        cpu.r[0] = 0;
        return cpu.pop32();
    }
    if (cpu.eip == 0x22869c)
    {
        cpu.r[0] = 0;
        return 0x2286a1;
    }

    const uint32_t head = object + 0xa8;
    uint32_t node = cpu.rd32(stream.packets.empty() ? head : stream.packets.back().node);
    unsigned added = 0;
    const uint32_t capacity = cpu.rd32(cpu.rd32(object + 0x80) + 0xbc);
    while (node != head)
    {
        if (stream.packets.size() >= capacity) return cpu.stop(cpu.eip, "DirectSound packet list exceeds capacity");
        const uint32_t data = cpu.rd32(node + 8), bytes = cpu.rd32(node + 12);
        if (bytes > INT32_MAX || uint64_t(data) + bytes > (1ull << 32))
            return cpu.stop(cpu.eip, "DirectSound packet extent");
        if (bytes && !SDL_PutAudioStreamData(stream.output, cpu.host(data), int(bytes)))
            throw std::runtime_error(SDL_GetError());
        if (!stream.measured_signal && SDL_getenv("SGT_CHECK_USER_MUSIC") && bytes >= 8192 &&
            cpu.rd8(cpu.rd32(object + 0x80) + 0xe) == 2)
        {
            const uint32_t start = data + bytes - 8192;
            unsigned crossings = 0;
            int peak = 0, previous = int16_t(cpu.rd16(start));
            for (unsigned i = 0; i < 2048; ++i)
            {
                const int sample = int16_t(cpu.rd16(start + i * 4));
                if (previous <= 0 && sample > 0) ++crossings;
                peak = std::max(peak, std::abs(sample));
                previous = sample;
            }
            if (peak)
            {
                log << "Soundtrack PCM: " << crossings << " rising crossings over 2048 frames, peak " << peak << ".\n" << std::flush;
                stream.measured_signal = true;
            }
        }
        stream.submitted += bytes;
        stream.packets.push_back({node, stream.submitted});
        ++added;
        if (!reported_packet && SDL_getenv("SGT_VERIFY_OPTIONS"))
        {
            log << "DirectSound submitted " << bytes << " PCM bytes from an Xbox packet to SDL.\n" << std::flush;
            reported_packet = true;
        }
        node = cpu.rd32(node);
    }
    if (added && !SDL_FlushAudioStream(stream.output)) throw std::runtime_error(SDL_GetError());
    cpu.r[0] = added ? 2 : 0;
    return cpu.pop32();
}

void XboxAudio::collect_stream_packets(Cpu& cpu, std::ostream& log)
{
    for (auto& [object, stream] : packet_streams)
    {
        const uint32_t settings = cpu.rd32(object + 0x80);
        const int32_t volume = std::clamp(int32_t(cpu.rd32(settings + 0x1c)), -10000, 0);
        const auto left_bin = cpu.rd8(settings + 0x28);
        const unsigned headroom = left_bin < mixbin_headroom.size() ? mixbin_headroom[left_bin] : 0;
        const float gain = volume <= -10000 ? 0.f : std::ldexp(std::pow(10.f, float(volume) / 2000.f), -int(headroom));
        if (stream.gain != gain)
        {
            if (!SDL_SetAudioStreamGain(stream.output, gain)) throw std::runtime_error(SDL_GetError());
            stream.gain = gain;
        }
        if (stream.paused || stream.packets.empty()) continue;
        const int queued = SDL_GetAudioStreamQueued(stream.output);
        if (queued < 0) throw std::runtime_error(SDL_GetError());
        if (uint64_t(queued) > stream.submitted) throw std::runtime_error("DirectSound queued byte count exceeds submitted data");
        const uint64_t consumed = stream.submitted - uint64_t(queued);
        const auto done = object + 0xb8;
        while (!stream.packets.empty() && stream.packets.front().end <= consumed)
        {
            const auto node = stream.packets.front().node;
            if (cpu.rd32(object + 0xa8) != node) cpu.stop(cpu.eip, "DirectSound packet completion order");
            const auto next = cpu.rd32(node), previous = cpu.rd32(node + 4);
            cpu.wr32(previous, next);
            cpu.wr32(next + 4, previous);
            const auto tail = cpu.rd32(done + 4);
            cpu.wr32(node, done);
            cpu.wr32(node + 4, tail);
            cpu.wr32(tail, node);
            cpu.wr32(done + 4, node);
            cpu.wr32(node + 0x24, 0);
            stream.packets.pop_front();
            if (tail == done && std::find(completed_streams.begin(), completed_streams.end(), object) == completed_streams.end())
                completed_streams.push_back(object);
            if (!reported_completion && SDL_getenv("SGT_VERIFY_OPTIONS"))
            {
                log << "SDL consumed a DirectSound packet for Xbox completion.\n" << std::flush;
                reported_completion = true;
            }
        }
    }
}

void XboxAudio::enter_stream_completion(Cpu& cpu, uint32_t return_pc)
{
    const auto object = completed_streams.front();
    completed_streams.pop_front();
    cpu.r[1] = object;
    cpu.push32(0x8000000a);
    cpu.push32(object + 0xb8);
    cpu.push32(return_pc);
    cpu.eip = 0x228127;
}

uint32_t XboxAudio::buffer(Cpu& cpu, std::ostream& log)
{
    finish_mix();
    // The original initializer calls 0x228fc5 first. It leaves the object
    // in ESI and pops that saved register at 0x22b39b on both return paths.
    const bool initializing = cpu.eip == 0x22b383;
    if (initializing && int32_t(cpu.r[0]) < 0) return 0x22b39b;
    const auto object = cpu.r[initializing ? 6 : 1], settings = cpu.rd32(object + 0x80);
    if (!device) return cpu.stop(cpu.eip, "Xbox voice without a playback device");
    bool create_mix_output = false;
    if (initializing)
    {
        if (voices.find(object) != voices.end()) return cpu.stop(cpu.eip, "Reinitializing an active Xbox voice");
        const auto channels = cpu.rd8(settings + 0xe);
        const auto bits = cpu.rd8(settings + 0xf);
        const auto rate = cpu.rd32(settings + 0x10);
        const auto tag = cpu.rd16(settings + 0xc);
        const bool adpcm = tag == 0x69 && bits == 4 && cpu.rd32(settings + 0x14) == 36u * channels;
        const bool pcm = tag == 1 && (bits == 16 || bits == 8 || bits == 24) &&
            cpu.rd32(settings + 0x14) == channels * (bits == 24 ? 4u : unsigned(bits / 8));
        if ((!pcm && !adpcm) || !channels || channels > 2 || !rate || rate > 192000)
        {
            log << "Xbox voice format " << cpu.rd16(settings + 0xc) << ", " << int(channels) << " channels, "
                << int(bits) << " bits, " << rate << " Hz, block field " << cpu.rd32(settings + 0x14) << '\n';
            return cpu.stop(cpu.eip, "Xbox voice format");
        }
        auto voice = std::make_unique<Voice>();
        voice->channels = channels;
        voice->adpcm = adpcm;
        const SDL_AudioSpec spec{bits == 8 ? SDL_AUDIO_U8 : bits == 24 ? SDL_AUDIO_S32LE : SDL_AUDIO_S16LE,
                                 channels, int(rate)};
        voice->stream = SDL_CreateAudioStream(&spec, nullptr);
        if (!voice->stream || !SDL_SetAudioStreamGetCallback(voice->stream, supply, voice.get()) ||
            !SDL_BindAudioStream(device, voice->stream))
            throw std::runtime_error(std::string("Creating DirectSound voice: ") + SDL_GetError());
        voices.emplace(object, std::move(voice));
        cpu.r[0] = 0;
        return 0x22b39b;
    }
    else
    {
        auto found = voices.find(object);
        if (found == voices.end()) return cpu.stop(cpu.eip, "Unknown Xbox sound buffer");
        auto& v = *found->second;
        if (!SDL_LockAudioStream(v.stream)) throw std::runtime_error(SDL_GetError());
        struct Unlock { SDL_AudioStream* s; ~Unlock() { SDL_UnlockAudioStream(s); } } unlock{v.stream};
        if (cpu.eip == 0x22acd9)
        {
            const auto out = cpu.rd32(cpu.r[4] + 4);
            uint32_t status = 0;
            if (v.playing) status = (v.paused ? 2u : 1u) | (v.loop ? 4u : 0u);
            if (out) cpu.wr32(out, status);
            cpu.r[0] = 0;
            const auto caller = cpu.pop32();
            cpu.r[4] += 4;
            return caller;
        }
        if (cpu.eip == 0x22ac66)
        {
            const auto pause = cpu.rd32(cpu.r[4] + 4);
            uint32_t result = 0;
            if (v.playing)
            {
                if (pause == 0) v.paused = false;
                else if (pause == 1 || pause == 2)
                {
                    v.paused = true;
                    if (v.mix_stream && !SDL_ClearAudioStream(v.mix_stream)) throw std::runtime_error(SDL_GetError());
                    if (!SDL_ClearAudioStream(v.stream)) throw std::runtime_error(SDL_GetError());
                }
                else result = 0x80004005u;
            }
            cpu.r[0] = result;
            const auto caller = cpu.pop32();
            cpu.r[4] += 4;
            return caller;
        }
        if (cpu.eip == 0x22ad1b)
        {
            const auto play_out = cpu.rd32(cpu.r[4] + 4), write_out = cpu.rd32(cpu.r[4] + 8);
            uint32_t play = cpu.rd32(object + 0x148), write = play;
            if (v.playing)
            {
                const auto block = cpu.rd32(settings + 0x14);
                play = v.position_bytes();
                if (write_out)
                {
                    const auto loop = cpu.rd32(settings + 0xcc), span = cpu.rd32(settings + 0xd0);
                    const auto length = cpu.rd32(settings + 0xc0);
                    if (!length) return cpu.stop(cpu.eip, "Xbox playing buffer without a byte length");
                    const auto ahead = play + (v.adpcm ? block : 32 * block);
                    write = v.loop && play >= loop && play - loop < span
                        ? loop + ahead % span : ahead % length;
                }
            }
            if (play_out) cpu.wr32(play_out, play);
            if (write_out) cpu.wr32(write_out, write);
            cpu.r[0] = 0;
            const auto caller = cpu.pop32();
            cpu.r[4] += 8;
            return caller;
        }
        if (cpu.eip == 0x22b4ed || cpu.eip == 0x22b1f3)
        {
            const auto flags = cpu.eip == 0x22b1f3 ? cpu.rd32(cpu.r[4] + 4) : 0;
            const bool release = (flags & 1) != 0;
            if (release && !v.playing)
            {
                cpu.r[0] = 0;
                const auto caller = cpu.pop32();
                cpu.r[4] += 4;
                return caller;
            }
            if (release)
            {
                const unsigned rate = cpu.rd32(object + 0x30) & 0xfff;
                if (rate)
                {
                    log << "DirectSound amplitude release rate " << rate << ", flags " << flags
                        << ", mode " << (cpu.rd32(object + 0x40) >> 28) << ".\n" << std::flush;
                    if (flags != 1 || (!v.speaker_output && !v.parent))
                        return cpu.stop(cpu.eip, "DirectSound release routing or waveform stop");
                    v.release_level = v.envelope_level;
                    v.release_frames = rate * 512;
                    v.envelope_frame = 0;
                    v.attack_frames = 0;
                    cpu.r[0] = 0;
                    const auto caller = cpu.pop32();
                    cpu.r[4] += 4;
                    return caller;
                }
            }
            if (cpu.eip == 0x22b4ed) cpu.wr32(object + 0x148, 0);
            else if (!release && v.playing)
            {
                const auto alignment = cpu.rd32(settings + 0x14);
                auto pos = v.offset < v.end ? v.position_bytes() : 0u;
                if (alignment) pos -= pos % alignment;
                cpu.wr32(object + 0x148, pos);
            }
            v.playing = false;
            v.paused = false;
            if (v.mix_stream && !SDL_ClearAudioStream(v.mix_stream)) throw std::runtime_error(SDL_GetError());
            v.pcm_source = 0;
            v.pcm_fresh_bytes = 0;
            v.offset = 0;
            if (!SDL_ClearAudioStream(v.stream)) throw std::runtime_error(SDL_GetError());
        }
        else if (cpu.eip == 0x22b39d)
        {
            const auto source = cpu.rd32(settings + 0xbc), bytes = cpu.rd32(settings + 0xc0);
            cpu.wr32(object + 0x148, 0);
            if (bytes && !source) return cpu.stop(cpu.eip, "Xbox voice without sample storage");
            if (v.pcm_source)
            {
                if (bytes & 3) return cpu.stop(cpu.eip, "Unaligned Xbox stereo PCM replacement");
                v.pcm_source = bytes ? source : 0;
                v.pcm_bytes = bytes;
                v.pcm_fresh_bytes = bytes;
                v.pcm_stall_gain = 1.f;
            }
            if (v.adpcm)
            {
                v.samples = decode_xbox_adpcm(cpu, source, bytes, v.channels);
                if (bytes && !reported_adpcm && SDL_getenv("SGT_VERIFY_SCENES"))
                {
                    log << "First Xbox ADPCM buffer: " << bytes << " bytes, " << int(v.channels)
                        << " channels, source SHA-256 " << sha256({cpu.host(source), cpu.host(source) + bytes})
                        << ", PCM SHA-256 " << sha256(v.samples) << '\n' << std::flush;
                    reported_adpcm = true;
                }
            }
            else v.samples.assign(cpu.host(source), cpu.host(source) + bytes);
            v.carrier = !v.adpcm && bytes == 64 && std::all_of(v.samples.begin(), v.samples.end(),
                [](uint8_t value) { return value == 0; });
            v.play_start = v.loop_start = v.offset = 0;
            v.end = v.samples.size();
            if (!bytes)
            {
                v.playing = false;
                v.paused = false;
            }
        }
        else
        {
            v.parent = 0;
            const auto flags = cpu.rd32(cpu.r[4] + 4);
            const auto left_bin = cpu.rd8(settings + 0x28), right_bin = cpu.rd8(settings + 0x29);
            v.pcm_source = 0;
            v.pcm_fresh_bytes = 0;
            v.pcm_stall_gain = 1.f;
            v.speaker_output = false;
            const bool direct_pcm = !v.adpcm && cpu.rd8(settings + 0xf) == 16 && v.channels == 2;
            const bool direct_adpcm = v.adpcm && !v.samples.empty() && (v.channels == 1 || v.channels == 2);
            const bool mono_adpcm = direct_adpcm && v.channels == 1;
            if (!v.carrier && (direct_pcm || direct_adpcm) && flags <= 1 &&
                cpu.rd32(settings + 0x24) == 2 && left_bin < 6 && right_bin < 6 && left_bin != right_bin &&
                !(cpu.rd32(settings + 8) & 0x1182000) && cpu.rd32(settings + 0xbc) && cpu.rd32(settings + 0xc0))
            {
                const auto attenuation = voice_attenuation(cpu, object);
                v.speakers = {left_bin, right_bin};
                for (unsigned i = 0; i < v.speakers.size(); ++i)
                    v.speaker_gain[i] = bin_gain(attenuation[i], mixbin_headroom[v.speakers[i]]);
                const float frequency = 48000.f * std::exp2(float(int32_t(cpu.rd32(settings + 0x18))) / 4096.f);
                v.output_frames_per_source = 48000.0 / frequency;
                v.speaker_rate = frequency / float(cpu.rd32(settings + 0x10));
                const SDL_AudioSpec spec{SDL_AUDIO_F32, 2, int(cpu.rd32(settings + 0x10))};
                if (!SDL_ClearAudioStream(v.stream) ||
                    !SDL_SetAudioStreamFormat(v.stream, &spec, nullptr) ||
                    !SDL_SetAudioStreamFrequencyRatio(v.stream, v.speaker_rate))
                    throw std::runtime_error(SDL_GetError());
                const auto bytes = cpu.rd32(settings + 0xc0);

                if (direct_pcm)
                {
                    if ((bytes | cpu.rd32(object + 0x148)) & 3)
                        return cpu.stop(cpu.eip, "Unaligned Xbox stereo PCM buffer");
                    v.pcm_source = cpu.rd32(settings + 0xbc);
                    v.pcm_bytes = bytes;
                    v.pcm_fresh_bytes = bytes;
                    v.pcm_stall_gain = 1.f;
                    v.samples.assign(cpu.host(v.pcm_source), cpu.host(v.pcm_source) + bytes);
                }
                v.speaker_output = true;
            }
            if (flags > 1 || v.samples.empty())
            {
                const auto parent = cpu.rd32(settings + 0xb0);
                log << "Xbox voice play/loop byte regions " << cpu.rd32(settings + 0xc4) << '+' << cpu.rd32(settings + 0xc8)
                    << '/' << cpu.rd32(settings + 0xcc) << '+' << cpu.rd32(settings + 0xd0);
                if (parent)
                {
                    const auto dest = cpu.rd32(parent + 0x10);
                    const auto parent_client = cpu.rd32(parent + 0x20);
                    log << ", MCPX child/parent voice counts " << unsigned(cpu.rd8(object + 0x64)) << '/'
                        << unsigned(cpu.rd8(parent_client + 0x64)) << ", parent voice status 0x" << std::hex
                        << cpu.rd16(parent_client + 0x12) << std::dec;
                    log << ", submix 0x" << std::hex << parent << " flags " << cpu.rd32(dest + 8) << std::dec
                        << " pitch/volume " << int32_t(cpu.rd32(dest + 0x18)) << '/' << int32_t(cpu.rd32(dest + 0x1c)) << " bins";
                    for (unsigned i = 0; i < (std::min)(8u, cpu.rd32(dest + 0x24)); ++i)
                        log << ' ' << unsigned(cpu.rd8(dest + 0x28 + i));
                }
                log << '\n';
                log << "Xbox voice play flags 0x" << std::hex << flags << ", settings 0x" << cpu.rd32(settings + 8)
                    << ", buffer 0x" << cpu.rd32(settings + 0xbc) << ", start offset 0x" << cpu.rd32(object + 0x148) << std::dec
                    << ", buffer bytes " << cpu.rd32(settings + 0xc0)
                    << ", channels " << int(v.channels) << ", tag " << cpu.rd16(settings + 0xc)
                    << ", volume " << int32_t(cpu.rd32(settings + 0x1c))
                    << ", pitch " << int32_t(cpu.rd32(settings + 0x18))
                    << ", decoded bytes " << v.samples.size() << ", mix bins";
                for (unsigned i = 0; i < (std::min)(8u, cpu.rd32(settings + 0x24)); ++i)
                {
                    const auto bin = cpu.rd8(settings + 0x28 + i);
                    log << ' ' << int(bin) << '/' << int32_t(cpu.rd32(settings + 0x30 + 4 * bin));
                }
                log << '\n' << std::flush;
            }
            if (flags > 1 || v.samples.empty()) return cpu.stop(cpu.eip, "Xbox voice play region or flags");
            // CMcpxBuffer's base address includes PlayStart. Its loop start,
            // end and saved cursor registers count frames relative to that base.
            const uint64_t start = cpu.rd32(settings + 0xc4), length = cpu.rd32(settings + 0xc8);
            const uint64_t loop = flags ? cpu.rd32(settings + 0xcc) : 0;
            const uint64_t span = flags ? cpu.rd32(settings + 0xd0) : length;
            const uint64_t cursor = cpu.rd32(object + 0x148);
            const auto alignment = cpu.rd32(settings + 0x14);
            if (!alignment || !span || start + length > cpu.rd32(settings + 0xc0) ||
                loop + span > length || cursor >= loop + span || start % alignment || length % alignment ||
                loop % alignment || span % alignment || cursor % alignment)
                return cpu.stop(cpu.eip, "Invalid Xbox voice playback region or cursor");
            const auto decoded = [&](uint64_t bytes) -> size_t {
                return size_t(v.adpcm ? bytes / alignment * (128u * v.channels) : bytes);
            };
            v.play_start = decoded(start);
            v.loop_start = decoded(start + loop);
            v.end = decoded(start + loop + span);
            v.offset = decoded(start + cursor);
            if (v.end > v.samples.size()) return cpu.stop(cpu.eip, "Xbox playback exceeds decoded sample data");
            v.loop = (flags & 1) != 0;
            if (v.loop && mono_adpcm && loop && SDL_getenv("SGT_VERIFY_SCENES"))
            {
                // Exercise the same source reader SDL pulls, across the actual
                // engine sample's loop seam, before attaching its output buffer.
                std::array<uint8_t, 4> seam{};
                const auto initial = v.offset;
                const bool playing = v.playing;
                v.offset = v.end - 2;
                v.playing = true;
                const auto used = v.read_source(seam.data(), seam.size());
                if (used != 4 || v.offset != v.loop_start + 2 ||
                    std::memcmp(seam.data(), v.samples.data() + v.end - 2, 2) ||
                    std::memcmp(seam.data() + 2, v.samples.data() + v.loop_start, 2))
                    return cpu.stop(cpu.eip, "Xbox ADPCM loop seam readback mismatch");
                v.offset = initial;
                v.playing = playing;
                log << "Xbox engine ADPCM loop seam matched decoded frames " << v.end / 2 - 1
                    << " -> " << v.loop_start / 2 << ".\n" << std::flush;
            }
            const auto parent = cpu.rd32(settings + 0xb0);
            const bool direct_spatial = !parent && (cpu.rd32(settings + 8) & 0x10) && cpu.rd32(settings + 0x24) == 5;
            if (mono_adpcm && (direct_spatial || (parent && cpu.rd32(settings + 0x24) == 1 && left_bin == 31)))
            {
                const auto parent_client = direct_spatial ? object : cpu.rd32(parent + 0x20);
                const auto parent_settings = direct_spatial ? settings : cpu.rd32(parent + 0x10);
                if (voices.find(parent_client) == voices.end() || cpu.rd32(parent_client + 0x80) != parent_settings)
                    return cpu.stop(cpu.eip, "DirectSound child attached to an unknown mix-in voice");
                const bool spatial = (cpu.rd32(parent_settings + 8) & 0x10) != 0;
                uint8_t bin_count = 0;
                std::array<uint8_t, 8> bins{};
                if (!read_submix_bins(cpu, parent_settings, spatial, bin_count, bins, log))
                    return cpu.stop(cpu.eip, "DirectSound mix-in output bins");
                create_mix_output = !mix_output;
                if (!v.mix_stream)
                {
                    const SDL_AudioSpec source{SDL_AUDIO_S16LE, 1, mix_reference_hz};
                    const SDL_AudioSpec destination{SDL_AUDIO_F32, 1, 48000};
                    v.mix_stream = SDL_CreateAudioStream(&source, &destination);
                    if (!v.mix_stream || !SDL_SetAudioStreamGetCallback(v.mix_stream, supply, &v))
                        throw std::runtime_error(SDL_GetError());
                }
                if (!SDL_ClearAudioStream(v.mix_stream) || !SDL_ClearAudioStream(v.stream))
                    throw std::runtime_error(SDL_GetError());
                v.parent = parent_client;
                auto& mix = submixes[parent_client];
                mix.spatial = spatial;
                mix.bin_count = bin_count;
                mix.bins = bins;
                update_submix(cpu, parent_client, mix, log);
            }
            else if (!v.carrier && !v.speaker_output)
                return cpu.stop(cpu.eip, "DirectSound application voice mix-bin routing");
            cpu.wr32(object + 0x148, 0);
            const unsigned mode = cpu.rd32(object + 0x40) >> 28;
            v.release_frames = v.attack_frames = 0;
            v.envelope_frame = 0;
            v.envelope_level = 1;
            if (mode)
            {
                const auto attack = cpu.rd32(object + 0x1c), decay = cpu.rd32(object + 0x20);
                if (mode != 2 || (attack & 0xfff000) || decay != 0xff000000 || (!v.speaker_output && !v.parent))
                    return cpu.stop(cpu.eip, "DirectSound amplitude envelope shape");
                v.attack_frames = (attack & 0xfff) * 512;
                if (v.attack_frames) v.envelope_level = 0;
            }
            v.paused = false;
            v.playing = true;
            if (v.carrier) log << "DirectSound started a 32-frame looping mix-bin carrier.\n";
            else if (direct_pcm) log << "DirectSound started the original stereo PCM buffer (" << v.samples.size() << " bytes).\n";
            else if (!v.parent) log << "DirectSound started the original " << (v.channels == 1 ? "mono" : "stereo")
                                    << " ADPCM voice (" << v.samples.size() / (2 * v.channels) << " samples).\n";
        }
    }
    // SDL mixes bound streams while holding the device lock. Binding another
    // stream must take that lock only after the voice stream has been unlocked.
    if (create_mix_output)
    {
        const SDL_AudioSpec output{SDL_AUDIO_F32, 2, 48000};
        mix_output = SDL_CreateAudioStream(&output, nullptr);
        if (!mix_output || !SDL_BindAudioStream(device, mix_output)) throw std::runtime_error(SDL_GetError());
    }
    const bool argument = cpu.eip == 0x22b4ed || cpu.eip == 0x22b1f3 || cpu.eip == 0x22b125;
    cpu.r[0] = 0;
    const auto caller = cpu.pop32();
    if (argument) cpu.r[4] += 4;
    return caller;
}

uint32_t XboxAudio::set_headroom(Cpu& cpu)
{
    finish_mix();
    // 0x22745f sends the channel's attenuation shift from the SDK settings
    // to the mixer. Each unit halves the bin amplitude before accumulation.
    const auto index = cpu.rd32(cpu.r[4] + 4);
    if (index >= mixbin_headroom.size()) return cpu.stop(cpu.eip, "DirectSound mix-bin number");
    const auto settings = cpu.rd32(cpu.r[1] + 12);
    mixbin_headroom[index] = cpu.rd8(settings + 16 + index) & 7;
    cpu.r[0] = 0;
    const auto caller = cpu.pop32();
    cpu.r[4] += 4;
    return caller;
}

uint32_t XboxAudio::initialize(Cpu& cpu, std::ostream& log)
{
    if (device) return cpu.stop(cpu.eip, "Reinitializing an active Xbox audio device");
    // The DirectSound object's APU initializer installs the hardware IRQ,
    // configures DMA and resets the mixer. SDL owns the host device clock.
    const SDL_AudioSpec source{SDL_AUDIO_F32, 2, 48000};
    device = SDL_OpenAudioDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &source);
    if (!device)
        throw std::runtime_error(std::string("Opening DirectSound playback on SDL: ") + SDL_GetError());
    SDL_AudioSpec actual{};
    if (!SDL_GetAudioDeviceFormat(device, &actual, nullptr)) throw std::runtime_error(SDL_GetError());
    log << "DirectSound opened SDL playback at " << actual.freq << " Hz, " << actual.channels
        << " channels.\n" << std::flush;
    // APU allocation 4 in 0x22cce0 contains two global notifications and
    // four 16-byte notifications for each of the 256 hardware voice handles.
    constexpr uint32_t descriptor = 0x240db8, bytes = 0x4020;
    const auto notifications = memory.allocate_contiguous(cpu, bytes, 0, UINT32_MAX, 0x4000);
    if (!notifications)
    {
        SDL_CloseAudioDevice(device);
        device = 0;
        cpu.r[0] = 0x8007000e;
        return cpu.pop32();
    }
    cpu.wr32(descriptor, notifications);
    cpu.wr32(descriptor + 4, memory.physical_address(cpu, notifications));
    cpu.wr32(descriptor + 8, bytes);
    cpu.wr32(descriptor + 12, 1);
    cpu.r[0] = 0;
    return cpu.pop32();
}

void XboxAudio::set_paused(bool paused)
{
    if (!device)
    {
        return;
    }
    if (paused)
    {
        SDL_PauseAudioDevice(device);
    }
    else
    {
        SDL_ResumeAudioDevice(device);
    }
}
