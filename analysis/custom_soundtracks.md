# Custom soundtracks

The original reads soundtracks the Xbox dashboard ripped to `TDATA/FFFE0000/MUSIC` (`ST.DB` plus WMA files).
The port answers the same calls from `music/` beside the executable. With no songs there, it registers nothing and
the original path runs unchanged. Code: `src/audio/user_music.cpp`, `music_folder.cpp`, `song_decoder.cpp`.

| Address (EU) | Role |
| :--- | :--- |
| `0x18af1b` / `0x18aefc` | Find first / next soundtrack |
| `0x18afd2` | Song id, length and name by album and index |
| `0x18b1fa` | Open a song, returns a file handle |
| `0x188a13` | Find close. Ignores handles whose first word is not a known magic |
| `0x241bc1` | WMA decoder factory, jumps to `0x241b4b` |
| `0x15f810` | Album scan into the table at `0x59eb30` (0x400 songs) |
| `0x15f460` | Playlist thread: order, shuffle, skips songs that fail to open |
| `0x61480` / `0x61340` | Player open / fill one buffer |
| `0x15c020` | Change BGM panel |

- Album entry, stride `0x7c`: `+0` id, `+4` song count, `+8` length, `+0xc` 32-character name, `+0x70` index, `+0x78` songs.
- Song record, 16 bytes: file handle, player index, song id, length. The game never reads either length.
- Decoder methods the player uses: `+4` Release, `+8` GetInfo, `+0x10` Process, `+0x18` Flush (rewind).
- Process reports bytes written. Fewer than asked means the song ended. A looping song that always reports 0 would
  hang the fill loop at `0x61386`, so files that decode nothing are rejected when opened.
