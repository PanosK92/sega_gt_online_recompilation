#include "audio/song_decoder.h"
#include <algorithm>
#include <cstdio>
#include <vector>
#ifdef _MSC_VER
#pragma warning(push, 0)
#pragma warning(disable : 4244 4245 4456 4457 4701 4703)
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wall"
#pragma GCC diagnostic ignored "-Wextra"
#endif
#define DR_MP3_IMPLEMENTATION
#include "../third_party/audio_decoders/dr_mp3.h"
#define DR_FLAC_IMPLEMENTATION
#include "../third_party/audio_decoders/dr_flac.h"
#define DR_WAV_IMPLEMENTATION
#include "../third_party/audio_decoders/dr_wav.h"
#define STB_VORBIS_NO_PUSHDATA_API
#include "../third_party/audio_decoders/stb_vorbis.c"
// stb_vorbis leaves its channel masks defined.
#undef L
#undef C
#undef R

namespace sgt::host
{
namespace
{
#ifdef _WIN32
#define SGT_OPEN_SONG(function) function##_w
#else
#define SGT_OPEN_SONG(function) function
#endif

class FlacSong : public SongDecoder
{
    std::unique_ptr<drflac, decltype(&drflac_close)> song;

public:
    explicit FlacSong(const std::filesystem::path& path)
        : song(SGT_OPEN_SONG(drflac_open_file)(path.c_str(), nullptr), drflac_close)
    {
        if (!song) return;
        source_channels = song->channels;
        sample_rate = song->sampleRate;
    }
    size_t decode(int16_t* output, size_t frames) override { return size_t(drflac_read_pcm_frames_s16(song.get(), frames, output)); }
    bool rewind() override { return drflac_seek_to_pcm_frame(song.get(), 0); }
};

class WavSong : public SongDecoder
{
    drwav song{};
    bool opened;

public:
    explicit WavSong(const std::filesystem::path& path) : opened(SGT_OPEN_SONG(drwav_init_file)(&song, path.c_str(), nullptr))
    {
        if (!opened) return;
        source_channels = song.channels;
        sample_rate = song.sampleRate;
    }
    ~WavSong() override { if (opened) drwav_uninit(&song); }
    size_t decode(int16_t* output, size_t frames) override { return size_t(drwav_read_pcm_frames_s16(&song, frames, output)); }
    bool rewind() override { return drwav_seek_to_pcm_frame(&song, 0); }
};

class VorbisSong : public SongDecoder
{
    std::unique_ptr<stb_vorbis, decltype(&stb_vorbis_close)> song{nullptr, stb_vorbis_close};

public:
    explicit VorbisSong(const std::filesystem::path& path)
    {
#ifdef _WIN32
        FILE* file = _wfopen(path.c_str(), L"rb");
#else
        FILE* file = std::fopen(path.c_str(), "rb");
#endif
        if (!file) return;
        song.reset(stb_vorbis_open_file(file, 1, nullptr, nullptr));
        if (!song)
        {
            std::fclose(file);
            return;
        }
        const auto info = stb_vorbis_get_info(song.get());
        // stb_vorbis mixes surround down to stereo itself.
        source_channels = unsigned((std::min)(info.channels, 2));
        sample_rate = info.sample_rate;
    }
    size_t decode(int16_t* output, size_t frames) override
    {
        return size_t(stb_vorbis_get_samples_short_interleaved(song.get(), int(source_channels), output, int(frames * source_channels)));
    }
    bool rewind() override { return stb_vorbis_seek_start(song.get()) != 0; }
};

class Mp3Song : public SongDecoder
{
    drmp3 song{};
    bool opened;

public:
    explicit Mp3Song(const std::filesystem::path& path) : opened(SGT_OPEN_SONG(drmp3_init_file)(&song, path.c_str(), nullptr))
    {
        if (!opened) return;
        source_channels = song.channels;
        sample_rate = song.sampleRate;
    }
    ~Mp3Song() override { if (opened) drmp3_uninit(&song); }
    size_t decode(int16_t* output, size_t frames) override { return size_t(drmp3_read_pcm_frames_s16(&song, frames, output)); }
    bool rewind() override { return drmp3_seek_to_pcm_frame(&song, 0); }
};
}
#ifdef _MSC_VER
#pragma warning(pop)
#else
#pragma GCC diagnostic pop
#endif

size_t SongDecoder::read(int16_t* output, size_t frames)
{
    if (source_channels <= 2) return decode(output, frames);
    std::vector<int16_t> source(frames * source_channels);
    const size_t count = decode(source.data(), frames);
    // WAV and FLAC share the front left, front right, center, LFE, back order from six channels up.
    const unsigned n = source_channels;
    const int center = n == 4 ? -1 : 2;
    const int back = n == 3 ? -1 : n >= 6 ? 4 : n - 2;
    for (size_t i = 0; i < count; ++i)
    {
        const int16_t* in = source.data() + i * n;
        for (int side = 0; side < 2; ++side)
        {
            float mix = in[side];
            if (center >= 0) mix += in[center] * 0.7071f;
            if (back >= 0) mix += in[back + side] * 0.7071f;
            output[i * 2 + side] = int16_t(mix / 2.4142f);
        }
    }
    return count;
}

std::unique_ptr<SongDecoder> SongDecoder::open(const std::filesystem::path& path)
{
    const auto usable = [](std::unique_ptr<SongDecoder> song) -> std::unique_ptr<SongDecoder>
    {
        // Xbox stream limits. A song that yields nothing would keep the game's fill loop at 0x61386 spinning.
        int16_t frame[2];
        if (!song->source_channels || song->source_channels > 8 || !song->sample_rate || song->sample_rate > 192000 ||
            !song->read(frame, 1) || !song->rewind())
            return nullptr;
        return song;
    };
    // These three have real signatures, so a wrong extension does not matter. MP3 has none and could
    // "play" any other file as noise.
    if (auto song = usable(std::make_unique<FlacSong>(path))) return song;
    if (auto song = usable(std::make_unique<WavSong>(path))) return song;
    if (auto song = usable(std::make_unique<VorbisSong>(path))) return song;
    const auto extension = path.extension().u16string();
    if (extension == u".mp3" || extension == u".MP3" || extension == u".Mp3") return usable(std::make_unique<Mp3Song>(path));
    return nullptr;
}
}
