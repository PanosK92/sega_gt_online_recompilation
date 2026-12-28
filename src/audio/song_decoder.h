#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>

namespace sgt::host
{
// Decodes one MP3, FLAC, Ogg Vorbis or WAV file to 16-bit mono or stereo PCM.
class SongDecoder
{
public:
    static std::unique_ptr<SongDecoder> open(const std::filesystem::path& path);
    virtual ~SongDecoder() = default;
    // Returns fewer frames than requested only at the end of the song.
    size_t read(int16_t* output, size_t frames);
    virtual bool rewind() = 0;
    unsigned channels() const { return source_channels == 1 ? 1 : 2; }
    unsigned rate() const { return sample_rate; }

protected:
    virtual size_t decode(int16_t* output, size_t frames) = 0;
    unsigned source_channels = 0, sample_rate = 0;
};
}
