#!/usr/bin/env python3
"""Run the app from the linked Game 4 image on Denver using volatile RAM."""

import argparse
from datetime import datetime, timezone
import hashlib
import os
import struct
import sys

from pack_flash import (BACK_DISPATCH_FLASH, GAME_DISPATCH, GAME_HOOK_FLASH, MUSIC_HOOK_FLASH,
                        POST_GAME_FLASH, LYRA_VERSION, ROOT, STOCK, STOCK_VERSION, STUB_FLASH,
                        STUB_STATE_BYTES, VERSION_FLASH, align, application_layout, capsule, pack)

HEAP_LIMITS = (0x02100000, 0x02200000)
STACK_BYTES = 16 * 1024
STACK_FILL = 0xA5
STACK_GUARD_BYTES = 256
STACK_SWITCH_FRAME_BYTES = 16
# Return the active stack pointer in r11 without touching memory.
STACK_PROBE = struct.pack("<III", 0xA9610000, 0x44004800, 0x15000000)
CACHE_SYNC = {"dcache_sync": 0x02039BD4, "icache_sync": 0x02039B58}
HEAP_FREE_MAX = 0x0204B18C
LEGACY_VERSIONS = (b"Ax3295B-MP05", b"Ax3295B-MP06")
INSTALLED_LYRA_VERSIONS = tuple(f"Ax3295B-LY{i:02d}".encode() for i in range(1, 35)) + (LYRA_VERSION,)
DISPATCH_DATA = 80
DISPATCH_SIZE = 184
DISPATCH_RESULT = DISPATCH_SIZE - 8
# The earlier player patch was in Game 4 and the launcher tables. This
# range between them covers the stock SPI, USB, heap, audio and FAT routines.
LEGACY_CODE_FLASH = (0x024000, 0x07D800)
SPI_READ = 0x02049880
SPI_JEDEC_ID = 0x020496F0
SPI_FINGERPRINTS = {
    SPI_READ: 0xC8,
    SPI_JEDEC_ID: 0x60,
    0x0203CA34: 0x44,  # chip select
    0x0203C81C: 0x54,  # send byte
    0x0203C870: 0x54,  # receive byte
}
STOCK_APIS = (
    0x020030C4, 0x0201E3E4, 0x0201F3B8, 0x02032128, 0x02032148,
    0x02064C54, 0x020652E4, 0x020652A4, 0x02065110, 0x02064DC0,
    0x020650D8, 0x02064E64, 0x0206524C, 0x02065154,
    0x020646AC, 0x02065640, 0x020648DC, 0x02065908, 0x02064EFC, 0x020647C8,
    0x0203A788, 0x020706B8,
    0x0207024C, 0x02070314, 0x02070404,
    0x020455B8, 0x020455E4, 0x0204566C,
    0x0204550C, 0x02045648, 0x0203E4AC,
    0x02074658, 0x02074748, 0x02074784,
)
RESULT_FLAGS = ("gui_started", "indexed_music", "audio_played", "exited_with_back", "runtime_abort")
MP3_START_FAILURES = ("none", "decoder_busy_or_invalid_path", "sd_open", "file_size",
                      "decoder_init", "stock_gain", "output_start")


def decode_game4_result(result):
    flags_mask = (1 << len(RESULT_FLAGS)) - 1
    failure = (result >> 8) & 15
    if not 0 <= result < 1 << 31 or result & (0xff & ~flags_mask) or failure >= len(MP3_START_FAILURES):
        raise RuntimeError(f"Unexpected Game 4 result {result:#x}")
    flags = {name: bool(result & (1 << bit)) for bit, name in enumerate(RESULT_FLAGS)}
    diagnostics = {
        "last_start_failure": MP3_START_FAILURES[failure],
        "empty_refills": (result >> 12) & 255,
        "longest_service_gap_ms": result >> 20,
    }
    return flags, diagnostics


def playback_status(result, journal):
    flags, diagnostics = decode_game4_result(result)
    journal.record("game4_return", **flags)
    journal.record("mp3_diagnostics", **diagnostics)
    print("Denver reported:", ", ".join(name for name, set_ in flags.items() if set_), flush=True)
    if all(flags[name] for name in RESULT_FLAGS[:-1]) and not flags["runtime_abort"]:
        return "returned-after-playback"
    return "incomplete"


def game4_files():
    build = ROOT / "build"
    elf = (build / "lyra-game4.elf").read_bytes()
    trampoline = (build / "game_entry.bin").read_bytes()
    loader = (build / "flash_loader.bin").read_bytes()
    loader = loader.ljust(align(len(loader), 512), b"\0")
    stock = STOCK.read_bytes()
    review = (build / "denver-lyra-game4-review.bin").read_bytes()
    application = capsule(elf)
    alac = (build / "denver_alac_capsule.bin").read_bytes()
    if pack(stock, trampoline, loader, application, alac=alac) != review:
        raise ValueError("The review image and linked Game 4 app differ. Run make game4-review.")
    installer_path = build / "installer-unverified" / "DestBin.bin"
    installer_hash = None
    if installer_path.exists():
        installer = installer_path.read_bytes()
        if pack(stock, trampoline, loader, application, installer=True, alac=alac) != installer:
            raise ValueError("The updater candidate and linked app differ. Run make game4-installer.")
        installer_hash = hashlib.sha256(installer).hexdigest()
    return stock, hashlib.sha256(review).hexdigest(), application_layout(elf), installer_hash


def relocated_image(layout, base):
    image, memory, _, relocations = layout
    result = bytearray(image)
    result.extend(bytes(memory - len(result)))
    for offset, addend in relocations.items():
        struct.pack_into("<I", result, offset, base + addend)
    return result


def read_allocated_app(cam, base, length, allocation, chunk_size, start=0):
    first, last = HEAP_LIMITS
    if (base % 64 or not first <= base <= last - allocation or
            not 0 <= start < start + length <= allocation or not 0 < chunk_size <= 512):
        raise ValueError("App readback is outside the verified heap allocation")
    data = bytearray()
    for offset in range(0, length, chunk_size):
        # The normal probe deliberately only reads stock firmware addresses.
        # This extended read is limited to the heap block we just allocated.
        request = b"\xcd" + struct.pack("<III", 0x118, base + start + offset, 0xffffffff) + b"\xff" * 3
        data.extend(cam.read(request, min(chunk_size, length - offset)))
    return bytes(data)


def stack_switch():
    build = ROOT / "build"
    code = (build / "denver_stack_switch.bin").read_bytes()
    loader = (build / "flash_loader.bin").read_bytes()
    if len(code) != 40 or code not in loader:
        raise ValueError("RAM stack switch differs from the compiled Game 4 loader")
    return code


def probe_stock_flash(native, read, stock, scratch_end, journal):
    # At most 15 bytes uses the stock byte-read path, bypassing SPI DMA.
    buffer = align(native.data_addr, 64)
    samples = ((0, stock[:12]), (VERSION_FLASH, STOCK_VERSION))
    if buffer + max(len(expected) for _, expected in samples) > scratch_end:
        raise ValueError("SPI probe would overlap the native callback result")
    version = STOCK_VERSION
    for address, expected in samples:
        native.expect(0, "spi_read", address, buffer, len(expected))
        observed = read(buffer, len(expected))
        journal.record("stock_flash_sample", flash_offset=hex(address),
                       matched=observed == expected, bytes_hex=observed.hex())
        if address == VERSION_FLASH and observed in LEGACY_VERSIONS + INSTALLED_LYRA_VERSIONS:
            version = observed
        elif observed != expected:
            raise RuntimeError(f"Live SPI flash differs from the stock backup at {address:#x}")

    journal.record("live_firmware_version", version=version.decode("ascii"))
    first = native.call("spi_jedec_id")
    second = native.call("spi_jedec_id")
    valid = first == second and 0 < first < 0xffffff
    journal.record("spi_jedec_id", first=hex(first), second=hex(second), valid=valid)
    if valid:
        print(f"Denver flash JEDEC ID {first:06x}", flush=True)
    return version


def verify_legacy_code(read, stock, ram_base, flash_bias, journal):
    first, end = LEGACY_CODE_FLASH
    address = ram_base + first - flash_bias
    expected = stock[first:end]
    observed = read(address, len(expected))
    matched = observed == expected
    journal.record("legacy_stock_code", ram_address=hex(address),
                   bytes=len(observed), matched=matched)
    if not matched:
        offset = next((i for i, (a, b) in enumerate(zip(observed, expected)) if a != b),
                      min(len(observed), len(expected)))
        raise RuntimeError(f"Legacy stock services differ at RAM address {address + offset:#x}")


def native_dispatcher(address, magic):
    from denver_graphics_test import OR1K

    code = OR1K(address)
    code.addi(1, 1, -8)
    code.sw(9, 1)
    code.sw(18, 1, 4)
    mailbox = address + DISPATCH_DATA
    code.movhi(18, mailbox >> 16)
    code.ori(18, 18, mailbox & 0xffff)
    code.lwz(6, 18)
    for reg in (3, 4, 5):
        code.lwz(reg, 18, 4 * (reg - 2))
    code.emit((0x12 << 26) | (6 << 11))  # l.jalr r6
    code.emit(0x15000000)
    marker = int.from_bytes(magic, "little")
    code.movhi(3, marker >> 16)
    code.ori(3, 3, marker & 0xffff)
    code.sw(3, 18, DISPATCH_RESULT - DISPATCH_DATA)
    code.sw(11, 18, DISPATCH_RESULT - DISPATCH_DATA + 4)
    code.lwz(9, 1)
    code.lwz(18, 1, 4)
    code.addi(1, 1, 8)
    code.jr(9)
    assembled = bytes(code.assemble())
    if len(assembled) > DISPATCH_DATA:
        raise ValueError("RAM dispatcher overlaps its mailbox")
    return assembled.ljust(DISPATCH_SIZE, b"\0")


def inspect_installed(stock, journal):
    sys.path[:0] = [str(ROOT.parent / "denver_lyra_usb"),
                   str(ROOT.parent / "denver_hardware_lab_04_3")]
    from denver_ram_hello_trial import read_mem
    from denver_usb_ram_readonly_probe import FLASH_BIAS, RAM_BASE, FUNCTIONS, ReadOnlyCam
    from sd_stream import claim_sd_device
    from startup_probe import stock_heap_snapshot

    build = ROOT / "build"
    installer = (build / "installer-unverified" / "DestBin.bin").read_bytes()
    candidates = {"Lyra installer": installer, "stock": stock}
    for filename in ("DestBin.bin", "DestBin_8MB.bin"):
        older = ROOT.parent / filename
        if older.is_file() and older.stat().st_size == len(stock):
            data = older.read_bytes()
            version = data[VERSION_FLASH:VERSION_FLASH + len(STOCK_VERSION)].decode("ascii", "replace")
            candidates[f"{filename} ({version})"] = data
    stub_size = (build / "game_entry.bin").stat().st_size
    status = "error"
    cam = None
    try:
        journal.begin("claim-denver")
        cam = claim_sd_device(journal, camera=ReadOnlyCam)
        journal.begin("read-resident-launcher")
        inquiry = cam.read(bytes.fromhex("120000002400"), 36)
        if tuple(inquiry[a:b].strip() for a, b in ((8, 16), (16, 32), (32, 36))) != (
                b"Buildwin", b"Media-Player", b"1.00"):
            raise RuntimeError("Unexpected Denver inquiry response")
        read = lambda address, count: read_mem(cam, address, count)
        for name, (address, size) in FUNCTIONS.items():
            offset = address - RAM_BASE + FLASH_BIAS
            if read(address, size) != stock[offset:offset + size]:
                raise RuntimeError(f"Resident USB helper differs at {name} ({address:#x})")
        samples = [("game_hook", GAME_HOOK_FLASH, 16), ("game_loader_stub", STUB_FLASH, stub_size),
                   ("post_game", POST_GAME_FLASH, 4), ("stock_back_dispatch", BACK_DISPATCH_FLASH, 4)]
        samples.extend((f"game_dispatch_{i}", offset, 4) for i, offset in enumerate(GAME_DISPATCH, 1))
        for name, offset, size in samples:
            address = RAM_BASE + offset - FLASH_BIAS
            observed = read(address, size)
            matches = [name for name, image in candidates.items() if observed == image[offset:offset + size]]
            journal.record("resident_game_code", section=name, address=hex(address),
                           matches=matches, bytes_hex=observed.hex())
            print(f"{name} at {address:#010x}: {', '.join(matches) or 'unknown bytes'}", flush=True)
        journal.record("stock_heap_at_usb_menu", **stock_heap_snapshot(read))
        status = "installed-inspection-complete"
    except (Exception, KeyboardInterrupt) as exc:
        journal.record("error", stage=journal.stage, message=str(exc) or type(exc).__name__)
        print(f"Stopped during {journal.stage}: {exc}", file=sys.stderr, flush=True)
    finally:
        if cam is not None:
            try:
                cam.close()
            except Exception as exc:
                status = "error"
                journal.record("usb_release_error", message=str(exc))
        journal.record("summary", status=status)
    return int(status != "installed-inspection-complete")


def live(stock, layout, journal, timeout_ms, diagnose_startup=False, interactive_steps=False, sd_state=False, debug_flags=0):
    sys.path[:0] = [str(ROOT.parent / "denver_lyra_usb"),
                   str(ROOT.parent / "denver_hardware_lab_04_3")]
    from denver_ram_hello_trial import MAX_CHUNK, PAYLOAD_SIZE, READ_HELPER, SCRATCH_ADDR, read_mem, verify_runtime
    from denver_usb_ram_readonly_probe import FLASH_BIAS, RAM_BASE, build_cbw, check_csw
    from full_screen import FrameCam
    from hardware_lab import clear, evict
    from payload import MAGIC, RESULT_OFF, make_payload
    from run import checked_write
    from sd_audio import CALLS, Native
    from sd_stream import claim_sd_device
    from system_usb_probe import verify_live_apis
    import startup_probe

    class GameCam(FrameCam):
        callback_timeout = 10000
        dispatcher = SCRATCH_ADDR

        def invoke(self):
            if self.dispatcher == SCRATCH_ADDR:
                return super().invoke(self.callback_timeout)
            self.tag += 1
            cdb = b"\xcd" + struct.pack("<III", READ_HELPER, self.dispatcher, self.dispatcher) + b"\xff" * 3
            packet = build_cbw(cdb, 16, self.tag)
            if self.dev.write(self.ep_out, packet, timeout=5000) != len(packet):
                raise RuntimeError("Short launcher probe command")
            reply = bytes(self.dev.read(self.ep_in, 16, timeout=self.callback_timeout))
            check_csw(bytes(self.dev.read(self.ep_in, 13, timeout=5000)), self.tag, 16)
            if len(reply) != 16:
                raise RuntimeError("Short launcher probe response")
            return reply

        def write_dispatcher(self, offset, data):
            if self.dispatcher == SCRATCH_ADDR or not 0 <= offset <= DISPATCH_SIZE - len(data):
                raise ValueError("Write is outside the verified launcher probe window")
            address = self.dispatcher + offset
            self.write_buffer(address, data)
            if read_mem(self, address, len(data)) != data:
                raise RuntimeError("Launcher probe RAM readback differs")

    class GameNative(Native):
        def __init__(self, cam, journal, entries):
            super().__init__(cam, journal, DISPATCH_DATA, entries)
            self.data_addr = cam.dispatcher + DISPATCH_DATA + 24

        def call(self, name, r3=0, r4=0, r5=0, extra=b""):
            self.journal.begin(name)
            args = struct.pack("<5I", *(value & 0xffffffff for value in (
                self.entries[name], r3, r4, r5, 0xdeadbeef)))
            if len(extra) > DISPATCH_RESULT - DISPATCH_DATA - 24:
                raise ValueError("Native data overlaps launcher probe result")
            args = args.ljust(24, b"\0") + extra
            self.cam.write_dispatcher(DISPATCH_DATA, args.ljust(DISPATCH_SIZE - DISPATCH_DATA, b"\0"))
            evict(self.cam)
            self.pending = True
            self.cam.invoke()
            self.pending = False
            marker, result = struct.unpack("<4si", read_mem(self.cam, self.cam.dispatcher + DISPATCH_RESULT, 8))
            self.journal.record("native_return", function=name, args=[r3, r4, r5],
                                result=result, marker=marker.hex())
            if marker != MAGIC:
                raise RuntimeError(f"No fresh result from {name}")
            return result

    _, memory, entry, _ = layout
    switch = stack_switch()
    switch_offset = align(memory, 64)
    probe_offset = switch_offset + len(switch)
    bridge_offset = probe_offset + len(STACK_PROBE)
    staged = diagnose_startup or interactive_steps
    symbol = startup_probe.symbols(entry) if staged else None
    cam = native = base = None
    dirty = startup_in_progress = False
    status = "error"
    try:
        journal.begin("claim-denver")
        cam = claim_sd_device(journal, camera=GameCam)
        journal.begin("verify-firmware")
        read = lambda address, size: read_mem(cam, address, size)
        build = ROOT / "build"
        local_stub = (build / "game_entry.bin").read_bytes()
        resident = read(SCRATCH_ADDR, PAYLOAD_SIZE)
        launcher_images = [(local_stub, (build / "denver-lyra-game4-review.bin").read_bytes(), STUB_STATE_BYTES)]
        for previous_path in (ROOT.parent / "DestBin.bin", build / "LY05" / "DestBin.bin",
                              build / "LY07" / "DestBin.bin", build / "LY08" / "DestBin.bin",
                              build / "LY09" / "DestBin.bin",
                              build / "LY10" / "DestBin.bin", build / "LY11" / "DestBin.bin",
                              build / "LY12" / "DestBin.bin", build / "LY13" / "DestBin.bin",
                              build / "LY14" / "DestBin.bin", build / "LY15" / "DestBin.bin",
                              build / "LY16" / "DestBin.bin", build / "LY17" / "DestBin.bin",
                              build / "LY18" / "DestBin.bin", build / "LY19" / "DestBin.bin",
                              build / "LY20" / "DestBin.bin", build / "LY21" / "DestBin.bin",
                              build / "LY22" / "DestBin.bin", build / "LY23" / "DestBin.bin",
                              build / "LY24" / "DestBin.bin", build / "LY25" / "DestBin.bin",
                              build / "LY26" / "DestBin.bin", build / "LY27" / "DestBin.bin",
                              build / "LY28" / "DestBin.bin", build / "LY29" / "DestBin.bin",
                              build / "LY30" / "DestBin.bin", build / "LY31" / "DestBin.bin",
                              build / "LY32" / "DestBin.bin", build / "LY33" / "DestBin.bin",
                              build / "LY34" / "DestBin.bin"):
            if not previous_path.is_file():
                continue
            previous = previous_path.read_bytes()
            if (len(previous) == len(stock) and previous[VERSION_FLASH:VERSION_FLASH + 12] in
                    INSTALLED_LYRA_VERSIONS and
                    previous[MUSIC_HOOK_FLASH:MUSIC_HOOK_FLASH + 8] !=
                    stock[MUSIC_HOOK_FLASH:MUSIC_HOOK_FLASH + 8]):
                old_stub = previous[STUB_FLASH:STUB_FLASH + len(local_stub)]
                while old_stub.endswith(bytes(4)):
                    old_stub = old_stub[:-4]
                back_hook = slice(BACK_DISPATCH_FLASH, BACK_DISPATCH_FLASH + 4)
                state_bytes = STUB_STATE_BYTES if previous[back_hook] != stock[back_hook] else 4
                launcher_images.append((old_stub, previous, state_bytes))
        matched = next(((stub, image, state_bytes) for stub, image, state_bytes in launcher_images
                        if resident.startswith(stub) and
                        not any(resident[len(stub) + state_bytes:])), None)
        installed = matched is not None
        if installed:
            stub, image, state_bytes = matched
            for offset, size in ((GAME_HOOK_FLASH, 16), (MUSIC_HOOK_FLASH, 8),
                                 (POST_GAME_FLASH, 4), (BACK_DISPATCH_FLASH, 4)):
                if read(RAM_BASE + offset - FLASH_BIAS, size) != image[offset:offset + size]:
                    raise RuntimeError("Installed launcher hook does not match Lyra")
            scratch_offset = align(len(stub) + state_bytes, 16)
            if scratch_offset + DISPATCH_SIZE > PAYLOAD_SIZE:
                raise RuntimeError("Launcher probe overlaps the installed stub or leaves verified RAM")
            cam.dispatcher = SCRATCH_ADDR + scratch_offset
            verify_runtime(cam, stock, scratch_address=cam.dispatcher, scratch_size=DISPATCH_SIZE)
            journal.record("installed_stub_preserved", address=hex(SCRATCH_ADDR), bytes=len(stub),
                           dispatcher=hex(cam.dispatcher))
        else:
            verify_runtime(cam, stock)
        verify_live_apis(cam, stock, CALLS)
        fingerprints = dict.fromkeys((*STOCK_APIS, *CACHE_SYNC.values(), HEAP_FREE_MAX), 24)
        fingerprints.update(SPI_FINGERPRINTS)
        for address, size in fingerprints.items():
            offset = address - RAM_BASE + FLASH_BIAS
            if read_mem(cam, address, size) != stock[offset:offset + size]:
                raise RuntimeError(f"Live Denver function differs at {address:#x}")

        journal.begin("install-volatile-dispatcher")
        dirty = True
        entries = {**CACHE_SYNC, "heap_free_max": HEAP_FREE_MAX,
                   "spi_read": SPI_READ, "spi_jedec_id": SPI_JEDEC_ID}
        if installed:
            cam.write_dispatcher(0, native_dispatcher(cam.dispatcher, MAGIC))
            evict(cam)
            native = GameNative(cam, journal, entries)
            result_address = cam.dispatcher + DISPATCH_RESULT
        else:
            bootstrap, meta = make_payload()
            checked_write(cam, 0, bootstrap, journal)
            native = Native(cam, journal, meta["text_offset"], entries)
            result_address = SCRATCH_ADDR + RESULT_OFF
        version = probe_stock_flash(native, read, stock, result_address, journal)
        if installed != (version in INSTALLED_LYRA_VERSIONS):
            raise RuntimeError("Resident launcher and SPI version disagree")
        if version != STOCK_VERSION:
            journal.begin("verify-legacy-stock-services")
            verify_legacy_code(read, stock, RAM_BASE, FLASH_BIAS, journal)
            print(f"Denver is running {version.decode('ascii')} with matching stock services. "
                  "Continuing the RAM test.", flush=True)
        bridge_code = b""
        if staged:
            bridge_code, inner_offset = startup_probe.bridge(native.data_addr)
        stack_offset = align(bridge_offset + len(bridge_code), 64)
        stack_top_offset = stack_offset + STACK_BYTES
        available = native.call("heap_free_max")
        journal.record("heap_before", largest_block=available, ram_allocation=stack_top_offset)
        if available < stack_top_offset:
            raise RuntimeError(f"Denver has {available} contiguous bytes, need {stack_top_offset}")
        address = native.call("heap_alloc", stack_top_offset, 64)
        if address % 64 or not HEAP_LIMITS[0] <= address <= HEAP_LIMITS[1] - stack_top_offset:
            raise RuntimeError(f"Denver allocator returned an unexpected address {address:#x}")
        base = address
        available = native.call("heap_free_max")
        journal.record("heap_after", largest_block=available, app_base=hex(base))
        native.expect(0, "audio_status")

        journal.begin("upload-game4-app")
        loaded = relocated_image(layout, base).ljust(switch_offset, b"\0") + switch + STACK_PROBE + bridge_code
        loaded = loaded.ljust(stack_offset, b"\0") + bytes([STACK_FILL]) * STACK_BYTES
        cam.write_buffer(base, loaded)
        readback = read_allocated_app(cam, base, len(loaded), stack_top_offset, MAX_CHUNK)
        journal.record("app_readback", bytes=len(loaded), matched=readback == loaded,
                       sha256=hashlib.sha256(readback).hexdigest())
        if readback != loaded:
            raise RuntimeError("Game 4 app did not read back byte for byte")
        native.call("dcache_sync", base, len(loaded))
        native.call("icache_sync", base, stack_offset)
        native.entries["heap_code_probe"] = base + probe_offset
        native.entries["private_stack_probe"] = base + switch_offset
        native.entries["lyra_game4"] = base + switch_offset
        stock_sp = native.call("heap_code_probe")
        stack_top = base + stack_top_offset
        if not stock_sp or stock_sp % 4 or base <= stock_sp < stack_top:
            raise RuntimeError(f"Unexpected stock stack pointer {stock_sp:#x}")
        native.expect(stack_top - STACK_SWITCH_FRAME_BYTES, "private_stack_probe", base + probe_offset, stack_top)
        journal.record("launch_probes_passed", stock_stack=hex(stock_sp), private_stack_top=hex(stack_top))
        print("Denver executed code from RAM and verified Lyra's private stack.", flush=True)

        if staged:
            startup_in_progress = True
            outer = base + bridge_offset

            def read_app(offset, length):
                return read_allocated_app(cam, base, length, stack_top_offset, MAX_CHUNK, offset)

            def read_decoder(address, length):
                if (address % 2 or not 0 < length <= MAX_CHUNK or
                        not 0x0210BFC0 <= address <= HEAP_LIMITS[1] - length or
                        (address < stack_top and address + length > base)):
                    return None
                request = b"\xcd" + struct.pack("<III", 0x118, address, 0xffffffff) + b"\xff" * 3
                return cam.read(request, length)

            result = startup_probe.run(native, read, journal, symbol, loaded[:memory], base,
                                       base + switch_offset, stack_top, outer,
                                       outer + inner_offset, base + probe_offset, read_app,
                                       interactive_seconds=timeout_ms / 1000 if interactive_steps else None,
                                       read_decoder=read_decoder if interactive_steps else None,
                                       sd_state=sd_state, debug_flags=debug_flags)
            startup_in_progress = False
            if interactive_steps:
                status = playback_status(result, journal)
            else:
                status = "startup-probes-passed"
                print("Startup probes finished through the first LVGL update and cleanup.", flush=True)
        else:
            print("On Denver, open Music Library → Songs and play a track for a few seconds. "
                  "Try the speaker, headphones, and rockers. Use capacitive Back until Lyra exits.",
                  flush=True)
            cam.callback_timeout = timeout_ms
            result = native.call("lyra_game4", base + entry, stack_top, 0)
            cam.callback_timeout = 10000
            status = playback_status(result, journal)
            native.call("dcache_sync", base + stack_offset, STACK_BYTES)
            journal.begin("check-app-stack")
            stack = read_allocated_app(cam, base, STACK_BYTES, stack_top_offset, MAX_CHUNK, stack_offset)
            # The stack probe already used the switch's own frame.
            app_stack = stack[:-STACK_SWITCH_FRAME_BYTES]
            unused = next((i for i, value in enumerate(app_stack) if value != STACK_FILL), len(app_stack))
            journal.record("stack_watermark", bytes_reserved=STACK_BYTES,
                           bytes_touched_from_top=STACK_BYTES - unused, guard_intact=unused >= STACK_GUARD_BYTES)
            if not STACK_GUARD_BYTES <= unused < len(app_stack):
                raise RuntimeError("Private stack watermark is invalid or its bottom guard was touched")
    except (Exception, KeyboardInterrupt) as exc:
        journal.record("error", stage=journal.stage, message=str(exc) or type(exc).__name__)
        print(f"Stopped during {journal.stage}: {exc}", file=sys.stderr, flush=True)
    finally:
        if cam is not None:
            try:
                if startup_in_progress or (native and native.pending):
                    reason = ("native callback return unconfirmed" if native.pending
                              else "startup probes did not complete app cleanup")
                    journal.record("cleanup_skipped", reason=reason)
                    print("Power-cycle the Denver before retrying.", file=sys.stderr)
                elif dirty:
                    if base is not None:
                        native.expect(1, "heap_free", base)
                    if cam.dispatcher != SCRATCH_ADDR:
                        cam.write_dispatcher(0, bytes(DISPATCH_SIZE))
                        if read_mem(cam, SCRATCH_ADDR, PAYLOAD_SIZE) != resident:
                            raise RuntimeError("Installed launcher RAM did not match its original bytes")
                    elif not clear(cam):
                        raise RuntimeError("Could not verify cleared scratch RAM")
                    journal.record("scratch_restored", verified=True)
            except (Exception, KeyboardInterrupt) as exc:
                status = "error"
                journal.record("cleanup_error", message=str(exc))
            finally:
                try:
                    cam.close()
                except Exception as exc:
                    status = "error"
                    journal.record("usb_release_error", message=str(exc))
        journal.record("summary", status=status)
    return int(status not in ("returned-after-playback", "startup-probes-passed"))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--usb", action="store_true", help="Run the physical RAM check")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--diagnose-startup", action="store_true", help="Run short startup probes")
    mode.add_argument("--interactive-steps", action="store_true", help="Run interactive Lyra in short USB calls")
    mode.add_argument("--inspect-installed", action="store_true",
                      help="Read resident Game 4 hook, loader and heap without executing code")
    parser.add_argument("--sd-state", action="store_true",
                        help="Read and save the Lyra queue, volume and equalizer on the card")
    parser.add_argument("--debug-flags", type=int, choices=range(4), default=0,
                        help="With --interactive-steps: 1 collects refill timings, 2 skips refills during drawing, 3 does both")
    parser.add_argument("--timeout", type=int, default=180, help="Seconds to finish the on-device check")
    args = parser.parse_args()
    if not 15 <= args.timeout <= 600:
        parser.error("--timeout must be between 15 and 600 seconds")
    if (args.diagnose_startup or args.interactive_steps or args.inspect_installed) and not args.usb:
        parser.error("The selected inspection mode requires --usb")
    if args.debug_flags and not args.interactive_steps:
        parser.error("--debug-flags requires --interactive-steps")
    if args.sd_state and not args.interactive_steps:
        parser.error("--sd-state requires --interactive-steps")
    stock, image_hash, layout, installer_hash = game4_files()
    print(f"Game 4 image verified, SHA-256 {image_hash}", flush=True)
    if installer_hash:
        print(f"Matching updater candidate SHA-256 {installer_hash}", flush=True)
    if args.inspect_installed and not installer_hash:
        parser.error("--inspect-installed requires a matching build/installer-unverified/DestBin.bin")
    if not args.usb:
        print(f"App uses {layout[1]} bytes of load memory. Use --usb for the physical RAM check.")
        return 0

    usb_root = ROOT.parent / "denver_lyra_usb"
    sys.path.insert(0, str(usb_root))
    from run import Journal

    results = usb_root / "results"
    results.mkdir(exist_ok=True)
    stamp = datetime.now(timezone.utc).strftime("%Y%m%dT%H%M%S.%fZ")
    suffix = "game4-installed" if args.inspect_installed else "game4-ram"
    report = results / f"{stamp}-{suffix}.jsonl"
    print(f"Run report: {report}", flush=True)
    with report.open("x", encoding="utf-8") as output:
        journal = Journal(output)
        journal.record("start", image_sha256=image_hash, installer_sha256=installer_hash,
                       flash_writes=False, sd_writes=args.sd_state, debug_flags=args.debug_flags,
                       ram_writes=not args.inspect_installed)
        if os.geteuid() != 0:
            message = "Run the physical check with sudo so macOS can release the Denver USB storage interface."
            journal.record("summary", status="requires-sudo", message=message)
            print(message, file=sys.stderr)
            return 1
        if args.inspect_installed:
            return inspect_installed(stock, journal)
        return live(stock, layout, journal, args.timeout * 1000, args.diagnose_startup,
                    args.interactive_steps, args.sd_state, args.debug_flags)


if __name__ == "__main__":
    sys.exit(main())
