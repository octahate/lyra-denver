# Build Lyra for Denver

The Denver build was developed on macOS. It uses Python 3, CMake, Ninja, the Xcode command-line tools, and Homebrew GMP, MPFR and MPC. Install LZ4 for the updater build and Pillow for the generated font and optional theme. The OpenRISC toolchain scripts use the Homebrew prefix in `DENVER_BREW_PREFIX` when set.

From the repository root:

```sh
brew install cmake ninja gmp mpfr libmpc lz4 libusb
python3 -m venv .venv
. .venv/bin/activate
python -m pip install pillow pyusb
sh denver_lyra_native/prepare_lvgl.sh
sh denver_lyra_native/build_toolchain.sh
sh denver_lyra_native/build_runtime.sh
make -C denver_lyra_native check native-app
```

`native-app` builds `denver_lyra_native/build/lyra-game4.elf`. It only needs the source and dependencies.

## Package a matching device image

Put your own unmodified stock firmware backup at `denver-kmp284-flash-pass1.bin` in the repository root. The packer checks its exact size (8 MiB) and SHA-256.

```text
d61167603defa3fd8fc61ddb0d73da723b142391d64a4b216ab06c9cf6136acb
```

```sh
make -C denver_lyra_native game4-review game4-installer
python -B denver_lyra_native/verify_game4_ram.py
```

The installer candidate is `denver_lyra_native/build/installer-unverified/DestBin.bin`. Keep a separate copy of the original backup before installing. The stock updater writes the device’s flash, and a USB RAM test exercises different code from the installed launcher and updater.

The optional stock-menu theme generator needs your stock backup and local images `denver_lyra_native/assets/wallpapers/city.jpg`, `orbit.jpg` and `peaks.jpg`. Run `python denver_lyra_native/generate_system_theme.py` before packaging to enable that theme. The original images used in development were [city](https://images.unsplash.com/photo-1588312744377-2adfb7b8578a), [orbit](https://images.unsplash.com/photo-1446776811953-b23d57bd21aa) and [peaks](https://images.unsplash.com/photo-1519681393784-d120267933ba). The packer uses the verified stock graphics when the optional theme archive is absent. Local ROMs, updater images and SD contents are kept out of version control.

## Test the native app over USB

Connect the exact supported Denver in USB storage mode. The following command unmounts its volume on macOS and uses USB to load Lyra into RAM.

```sh
sudo .venv/bin/python -B denver_lyra_native/verify_game4_ram.py --usb
```

While the test is open, start a track, test the rockers and use capacitive Back to exit. If macOS fails to reattach the storage driver after the test, disconnect and reconnect the USB cable. Test reports go to `denver_lyra_usb/results/`.

For LY35 on an installed build, connect a data cable and verify Finder mounts the card without a device prompt and can copy a file after the screen goes dark. Test the ten-second timeout separately with a wall charger.
