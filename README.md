# Lyra OS on Denver KMP-284RO — Pink Y2K Edition (LY39)

An unofficial port of [Lyra OS](https://github.com/coderkei/lyra-firmware) to the **Denver KMP-284RO** portable media player (Buildwin AX3295B / OpenRISC `or1k`), paired with a complete **Light Glossy Pink Y2K** system theme across the entire OS.

Lyra launches natively from the stock **Music** icon, runs directly on the Denver's hardware display, audio DAC, and microSD controller, and returns cleanly to the stock launcher via the capacitive Back button.

[![Denver KMP-284RO ROSE portable media player. Opens the manufacturer's product page.](https://denver.eu/Admin/Public/GetImage.ashx?format=webp&image=%2FFiles%2FFiles%2FIntegration%2Fperfion%2FAssets%2FImages%2FSHOP1-12678%2FKMP-284RO+%281%29.png&width=600)](https://denver.eu/audio/portable-audio/portable-audio-players/denver-kmp284ro-rose-id4962)

[Denver KMP-284RO product page](https://denver.eu/audio/portable-audio/portable-audio-players/denver-kmp284ro-rose-id4962) · Photo by Denver

---

## Prebuilt Release

Download the tested **`LY39` (`DestBin.bin`)** updater image from [Releases (`vLY39-pink-y2k`)](https://github.com/octahate/lyra-denver/releases/tag/vLY39-pink-y2k).

> [!WARNING]
> **Hardware compatibility**: The native patches target Buildwin AX3295B addresses from a specific fingerprinted Denver KMP-284RO firmware revision. Always back up your unit's flash before updating; a matching model name alone does not guarantee identical stock ROM addresses.

### Quick microSD Setup
1. Format any microSD card (up to 32 GB recommended) as **FAT32**.
2. Copy your music anywhere on the card — no special folder layout required.
3. On first boot (or whenever you add/remove/rename songs), Lyra automatically creates its hidden `LYRA/` state folder and updates its library index using a fast startup SD directory fingerprint.

---

## Features (`LY39`)

### Audio & Codecs
- **MP3** — stock hardware decoder
- **AAC-LC** (`.aac` ADTS & `.m4a` MP4 containers) — custom SPI-flash Helix AAC capsule tuned for `or1k` (16-bit Q15 trig tables, 2-`l.mul` `MULSHIFT16`, inline `MADD64`, 4 KiB sector-aligned SD reads, 6 × 4 KiB PCM ring)
- **FLAC** (16-bit & 24-bit) — native capsule with 8 KiB batched SD reads
- **ALAC** (16-bit Apple Lossless `.m4a`) — native capsule
- **WAV / AIFF / AIFC** — uncompressed PCM at all stock DAC rates (8–48 kHz)
- Plays cleanly through the speaker or headphone jack with DMA-safe 64-byte-aligned SPI/SD loaders and buffers

### Music Library, Unicode & E-Book Reader
- **2,048-track banked on-SD database** (`LYRA/LYRADB0.DAT` / `LYRADB1.DAT`) — keeps RAM free for decoders while supporting Songs, Artists, Albums, Genres, Years, Folders, Search, Queue, and reorderable Playlists
- **Automatic SD change detection** — 96-bit metadata-only directory fingerprint on startup triggers a background rescan automatically whenever files change over USB or a card reader
- **Full multilingual Unicode font in SPI flash** (`DFN1`) — Latin, European accents, Cyrillic, Greek, Vietnamese, Japanese Hiragana/Katakana/Kanji, Chinese Hanzi, Korean Hangul, Arabic, and Hebrew
- **Embedded ID3 cover art** (TJpgDec) and **timed `.lrc` / embedded lyrics**
- **Full-page e-book reader** (`.txt`) with clean page-aligned scrolling and persistent bookmarks

### Controls & Battery Life
- **Touchscreen** for full navigation & swipe gestures
- **Volume buttons**: short press adjusts volume; long press (`≥ 500 ms`) skips to next / previous track
- **Power button**: quick press toggles the screen on/off while music keeps playing; long press (`≥ 1.2 s`) saves state and shuts down cleanly
- **Auto screen-off**: blanks the backlight automatically after 20 s while playing (30 s idle) and throttles UI wakeups to save battery
- **Capacitive Back** from Lyra's Home screen returns cleanly to the stock Denver launcher
- **Automatic USB Mass Storage & charging screen handling** with 10-second backlight timeout

### Pink Y2K Glossy Charm Theme
- Full light glossy pink & 2000s charm redesign across the stock OS and Lyra UI: custom launcher/game icons, 11 iconic Y2K wallpapers, custom NV21 game sprites and Paint stickers, camera frames, anti-aliased fonts, and a softer touch sound
- 100% open-source & procedurally rendered assets (zero AI generation) — see [`denver_lyra_native/assets/CREDITS.md`](denver_lyra_native/assets/CREDITS.md)

---

## Build & Documentation

Start with the [Denver build guide](docs/DENVER_BUILD.md) for the OpenRISC toolchain, pinned LVGL setup, native build, simulator/USB testing, and flash packaging.

- [Native Denver platform, codec capsules, and flash packer](denver_lyra_native/)
- [Pink Y2K theme assets & builder scripts](denver_lyra_native/assets/)
- [USB relay & early development tools](denver_lyra_usb/)
- [Denver hardware notes](docs/DENVER_HARDWARE.md)
- [Complete Denver hardware API reference](docs/DENVER_COMPLETE_HARDWARE_API_REFERENCE.md)
- [Original Lyra OS README (ESP32-S3 upstream)](https://github.com/coderkei/lyra-firmware/blob/46beab2d943fc961a372b9a8fe8c5503517641e0/README.md)

---

## Credits & Attribution

This project builds on the work of several open-source projects and creators:

- **[Lyra OS (`coderkei/lyra-firmware`)](https://github.com/coderkei/lyra-firmware)** — Upstream music player UI, library, queue, search, lyrics, and e-book foundation (Apache-2.0, forked from commit [`46beab2`](https://github.com/coderkei/lyra-firmware/commit/46beab2d943fc961a372b9a8fe8c5503517641e0)).
- **[LVGL 9.4.0](https://github.com/lvgl/lvgl)** — Embedded UI library and bundled TJpgDec JPEG decoder (MIT / ChaN).
- **RealNetworks Helix AAC Fixed-Point Decoder** — Jon Recker / RealNetworks Helix DNA Technology (RPSL / RCSL), adapted for embedded `or1k` from [`pschatzmann/arduino-libhelix`](https://github.com/pschatzmann/arduino-libhelix) and optimized with 16-bit Q15 tables for Denver.
- **[Apple Lossless (ALAC) Reference](https://github.com/macosforge/alac)** (Apache-2.0) & **[Xiph.Org FLAC Format Specification](https://xiph.org/flac/)** — Reference specifications used for the native `denver_alac.c` and `denver_flac.c` decoders.
- **[Microsoft Fluent Emoji](https://github.com/microsoft/fluentui-emoji)** — 44 glossy 3D charm PNG assets used in the Pink Y2K theme (MIT License).
- **[Google Fonts](https://github.com/google/fonts)** — `Audiowide`, `Varela Round`, and `M PLUS Rounded 1c` display/UI fonts (SIL Open Font License 1.1).
- **[Adobe Source Han Sans](https://github.com/adobe-fonts/source-han-sans)** — Multilingual Unicode/CJK glyph data (Apache-2.0 / SIL OFL 1.1).

See [LICENSE](LICENSE), [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md), and [`denver_lyra_native/assets/CREDITS.md`](denver_lyra_native/assets/CREDITS.md) for complete license terms and attribution details.
