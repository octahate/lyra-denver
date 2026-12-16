# Lyra on Denver KMP-284RO

This directory builds the native Lyra music app and an offline Game 4 firmware image for the Denver KMP-284RO. The USB emulator is a separate build path.

## Build components

From this directory:

```sh
sh build_toolchain.sh
sh build_runtime.sh
make check native-gui-objects game4-review
make game4-installer
```

The isolated compiler uses GNU GCC 14.3 and binutils 2.44 with the Denver little-endian OpenRISC changes in `configure_denver_abi.py`. It expects macOS developer tools and Homebrew GMP, MPFR and MPC. The LVGL build uses CMake and Ninja. The runtime build installs little-endian Newlib, libgcc and libstdc++ in the isolated toolchain. The flash packer uses Homebrew LZ4 when available and otherwise stores the payload uncompressed.

The build checks instruction byte order, the ELF no-delay flag, and that branches and calls have an explicit NOP. Denver's PIC prologue accounts for its return register pointing four bytes past a call. The flash packer accepts only self-contained OpenRISC position-independent ELF images with relative relocations. The build writes the app to `build/lyra-game4.elf` and the offline image to `build/denver-lyra-game4-review.bin`.

## Native platform pieces

- `denver_board.c` adapts the stock LCD, touch state and tick counter. It keeps Lyra's 320 × 480 logical canvas and fits it into Denver's 240 × 320 display with VU chroma order. LVGL adjusts its strip buffer to the free heap and converts directly into Denver's three LCD buffers.
- `denver_lvgl.cpp` attaches LVGL to the display and touch bindings. The capacitive Back key closes an open dialog first, navigates inside Lyra, and requests launcher exit on Lyra's home screen. LVGL uses a 44 KiB pool in the app allocation for widgets and the keyboard because Denver's stock heap uses a fixed list of descriptors for separate allocations.
- `denver_sd.c` wraps stock file I/O and the FatFs directory routines used by Denver's music player. File paths remain relative to the physical card. FatFs names may need OEM-to-UTF-8 conversion for display.
- `denver_audio.c` uses the stock MP3 decoder and sizes its 6–16 frame ring to the stock heap. It supports seeking while playing or paused. It aligns the byte estimate to consecutive MP3 frames and resets the stock decoder on the open file. Seek estimates use a Xing table when available and a linear byte estimate otherwise. Xing, Info, and VBRI frame counts supply duration when present. It restores the stock DAC callback and gain on exit.
- `lyra_denver_audio.cpp` implements Lyra's playback interface. MP3, integer PCM WAV, AIFF, uncompressed AIFC and native FLAC share pause/resume, volume and end-of-track handling. The PCM path streams at the stock DAC's 8, 11.025, 12, 16, 22.05, 24, 32, 44.1 and 48 kHz rates and converts to 16-bit mono for output. FLAC supports mono and stereo up to 24 bits with known sample counts and blocks up to 4,608 samples. Seeking an active PCM stream resets its DMA queue and reuses its open SD file and buffer. Seeking while paused records the position for resume.
- The ALAC decoder loads on demand from flash. It supports mono and stereo 16-bit Apple Lossless in nonfragmented M4A at the same DAC rates. A RAM test needs the matching ALAC capsule already on the device. AAC inside M4A is unsupported.
- Lyra's five-band equalizer uses fixed-point peaking filters at 60 Hz, 250 Hz, 1 kHz, 4 kHz and 16 kHz. Flat leaves PCM untouched, and bands above a track's usable range are bypassed. Denver applies changes as new PCM enters the output queue. The stock MP3 decoder primes its first output before the equalizer callback attaches.
- An opt-in RAM test saves volume, maximum volume, the equalizer preset, and custom band values to two checksummed records in the card root. Each save updates the inactive record and verifies it by reopening the file. The default RAM test leaves settings in memory. The installed launcher saves settings and queue state.
- The same RAM test saves the queue's order, repeated tracks, selection, and elapsed position. It stores card paths so a fresh catalog can assign different track IDs. Open Now Playing after the scan to restore playback paused. Queue snapshots rotate across `LYRAQUE0.DAT` through `LYRAQUE2.DAT`, and clearing the queue records an empty snapshot.
- `lyra_denver_catalog.cpp` builds the native index from the physical card a few directory entries at a time. It preserves short FAT paths and lists folders without rereading the card during navigation. One heap block holds up to 256 tracks, 128 folders, and 64 groups per metadata category, with a shared 12 KiB name budget. A second scan reads one file per update. It checks the first 1 KiB of MP3 files for ID3v2.3/v2.4 text frames and falls back to ID3v1 for missing title, artist and album tags. Titles fall back to filenames when tags are unavailable. The library groups tagged tracks by artist, album, genre and year. Search covers songs, artists, albums and songs within playlists. The existing playlist screens support Favorites and four named playlists. Playlists and play history last until a successful rescan or app exit. Search and playlist names use Lyra's English keyboard. Persistence still needs wiring.
- Browse Folders can open up to 32 discovered `.m3u` or `.m3u8` files. It uses Lyra's portable playlist reader and preserves file order and repeated songs. Relative paths, card-root paths and ASCII FAT long names resolve to Denver's openable aliases. Indexed tracks reuse their catalog records. Tracks outside the index use a separate 4 KiB path budget and remain available to the current session's queue.
- `denver_runtime.c` connects Newlib allocations and read-only SD file I/O to the stock firmware. `lyra_denver_sd.cpp` binds the upstream SD interface to that read-only I/O. `lyra_denver_entry.cpp` owns service startup, the LVGL loop and exit cleanup.
- `native-gui-objects` compiles the upstream Standard home, library, folders, queue, track details, and Now Playing screens for Denver. Denver currently builds the English string catalog and a subset of 373 original Lyra glyphs with identical bitmaps and metrics. Tap the artwork to show timed `.LRC`, plain `.TXT`, or embedded MP3 lyrics. For sidecars, use the same filename stem as the track, such as `SONG.MP3` and `SONG.LRC`. Timed lyrics show the current cue and plain lyrics page using the arrow controls. The panel reads up to 4 KiB and indexes up to 128 cues.
- `game_entry.c` uses verified zero-filled flash at `0x7FE88`. The hook inside Game 4 calls it after the original display setup and returns through the stock epilogue. The loader reads the app from the erased flash area, validates and relocates it, and starts it on a private 16 KiB stack. The same stack switch restores the stock stack on return, then the loader frees the app allocation.
- `pack_flash.py` preserves both Game 4 dispatch entries. Denver's pre-game and post-game routines compare the callback address with the original Game 4 address. The 16-byte hook skips Game 4's private work buffer and loop while preserving that identity. After Lyra returns, a trampoline frees the stock game background and skips Game Over before the stock launcher restores the menu. Other games use the original post-game callback. The review image carries the original stock updater version.

## Verification and remaining work

The linked app passes the Denver instruction audit. The packed image preserves stock bytes outside the Game 4 hook and reserved loader and app areas. A no-delay instruction simulation checked both Game 4 loaders, relocation at two heap addresses, and return to the stock menu on success, corrupt payload, and allocation failure.

A second simulation ran the compiled OpenRISC Lyra app from the packed image with Denver hardware calls modeled. It drew frames, handled touch navigation, selected the expected MP3 path from one-song and 256-song FAT catalogs, handled a rocker change, serviced the decoder, and returned through stock cleanup. The decoder output and execution timing remain hardware checks. The 256-song run used about 134 KB of dynamic heap in the model, including the decoder's four allocations and display strip. See `build/native-game4-target-app.log`.

The app requires about 623 KB of load memory, including its LVGL pool, and reserves a 16 KiB stack. A 256-track playback simulation using the 752,832-byte block measured in USB mode used 109,696 additional bytes from the stock heap. The available memory in the stock game-launch context still needs checking. The device still needs to verify native startup, sustained playback through speaker and headphones, and Back to the stock launcher. The offline image retains the stock updater version while recovery remains unverified.

The factory-updater candidate is `build/installer-unverified/DestBin.bin`. It adds the `Ax3295B-LY35` version in the original 12-byte resource 132. Every other byte matches the review image. The installed launcher filters the stock capacitive Back release and hold events (30 and 31) for 500 ms after Lyra returns to Denver. The filter runs after the stock queue has delivered an event. A USB RAM launch bypasses this installed exit path.

The stock wallpaper slots use blue and black crops of Lyra's [Neon Sky artwork](../lyra-firmware/graphics/neon_sky_city_lists.png) and three Unsplash photos [city](https://images.unsplash.com/photo-1588312744377-2adfb7b8578a), [orbit](https://images.unsplash.com/photo-1446776811953-b23d57bd21aa), and [mountains](https://images.unsplash.com/photo-1519681393784-d120267933ba). Stock controls use a quieter treatment of Neon Sky. The ABC icon and label are hidden and the touch handler skips its launch while preserving the carousel positions. Source Han Sans SC supplies the basic Latin characters in the stock menu bitmap font. `assets/system_theme.zip` is produced by `generate_system_theme.py` with Pillow. The patcher keeps the stock resource addresses and writes each JPEG's actual length to the resource table.

The stock Settings lists use Lyra's navy and cyan colors through palette resources 125 and 126. Other stock widgets that reference those same indices inherit the palette. The palette patch retains the original opacity flags and widget geometry.

Stock launcher labels use white, as do the labels baked into the themed menus. Settings lists retain white text over a dark blue selection. The installed Music exit requests the stock display reset directly, bypassing the Game Over drawing and sound while still releasing the launcher buffer.

The USB host event opens Denver's USB Mass Storage mode directly. The connected screen shows “Connected” and “Charging”. In USB Device mode, the stock event timer turns off the backlight after 10 seconds and stops drawing charge frames. USB and charging remain active. Lyra shows the stock voltage buckets as battery bars. Actual playback runtime on a full charge is still a device measurement.

If an initialized SD card stops responding, the installed app stops playback and returns to Denver's main menu without a final save to the missing card. During playback and scanning it observes the stock controller's failure state. When idle or paused it checks sector zero with a read-only operation every two seconds.

An instruction simulation ran the original updater, resource lookup, and version comparison against the candidate with SD and NOR flash modeled in memory. It programmed every byte, wrote the initial 512-byte boot block last, and verified all 8 MiB. The sector-erase fallback, readback failure, and stock restore from a bootable candidate also behaved as expected. See `build/native-game4-updater-simulation.log`.

The stock updater calls a full-chip erase. It compares the 12-byte version read from the SD card as a NUL-terminated string. In the simulation, a same-version review image took the erase branch when the next byte in the read buffer was nonzero. The review filename is important. The verified stock dump and `DestBin_stock_restore.bin` contain identical bytes, and the SD updater itself requires a bootable device. The chip maker's [AX3295B description](https://en.jrxchip.com/product/10.html) does not document a boot-independent USB recovery procedure for this device.

### Run the linked app on Denver

Stop the USB emulator and connect the Denver in USB storage mode. From the project root, run:

```sh
sudo denver_hardware_lab_04_3/.venv/bin/python3 -B denver_lyra_native/verify_game4_ram.py --usb
```

The command unmounts the verified Denver disk and copies the app from the review build to allocated RAM. After Lyra appears, play an SD track from **Music Library → Songs**, listen through the speaker and headphones, and try both volume rockers. Press capacitive Back until you reach Lyra's home screen, then press it once more to exit. The USB callback allows three minutes by default. If it times out, power-cycle the Denver before retrying.

The timestamped `*-game4-ram.jsonl` report in `denver_lyra_usb/results` records the firmware fingerprints, heap sizes, RAM readback, startup, indexing, playback status, exit and cleanup. With `--interactive-steps`, it samples seek requests with their target, format, pause state, and return code. The MP3 diagnostics record the last startup failure, how often the refill loop found an empty queue, and the longest gap between calls while playing. Confirm audio quality by listening on the device.

Before launch, the script reads the stock boot header and version directly from SPI flash and samples the chip's JEDEC ID twice. The ID helps identify the chip for recovery planning. It verifies that a short function can execute from the app's RAM allocation and return the expected stack pointer through the same stack switch as the flash loader. After Lyra returns, the script checks the lowest portion of the private stack. If the updater candidate exists, the command verifies its payload against the ELF and includes its hash. The launch uses the USB callback and can verify that the app returns cleanly. A separate installed test from the stock Music icon verifies the launcher and return to the Denver menu.

The RAM check also accepts the earlier `Ax3295B-MP05` build if its resident stock service code matches the backup. This check does not require restoring the stock firmware first.

If the interactive app goes black or reboots immediately after the RAM and stack checks, add `--diagnose-startup` to the command. This calls the linked startup routines in short steps through the first LVGL update and logs each completed step. It runs in RAM and may briefly display Lyra before cleaning up.

If those probes pass and the interactive call still drops USB, add `--interactive-steps` instead. This runs the same Lyra update routine as the native launcher in short USB callbacks, leaving time for the stock USB handler between updates.

Add `--sd-state` to the interactive test to enable settings and queue persistence. The test reads the settings and queue records at startup and can update them on normal exit with capacitive Back. Restart with the same flag, wait for the library scan, then open Now Playing to verify that the selected track returns paused. The report records the settings slot, queue length and position, and save result.

### Compare audio and screen timing

The `test_audio` samples contain the same 24-second recording. The WAV,
AIFF, FLAC, and ALAC versions carry the same 44.1 kHz stereo source. The
additional FLAC uses 24-bit storage, and the MP3 serves as a playback reference.
Open `LYRATEST` on the card through Browse Folders. Play each sample, then
open the same menu while playing and while paused.

Compare `ZERO44.WAV` with `RAMZERO.WAV` at the same volume while playing
each track on its own. Both contain 15 seconds of 44.1 kHz digital silence.
`RAMZERO.WAV` has an extra diagnostic chunk that makes Lyra generate its samples
in RAM while retaining the same decoder output buffer size and DAC path.
`ZERO16.WAV` uses 16 KiB file reads feeding the same PCM buffers. The log
reports how many batched reads the test used.

On a card with a hidden `LYRA` directory, the firmware reads and writes its
settings, playlists, queue, index, clock request and diagnostic
log there. Cards without the folder still use the root. Move existing files
together to preserve their snapshots when switching layouts.

Installed Lyra selects quarter speed on startup. The old
`LYRAQTR.TXT` and `LYRASLOW.TXT` clock test markers are obsolete.
Lyra checks for an initialized card and uses the stock
controller's speed-mode bit to select the divider. The log reports the
stock value and the value written, since the divider register read back as
zero on Denver. Quarter speed appears as `2>11` or `5>23`. Half speed
appeared as `2>5` or `5>11` in older builds. Lyra restores the stock
divider on exit if the controller is still in the same mode.

For installed firmware, place `LYRADEBUG.TXT` in Lyra's storage directory
and put a single digit in it. The app reads it at launch.

| Value | Behavior |
| --- | --- |
| 0 | Normal playback |
| 1 | Measure audio refill duration for the on-screen diagnostics |
| 2 | Skip refills during screen drawing and layout |
| 3 | Measure refill duration and skip refills during screen drawing and layout |

Start with 1. Use 3 only to compare the screen delay against playback
underruns. While playback is running, use Settings → About → Dump Log to SD
to capture the latest counters in `LYRALOG.TXT`. The installed app writes
that file only when requested from About. In an interactive RAM test,
pass `--debug-flags 1` or `--debug-flags 3`. Those flags write timing data to
the host JSONL report. The RAM test only writes to the card with `--sd-state`.

After a completed scan, Lyra saves the index in `LYRAIDX0.DAT` through
`LYRAIDX2.DAT`. Later launches load the last verified index. Use Settings →
Rescan after changing the files on the card. Earlier `LYRACAT.DAT` files can remain on the card. Crossfade, true gapless playback, and variable playback speed are still unavailable.

In Now Playing, **More → Album Art** toggles embedded baseline JPEG covers.
It defaults to On on each launch. With art on, tap the cover panel to open
lyrics. The decoder streams a thumbnail from the SD card in short batches.
Unsupported or unavailable covers show the placeholder. Use `ARTTEST.MP3` and its matching
`ARTTEST.LRC` in `LYRATEST` to compare art on and off and check timed lyrics.
The spectrum visualizer is a separate option from audio EQ. Denver's audio
EQ remains disabled in this build.

For progressive JPEG covers, build thumbnails with
`python3 cache_album_art.py /path/to/music /path/to/LYRAART`, then place the
resulting LYRAART folder at the root of the SD card. This preserves the
original MP3 tags and avoids decoding the full progressive image on Denver.
