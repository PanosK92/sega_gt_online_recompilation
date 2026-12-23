#pragma once
#include <SDL3/SDL.h>
#include "cpu.h"
#include "audio/spatial_audio.h"
#include "audio/wet_processor.h"
#include "audio/wet_hrtf.h"
#include "audio/echo_processor.h"
#include <atomic>
#include <exception>
#include <iosfwd>
#include <map>
#include <deque>
#include <array>
#include <memory>
#include <thread>
#include <vector>

class XboxVirtualMemory;
class XboxAudio
{
    XboxVirtualMemory& memory;
    const std::vector<PageFunction>& pages;
    SDL_AudioDeviceID device = 0;
    // Raw decoded image for deferred writes and a separately addressable live image.
    uint32_t effect_image = 0, live_image = 0, effect_table = 0;
    uint32_t state_begin = 0, state_end = 0;
    bool reported_listener = false;
    bool reported_adpcm = false;
    uint32_t dirty_begin = UINT32_MAX, dirty_end = 0;
    std::array<uint8_t, 32> mixbin_headroom{};
    struct PacketStream
    {
        struct Packet { uint32_t node; uint64_t end; };
        SDL_AudioStream* output = nullptr;
        std::deque<Packet> packets;
        uint64_t submitted = 0;
        float gain = 1.f;
        bool paused = false;
        bool measured_signal = false;
        ~PacketStream() { if (output) SDL_DestroyAudioStream(output); }
    };
    std::map<uint32_t, PacketStream> packet_streams;
    std::deque<uint32_t> completed_streams;
    void collect_stream_packets(Cpu& cpu, std::ostream& log);
    bool reported_packet = false, reported_completion = false;
    struct Voice
    {
        SDL_AudioStream* stream = nullptr;
        std::vector<uint8_t> samples;
        size_t offset = 0, play_start = 0, end = 0, loop_start = 0;
        SDL_AudioStream* mix_stream = nullptr;
        std::array<float, 8 * 32> mix_samples;
        float mix_gain = 1.f, mix_rate = 1.f;
        uint32_t parent = 0;
        uint32_t pcm_source = 0, pcm_bytes = 0;
        size_t pcm_fresh_bytes = 0;
        float pcm_stall_gain = 1.f;
        std::array<uint8_t, 2> speakers{};
        std::array<float, 2> speaker_gain{};
        float speaker_rate = 1.f;
        uint8_t channels = 0;
        bool adpcm = false, carrier = false, speaker_output = false;
        bool reported_pcm = false;
        bool playing = false, paused = false, loop = false;
        unsigned attack_frames = 0, release_frames = 0;
        double envelope_frame = 0, output_frames_per_source = 1;
        float envelope_level = 1, release_level = 1;
        float advance_envelope(double output_frames);
        uint32_t position_bytes() const;
        const uint8_t* take_source(size_t bytes);
        size_t read_source(uint8_t* out, size_t wanted);
        ~Voice()
        {
            if (stream) SDL_DestroyAudioStream(stream);
            if (mix_stream) SDL_DestroyAudioStream(mix_stream);
        }
    };
    std::map<uint32_t, std::unique_ptr<Voice>> voices;
    struct Submix
    {
        bool spatial = false, fed = false;
        uint8_t bin_count = 0;
        std::array<uint8_t, 8> bins{};
        sgt::host::SpatialPlayback filter;
        std::array<float, 8> gain{};
        std::array<float, 32> mono{};
    };
    std::map<uint32_t, Submix> submixes;
    struct MixSource
    {
        Voice* voice;
        Submix* bus;
        unsigned block = 0, blocks = 0;
        bool primed = false;
    };
    const bool single_block_audio = SDL_getenv("SGT_SINGLE_BLOCK_AUDIO") != nullptr;
    std::vector<MixSource> mix_sources;
    SDL_AudioStream* mix_output = nullptr;
    std::unique_ptr<sgt::host::WetProcessor> reverb;
    std::array<uint32_t, 66> listener_words{};
    sgt::host::WetHrtf wet_hrtf;
    sgt::host::EchoProcessor echo;
    std::array<sgt::host::EchoProcessor, 2> front_delay;
    bool reported_submix = false;
    // Guest effect words sampled with the voice settings on the game thread.
    struct MixJob
    {
        int queued_frames = 0;
        std::array<std::array<int32_t, 2>, 2> front_gains{};
        std::array<int32_t, 2> delay_gains{};
        int32_t echo_gain = 0, center_gain = 0, private572_gain = 0;
    };
    enum MixState : uint32_t { mix_idle, mix_pending, mix_exit };
    const bool threaded_mix = SDL_getenv("SGT_SINGLE_THREAD_AUDIO") == nullptr;
    MixJob mix_job;
    std::atomic<uint32_t> mix_state{mix_idle};
    std::exception_ptr mix_error;
    std::thread mix_thread;
    bool mix_audible = false;
    int64_t mix_deadline = 0;
    void start_mix();
    void finish_mix();
    void mix_blocks(Cpu* checks, std::ostream* log);
    bool verify_loop_pull = SDL_getenv("SGT_PROFILE_RACE") || SDL_getenv("SGT_VERIFY_GEOMETRY");
    const bool check_voice_registers = SDL_getenv("SGT_VERIFY_VOICE_REGISTERS") != nullptr;
    bool check_spatial_block = SDL_getenv("SGT_VERIFY_GEOMETRY") != nullptr;
    bool verified_hrtf_records = false;
    bool verified_voice_environment = false, verified_spatial_voice = false, verified_spatial_position = false;
    void update_submix(Cpu& cpu, uint32_t client, Submix& mix, std::ostream& log);
    bool prepare_submixes(Cpu& cpu, std::ostream& log);
    std::array<uint16_t, 8> voice_attenuation(Cpu& cpu, uint32_t client, int* pitch = nullptr) const;
    static void SDLCALL supply(void* user, SDL_AudioStream* stream, int additional, int total);
public:
    XboxAudio(XboxVirtualMemory& memory, const std::vector<PageFunction>& pages) : memory(memory), pages(pages) {}
    ~XboxAudio();
    uint32_t initialize(Cpu& cpu, std::ostream& log);
    uint32_t set_headroom(Cpu& cpu);
    void refresh_pcm(Cpu& cpu, std::ostream& log, int64_t now);
    bool mix_due(int64_t now) const { return mix_deadline && now >= mix_deadline; }
    void mix_pending_blocks(Cpu& cpu, std::ostream& log);
    void release_pool(Cpu& cpu, uint32_t base, uint32_t size, std::ostream& log);
    bool has_stream_completion() const { return !completed_streams.empty(); }
    void enter_stream_completion(Cpu& cpu, uint32_t return_pc);
    uint32_t stream(Cpu& cpu, std::ostream& log);
    uint32_t buffer(Cpu& cpu, std::ostream& log);
    uint32_t effect_data(Cpu& cpu, std::ostream& log);
    uint32_t download_effects(Cpu& cpu, std::ostream& log);
    void set_paused(bool paused);
};
