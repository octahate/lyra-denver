# Lyra OS on Denver KMP-284RO

An unofficial port of [Lyra OS](https://github.com/coderkei/lyra-firmware) to the Denver KMP-284RO portable media player. It runs Lyra’s LVGL music player on the Denver itself and opens it from the stock **Music** icon. Pressing the Denver’s capacitive Back button from Lyra’s home screen returns to the stock launcher.

[![Denver KMP-284RO ROSE portable media player. Opens the manufacturer’s product page.](https://denver.eu/Admin/Public/GetImage.ashx?format=webp&image=%2FFiles%2FFiles%2FIntegration%2Fperfion%2FAssets%2FImages%2FSHOP1-12678%2FKMP-284RO+%281%29.png&width=600)](https://denver.eu/audio/portable-audio/portable-audio-players/denver-kmp-284ro-rose-id4962)

[Denver KMP-284RO product page](https://denver.eu/audio/portable-audio/portable-audio-players/denver-kmp-284ro-rose-id4962) · Photo by Denver

## What the port does (LY39 — Pink Y2K Edition)

- Adapts Lyra’s 320 × 480 interface to the 240 × 320 Denver display with a custom **Pink Y2K glossy charm** aesthetic across the entire OS (custom launcher icons, splash backgrounds, game sprites, anti-aliased fonts, and softer touch sound). Touch handles navigation, side rockers control volume (short press) and next/previous track (long press), short-press power toggles the screen while music keeps playing, and long-press power shuts down cleanly.
- Plays files directly from microSD through the speaker or headphone jack:
  - **MP3** (stock hardware decoder)
  - **AAC-LC** (`.aac` ADTS and `.m4a` MP4 containers — custom Q15/2-mul Helix AAC capsule in SPI flash)
  - **FLAC** (16-bit & 24-bit)
  - **ALAC** (16-bit Apple Lossless `.m4a`)
  - **WAV / AIFF / AIFC** (uncompressed PCM)
- Banked on-SD library database supporting up to **2,048 indexed tracks** with automatic startup SD directory fingerprinting (detects added, removed, or modified music automatically on boot), automatic hidden `LYRA/` state folder creation on fresh SD cards, playlist editing/reordering, search, embedded ID3 cover art, timed LRC / embedded lyrics, and an SPI-flash Unicode font covering Latin, Cyrillic, Greek, CJK, Kana, Hangul, Arabic, and Hebrew.
- Includes auto screen-off while audio keeps playing (20 s playing / 30 s idle), lazy boot queue restore, DMA-safe 64-byte-aligned SPI/SD capsule & buffer loaders, and automatic USB Mass Storage / charging screen handling.

Development began with a USB display and input relay, then moved to running the native app in RAM before wiring it into the stock launcher. The native build and the USB experiments are both in this repo.

## Build and test

Start with the [Denver build guide](docs/DENVER_BUILD.md). It covers the pinned LVGL dependency, a native build, the optional USB test, and packaging with a stock backup from the supported device. The build uses the Buildwin AX3295B addresses from one fingerprinted firmware image, so a matching model name alone is insufficient to identify a compatible unit.

- [Native Denver platform and packaging code](denver_lyra_native/)
- [USB relay and test tools](denver_lyra_usb/)
- [Denver hardware notes](docs/DENVER_HARDWARE.md)
- [Original Lyra README and ESP32-S3 target](https://github.com/coderkei/lyra-firmware/blob/46beab2d943fc961a372b9a8fe8c5503517641e0/README.md)

The fork is based on [Lyra upstream commit `46beab2`](https://github.com/coderkei/lyra-firmware/commit/46beab2d943fc961a372b9a8fe8c5503517641e0). See [LICENSE](LICENSE) and [third-party notices](THIRD_PARTY_NOTICES.md) for upstream licensing and attribution.
