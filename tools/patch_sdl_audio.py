"""Keep muted Sega GT engine voices in phase without filtering silent output."""

from pathlib import Path
import sys

source = Path(sys.argv[1]) / "src/audio/SDL_audiocvt.c"
original = source.read_text(encoding="utf-8")
anchor = "    // adjust gain either before resampling or after, depending on which point has less"
fast_path = """    // Sega GT's private mono streams keep running at zero gain. Read the
    // same source window, including both pads, to preserve the queue and
    // history for the first audible sample. SDL_ResampleAudio advances a
    // 32.32 source position once per output frame.
    if (gain == 0.0f && src_format == SDL_AUDIO_S16LE && dst_format == SDL_AUDIO_F32 &&
        src_channels == 1 && dst_channels == 1 && src_spec->freq == 12000 && dst_spec->freq == 48000) {
        if (!SDL_ReadFromAudioQueue(stream->queue, NULL, src_format, 1, NULL,
                                    padding_frames, input_frames, padding_frames, work_buffer, 1.0f)) {
            return SDL_SetError("Not enough data in queue (resample)");
        }
        stream->resample_offset += output_frames * resample_rate - ((Sint64)input_frames << 32);
        SDL_memset(buf, 0, (size_t)output_frames * sizeof(float));
        return true;
    }

"""

if fast_path not in original:
    if original.count(anchor) != 1:
        raise SystemExit("Expected the SDL 3.4.16 resampler gain calculation")
    source.write_text(original.replace(anchor, fast_path + anchor), encoding="utf-8")
