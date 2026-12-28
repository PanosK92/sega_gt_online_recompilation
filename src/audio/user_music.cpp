#include "audio/user_music.h"
#include "audio/music_folder.h"
#include "audio/song_decoder.h"
#include "recompilation_launcher.h"
#include "xbox/files.h"
#include "xbox/memory.h"
#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <ostream>
#include <vector>

// The game lists soundtracks with the XDK's XFindFirst/NextSoundtrack and XGetSoundtrackSongInfo, opens a song
// with XOpenSoundtrackSong and plays it through a WMA decoder object. These services answer the same calls from
// music/, so the original menu, playlist, shuffle and DirectSound stream stay in charge.
namespace
{
constexpr uint32_t invalid_handle = 0xffffffffu;
constexpr uint32_t original_wma_decoder = 0x241b4b;
constexpr uint32_t output_size = 2048;

// Guest addresses for the decoder's methods. They sit in the unused end of the XBE header, where there is no code.
enum Method : uint32_t
{
    add_ref,
    release,
    get_info,
    get_status,
    process,
    discontinuity,
    flush,
    seek,
    get_length,
    do_work,
    method_count
};
constexpr uint32_t method_address(uint32_t method) { return 0x10f00u + method * 16; }

struct Song
{
    std::filesystem::path path;
    bool wma = false, unplayable = false;
};

struct Album
{
    std::u16string name;
    uint32_t first = 0, count = 0;
};

struct Playback
{
    std::unique_ptr<sgt::host::SongDecoder> song;
    uint32_t references = 1;
    bool rewound = false;
};

struct UserMusic
{
    XboxVirtualMemory* memory = nullptr;
    std::vector<Album> albums;
    std::vector<Song> songs;
    size_t next_album = 0;
    uint32_t vtable = 0;
    std::map<uint32_t, std::unique_ptr<sgt::host::SongDecoder>> opened; // By file handle, until the game asks for a decoder.
    std::map<uint32_t, Playback> playing;                               // By guest object.
};
UserMusic music;

uint32_t finish(Cpu& cpu, uint32_t result, uint32_t arguments)
{
    cpu.r[0] = result;
    const uint32_t target = cpu.pop32();
    cpu.r[4] += arguments * 4;
    return target;
}

uint32_t argument(Cpu& cpu, uint32_t index) { return cpu.rd32(cpu.r[4] + 4 + index * 4); }

void write_name(Cpu& cpu, uint32_t address, const std::u16string& name)
{
    constexpr size_t characters = 32;
    const size_t length = (std::min)(name.size(), characters - 1);
    for (size_t i = 0; i < characters; ++i) cpu.wr16(uint32_t(address + i * 2), i < length ? uint16_t(name[i]) : 0);
}

void write_album(Cpu& cpu, uint32_t entry)
{
    const auto& album = music.albums[music.next_album];
    cpu.wr32(entry, uint32_t(music.next_album));
    cpu.wr32(entry + 4, album.count);
    cpu.wr32(entry + 8, 0); // Length in ms. The game stores it but never reads it.
    write_name(cpu, entry + 12, album.name);
    ++music.next_album;
}

// XFindFirstSoundtrack. The entry doubles as the search handle: its first word is a small album number, which
// XFindClose (0x188a13) does not recognise and therefore leaves alone.
uint32_t find_first(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t entry = argument(cpu, 0);
    music.next_album = 0;
    write_album(cpu, entry);
    return finish(cpu, entry, 1);
}

uint32_t find_next(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const bool found = music.next_album < music.albums.size();
    if (found) write_album(cpu, argument(cpu, 1));
    return finish(cpu, found, 2);
}

uint32_t song_info(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t album = argument(cpu, 0), index = argument(cpu, 1);
    if (album >= music.albums.size() || index >= music.albums[album].count) return finish(cpu, 0, 6);
    const uint32_t song = music.albums[album].first + index;
    cpu.wr32(argument(cpu, 2), song);
    cpu.wr32(argument(cpu, 3), 0);
    write_name(cpu, argument(cpu, 4), music.songs[song].path.stem().u16string());
    return finish(cpu, 1, 6);
}

uint32_t open_song(Cpu& cpu, XboxFiles& files, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream& log)
{
    const uint32_t id = argument(cpu, 0);
    if (id >= music.songs.size() || music.songs[id].unplayable) return finish(cpu, invalid_handle, 2);
    auto& song = music.songs[id];
    const auto name = recompilation_launcher::utf8(song.path.filename().wstring());
    auto decoder = song.wma ? nullptr : sgt::host::SongDecoder::open(song.path);
    // The playlist skips to its next song when one fails to open.
    const uint32_t handle = song.wma || decoder ? files.open_host_file(song.path) : invalid_handle;
    if (handle == invalid_handle)
    {
        song.unplayable = true;
        log << "Cannot play " << name << "; skipping it.\n" << std::flush;
        return finish(cpu, invalid_handle, 2);
    }
    log << "Playing " << name;
    if (decoder) log << " at " << decoder->rate() << " Hz, " << decoder->channels() << " channels";
    log << ".\n" << std::flush;
    if (decoder) music.opened[handle] = std::move(decoder);
    return finish(cpu, handle, 2);
}

// XWmaCreateInPlaceDecoder's file variant: (name, handle, async, lookahead, packets, yield, WAVEFORMATEX* out, object** out).
uint32_t create_decoder(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const auto found = music.opened.find(argument(cpu, 1));
    if (found == music.opened.end()) return original_wma_decoder;
    auto song = std::move(found->second);
    music.opened.erase(found);
    if (!music.vtable)
    {
        music.vtable = music.memory->allocate_pool(cpu, method_count * 4);
        for (uint32_t method = 0; method < method_count; ++method) cpu.wr32(music.vtable + method * 4, method_address(method));
    }
    const uint32_t object = music.memory->allocate_pool(cpu, 16);
    cpu.wr32(object, music.vtable);

    const uint32_t format = argument(cpu, 6), block = song->channels() * 2;
    cpu.wr16(format, 1);
    cpu.wr16(format + 2, uint16_t(song->channels()));
    cpu.wr32(format + 4, song->rate());
    cpu.wr32(format + 8, song->rate() * block);
    cpu.wr16(format + 12, uint16_t(block));
    cpu.wr16(format + 14, 16);
    cpu.wr16(format + 16, 0);
    cpu.wr32(argument(cpu, 7), object);
    music.playing[object].song = std::move(song);
    return finish(cpu, 0, 8);
}

Playback& playback(Cpu& cpu)
{
    const auto found = music.playing.find(argument(cpu, 0));
    if (found == music.playing.end()) cpu.stop(cpu.eip, "User music call on a released decoder");
    return found->second;
}

uint32_t song_add_ref(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    return finish(cpu, ++playback(cpu).references, 1);
}

uint32_t song_release(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t left = --playback(cpu).references;
    if (!left)
    {
        const uint32_t object = argument(cpu, 0);
        music.playing.erase(object);
        music.memory->free_pool(cpu, object);
    }
    return finish(cpu, left, 1);
}

uint32_t song_get_info(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    const uint32_t info = argument(cpu, 1);
    cpu.wr32(info, 3);
    cpu.wr32(info + 4, 0);
    cpu.wr32(info + 8, output_size);
    cpu.wr32(info + 12, 0);
    return finish(cpu, 0, 2);
}

uint32_t song_process(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    auto& state = playback(cpu);
    const uint32_t packet = argument(cpu, 2);
    const uint32_t buffer = cpu.rd32(packet), size = cpu.rd32(packet + 4), completed = cpu.rd32(packet + 8);
    const uint32_t block = state.song->channels() * 2;
    std::vector<int16_t> pcm(size / 2);
    uint32_t bytes = uint32_t(state.song->read(pcm.data(), size / block)) * block;
    // A looping song that stops decoding right after a rewind (its file was deleted, say) plays silence instead
    // of keeping the game's fill loop spinning.
    if (!bytes && state.rewound) bytes = size;
    state.rewound = false;
    if (bytes)
    {
        xbox_prepare_guest_memory(cpu, buffer, bytes, true);
        std::memcpy(cpu.host(buffer), pcm.data(), bytes);
    }
    if (completed) cpu.wr32(completed, bytes);
    return finish(cpu, 0, 3);
}

uint32_t song_discontinuity(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    return finish(cpu, 0, 1);
}

uint32_t song_flush(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    auto& state = playback(cpu);
    state.song->rewind();
    state.rewound = true;
    return finish(cpu, 0, 1);
}

uint32_t song_unused(Cpu& cpu, XboxFiles&, XboxGraphics*, XboxInput*, XboxAudio&, std::ostream&)
{
    return cpu.stop(cpu.eip, "User music decoder method has no native implementation yet");
}
}

void install_user_music(XboxVirtualMemory& memory, void (*add_service)(void* context, uint32_t address, XboxPlatformService service),
                        void* context, std::ostream& log)
{
    music = {};
    music.memory = &memory;
    for (auto& album : sgt::host::scan_music_folder())
    {
        music.albums.push_back({std::move(album.name), uint32_t(music.songs.size()), uint32_t(album.songs.size())});
        for (auto& path : album.songs)
        {
            const auto extension = path.extension().u16string();
            const bool wma = extension.size() == 4 && (extension[1] | 32) == u'w' && (extension[2] | 32) == u'm' && (extension[3] | 32) == u'a';
            music.songs.push_back({std::move(path), wma});
        }
    }
    if (music.songs.empty()) return;
    log << "Music folder: " << music.songs.size() << " songs in " << music.albums.size() << " albums.\n" << std::flush;
    add_service(context, 0x18af1b, find_first);
    add_service(context, 0x18aefc, find_next);
    add_service(context, 0x18afd2, song_info);
    add_service(context, 0x18b1fa, open_song);
    add_service(context, 0x241bc1, create_decoder);
    constexpr XboxPlatformService methods[method_count]{song_add_ref, song_release, song_get_info, song_unused, song_process,
                                                        song_discontinuity, song_flush, song_unused, song_unused, song_unused};
    for (uint32_t method = 0; method < method_count; ++method) add_service(context, method_address(method), methods[method]);
}
