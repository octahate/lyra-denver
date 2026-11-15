# Lyra OS on Denver KMP-284RO

An unofficial port of [Lyra OS](https://github.com/coderkei/lyra-firmware) to the Denver KMP-284RO portable media player. It runs Lyra’s LVGL music player on the Denver itself and opens it from the stock **Music** icon. Pressing the Denver’s capacitive Back button from Lyra’s home screen returns to the stock launcher.

[![Denver KMP-284RO ROSE portable media player. Opens the manufacturer’s product page.](https://denver.eu/Admin/Public/GetImage.ashx?format=webp&image=%2FFiles%2FFiles%2FIntegration%2Fperfion%2FAssets%2FImages%2FSHOP1-12678%2FKMP-284RO+%281%29.png&width=600)](https://denver.eu/audio/portable-audio/portable-audio-players/denver-kmp-284ro-rose-id4962)

[Denver KMP-284RO product page](https://denver.eu/audio/portable-audio/portable-audio-players/denver-kmp-284ro-rose-id4962) · Photo by Denver

## What the port does

- Adapts Lyra’s 320 × 480 interface to the 240 × 320 Denver display. Touch handles navigation and the side rockers control volume. The UI uses the Denver’s native display buffers.
- Plays files directly from microSD through the speaker or headphone jack. The port uses Denver’s MP3 decoder and adds PCM WAV, AIFF, compatible AIFC, FLAC and 16-bit ALAC support within the hardware’s format limits. AAC in M4A is unsupported.
- Indexes and searches the library, shows readable filenames, and stores library, queue and player settings on the card. Also supports playlist files, album artwork and timed LRC lyrics.
- LY35 adds automatic USB Mass Storage selection, a ten-second backlight timeout for the USB and charging screens, and a battery-level icon. These latest USB changes passed offline checks and still need a physical connection and wall-charger test.

Development began with a USB display and input relay, then moved to running the native app in RAM before wiring it into the stock launcher. The native build and the USB experiments are both in this repo.

## Build and test

Start with the [Denver build guide](docs/DENVER_BUILD.md). It covers the pinned LVGL dependency, a native build, the optional USB test, and packaging with a stock backup from the supported device. The build uses the Buildwin AX3295B addresses from one fingerprinted firmware image, so a matching model name alone is insufficient to identify a compatible unit.

- [Native Denver platform and packaging code](denver_lyra_native/)
- [USB relay and test tools](denver_lyra_usb/)
- [Denver hardware notes](docs/DENVER_HARDWARE.md)
- [Original Lyra README and ESP32-S3 target](https://github.com/coderkei/lyra-firmware/blob/46beab2d943fc961a372b9a8fe8c5503517641e0/README.md)

The fork is based on [Lyra upstream commit `46beab2`](https://github.com/coderkei/lyra-firmware/commit/46beab2d943fc961a372b9a8fe8c5503517641e0). See [LICENSE](LICENSE) and [third-party notices](THIRD_PARTY_NOTICES.md) for upstream licensing and attribution.
