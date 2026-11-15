"""Call startup routines from the verified Lyra ELF in short RAM-only USB calls."""

import hashlib
import shutil
import struct
import subprocess
import time

from pack_flash import ROOT

STOCK_HEAP_HEAD = 0x0209FC04
STOCK_FREE_HEAP_DESCRIPTOR = STOCK_HEAP_HEAD + 4
STOCK_TICKS = 0x0209E720
STOCK_TOUCH_STATE = 0x020A0230
STOCK_DAC_VOLUME = 0x0209E964
STOCK_MP3_BUFFERS = 0x020A0450
STOCK_MP3_CONTEXT = 0x020A31A0
STOCK_MP3_QUEUE = STOCK_MP3_CONTEXT + 4
MP3_FRAME_BYTES = 2304


def sample_pcm(read, read_decoder):
    _, ring, _ = struct.unpack("<3I", read(STOCK_MP3_BUFFERS, 12))
    context, = struct.unpack("<I", read(STOCK_MP3_CONTEXT, 4))
    if not context or not ring:
        return None
    slots, queued, _, write_index = struct.unpack("<4H", read(STOCK_MP3_QUEUE, 8))
    if slots not in (2, 4, 6, 8, 10, 16) or not queued or write_index >= slots:
        return None
    slot = (write_index - 1) % slots
    address, length = struct.unpack("<2I", read(STOCK_MP3_QUEUE + 8 + 8 * slot, 8))
    if address != ring + slot * MP3_FRAME_BYTES or not 2 <= length <= MP3_FRAME_BYTES or length % 2:
        return None
    sample = read_decoder(address, min(length, 512))
    if sample is None:
        return None
    values = [value for value, in struct.iter_unpack("<h", sample)]
    return {"samples": len(values), "peak": max(map(abs, values)),
            "rms": round((sum(value * value for value in values) / len(values)) ** .5)}
STOCK_LCD_BUFFERS = (0x020B1FC0, 0x020CFFC0, 0x020EDFC0)
STOCK_LCD_PENDING = 0x0209E068
STOCK_LCD_FREE_LISTS = (0x020A2844, 0x020A28E8)


def stock_heap_snapshot(read):
    block, free_descriptor = struct.unpack("<II", read(STOCK_HEAP_HEAD, 8))
    free_blocks = []
    seen = set()
    while block:
        if block % 4 or not 0x02000000 <= block <= 0x020FFFF0 or block in seen or len(seen) >= 256:
            return {"stock_heap_descriptor_head": hex(free_descriptor), "complete": False}
        seen.add(block)
        used, address, size, block = struct.unpack("<4I", read(block, 16))
        if not used and size:
            free_blocks.append((hex(address), size))
    return {"stock_heap_descriptor_head": hex(free_descriptor), "complete": True,
            "free_blocks": free_blocks, "total_free": sum(size for _, size in free_blocks)}


def symbols(entry):
    elf = ROOT / "build" / "lyra-game4.elf"
    linked_entry, = struct.unpack_from("<I", elf.read_bytes(), 24)
    prefix = linked_entry - entry
    nm = ROOT / ".toolchain" / "denver-or1k" / "bin" / "or1k-elf-nm"
    if not nm.is_file():
        nm = shutil.which("or1k-elf-nm")
        if not nm:
            raise RuntimeError("The OpenRISC toolchain is required to read the Lyra startup symbols")
    output = subprocess.check_output([nm, "--defined-only", str(elf)], text=True)
    return {name: int(address, 16) - prefix
            for address, _, name in (line.split(maxsplit=2) for line in output.splitlines())}


def bridge(data_address):
    from denver_graphics_test import OR1K

    # The private stack switch preserves r5. Pass the callback from the
    # descriptor to denver_runtime_run, keeping its abort handler active.
    outer = OR1K(0)
    outer.lwz(6, 5)
    outer.lwz(3, 5, 4)
    outer.jr(6)

    # Inside the guarded callback, invoke the selected function and save r11.
    inner = OR1K(0)
    inner.addi(1, 1, -8)
    inner.sw(9, 1)
    inner.movhi(6, data_address >> 16)
    inner.ori(6, 6, data_address & 0xffff)
    inner.sw(6, 1, 4)
    inner.lwz(3, 6, 12)
    inner.lwz(6, 6, 8)
    inner.emit((0x12 << 26) | (6 << 11))  # l.jalr r6
    inner.emit(0x15000000)
    inner.lwz(6, 1, 4)
    inner.sw(11, 6, 16)
    inner.lwz(9, 1)
    inner.addi(1, 1, 8)
    inner.jr(9)
    outer_code = outer.assemble()
    return bytes(outer_code + inner.assemble()), len(outer_code)


def assertion_site(symbol, image, base, read_app):
    offset = symbol["lvgl_assertion"]
    address, line = struct.unpack("<II", read_app(offset, 8))
    if not line or not base <= address < base + len(image):
        return None
    name = image[address - base:address - base + 128].split(b"\0", 1)[0]
    return f"{name.decode('ascii', errors='replace')}:{line}"


def display_sample(symbol, read_app):
    view, = struct.unpack("<I", read_app(symbol["_ZN4lyra3gui8internal6s_viewE"], 4))
    presses, frames, failures, buffer, *area = struct.unpack(
        "<4I4i", read_app(symbol["denver_display_trace"], 32))
    return {"view": view, "pointer_presses": presses, "submitted_frames": frames,
            "failed_frames": failures, "last_buffer": buffer, "last_bad_area": area}


def run(native, read, journal, symbol, image, base, switch, stack_top, outer, inner, leaf, read_app,
        interactive_seconds=None, read_decoder=None, sd_state=False, debug_flags=0):
    def call(stage, target, arg=0, *, expected=None, guard=True, announce=True):
        native.entries[stage] = switch
        entry = base + symbol["denver_runtime_run"] if guard else inner
        data = struct.pack("<5I", entry, inner, target, arg, 0xdeadbeef)
        status = native.call(stage, outer, stack_top, native.data_addr, extra=data)
        if guard and status != 0:
            site = assertion_site(symbol, image, base, read_app)
            if site:
                head, = struct.unpack("<I", read(STOCK_FREE_HEAP_DESCRIPTOR, 4))
                journal.record("lvgl_assertion", step=stage, site=site, stock_heap_descriptor_head=hex(head))
                raise RuntimeError(f"{stage} hit an LVGL assertion at {site}")
            raise RuntimeError(f"{stage} aborted in the Lyra runtime ({status})")
        result, = struct.unpack("<I", read(native.data_addr + 16, 4))
        if result == 0xdeadbeef or (expected is not None and result != expected):
            raise RuntimeError(f"{stage} returned {result:#x}")
        if not guard and result != status:
            raise RuntimeError(f"{stage} returned inconsistent results")
        if announce:
            journal.record("startup_probe", step=stage, result=hex(result))
            print(f"Startup probe passed: {stage}", flush=True)
        return result

    def linked(stage, name, arg=0, *, expected=None, announce=True):
        address = symbol[name]
        if not 0 <= address < len(image) or address % 4:
            raise RuntimeError(f"Invalid startup symbol: {name}")
        return call(stage, base + address, arg, expected=expected, announce=announce)

    call("diagnostic_bridge", leaf, guard=False)
    call("runtime_guard", leaf)
    for i, offset in enumerate(range(symbol["__init_array_start"], symbol["__init_array_end"], 4)):
        address, = struct.unpack_from("<I", image, offset)
        if not base <= address < base + len(image) or address % 4:
            raise RuntimeError("Invalid Lyra constructor address")
        call(f"constructor_{i + 1}", address)
    if sd_state:
        linked("enable_sd_state", "denver_state_enable")
    if debug_flags:
        linked("debug_flags", "denver_set_debug_flags", debug_flags, expected=debug_flags)
    linked("media_init", "_ZN4lyra5media4initEv", expected=0)
    linked("audio_init", "_ZN4lyra5audio4initEv", expected=0)
    if sd_state:
        state = linked("load_sd_state", "denver_state_status", announce=False)
        journal.record("sd_state_loaded", found=bool(state & 1), slot=(state >> 1) if state & 1 else None)
    linked("lvgl_init", "lv_init")
    linked("display_buffer", "_Z26denver_lvgl_reserve_bufferv", expected=1)
    display = linked("display_create", "_Z26denver_lvgl_create_displayv")
    if not display:
        raise RuntimeError("LVGL could not create a display")
    linked("input_create", "_Z24denver_lvgl_create_inputv", expected=1)
    linked("display_configure", "_Z29denver_lvgl_configure_displayv")
    linked("gui_start", "_Z14lyra_gui_startP13_lv_display_t", display, expected=0)
    def record_queue(event):
        tracks, selected, position = struct.unpack(
            "<3I", read_app(symbol["denver_queue_snapshot_report"], 12))
        journal.record(event, tracks=tracks, selected=selected if tracks else None,
                       position_ms=position)

    if sd_state:
        record_queue("sd_queue_loaded")
    linked("first_timer_handler", "lv_timer_handler")
    journal.record("stock_heap_after_gui", **stock_heap_snapshot(read))
    result = None
    if interactive_seconds is not None:
        linked("begin_player_loop", "lyra_denver_begin_loop", 1)
        print("On Denver, open Music Library → Songs, play a track, then use Back to exit Lyra.", flush=True)
        next_sample = next_clock = next_display = time.monotonic()
        deadline = next_sample + interactive_seconds
        previous_touch = previous_display = previous_gain = previous_eq = None
        last_seek = 0
        last_app_scan = last_photo = 0
        seek_report = symbol["lyra_denver_seek_report"]
        eq_gains = symbol.get("denver_eq_gains")

        def record_equalizer():
            nonlocal previous_eq
            if eq_gains is None:
                return
            gains = struct.unpack("<5h", read_app(eq_gains, 10))
            if gains != previous_eq:
                journal.record("player_equalizer", bands_tenths_db=gains)
                previous_eq = gains

        def record_seek():
            nonlocal last_seek
            attempts, position, format_code, paused, result, landed = struct.unpack(
                "<4IiI", read_app(seek_report, 24))
            if attempts != last_seek:
                journal.record("player_seek", attempts=attempts, position_ms=position,
                               format={0: "mp3", 1: "wav", 2: "aiff", 3: "flac", 4: "alac"}.get(format_code, "unknown"),
                               paused=bool(paused),
                               result=result, landed_ms=landed if result == 0 else None)
                last_seek = attempts

        while time.monotonic() < deadline:
            update_started = time.monotonic()
            if linked("player_update", "lyra_denver_step", announce=False):
                break
            now = time.monotonic()
            if now - update_started >= 0.120 and "denver_step_diag" in symbol:
                trace = struct.unpack("<33I", read_app(symbol["denver_step_diag"], 132))
                names = ("back", "audio_before", "input", "catalog", "keys", "lvgl",
                         "swipe", "audio_after")
                journal.record("slow_player_update", host_ms=round((now - update_started) * 1000, 1),
                               device_ms=trace[1], phases_ms=dict(zip(names, trace[3:11])),
                               input_read_ms=trace[19], frame_begin_ms=trace[20],
                               frame_strip_ms=trace[21], frame_present_ms=trace[22],
                               frame_audio_ms=trace[23], screen_build_ms=trace[24],
                               root_style_ms=trace[25], status_bar_ms=trace[26],
                               refresh_ms=trace[29], refresh_buffer_bytes=trace[30],
                               refresh_strips=trace[31], layout_audio_ms=trace[32])
            if now >= next_sample:
                x, y, _, released, special = struct.unpack("<5I", read(STOCK_TOUCH_STATE + 12, 20))
                state = x, y, released, special
                if state != previous_touch:
                    journal.record("player_touch", x=x, y=y, released=released, special=special)
                    previous_touch = state
                gain = read(STOCK_DAC_VOLUME, 1)[0]
                if gain != previous_gain:
                    journal.record("player_dac_gain", value=gain, stock_maximum=90)
                    previous_gain = gain
                next_sample = now + 0.04
            if now >= next_clock:
                record_equalizer()
                if debug_flags and "denver_audio_trace" in symbol:
                    stats = struct.unpack("<6I", read_app(symbol["denver_audio_trace"], 24))
                    fields = ("mp3_slots", "pcm_buffer_bytes", "refills", "max_refill_ms",
                              "pcm_underruns", "pcm_start_failure")
                    journal.record("player_audio_trace", **dict(zip(fields, stats)))
                    if "denver_mp3_start_trace" in symbol:
                        start = struct.unpack("<5I", read_app(symbol["denver_mp3_start_trace"], 20))
                        journal.record("mp3_start_trace", heap_bytes=start[0], attempts=start[1],
                                       init_result=start[2], stock_status=start[3],
                                       stock_callback=hex(start[4]))
                ticks, = struct.unpack("<I", read(STOCK_TICKS, 4))
                journal.record("player_clock", ticks=ticks)
                if read_decoder is not None:
                    pcm = sample_pcm(read, read_decoder)
                    if pcm:
                        journal.record("player_pcm_level", **pcm)
                next_clock = now + 2
            if now >= next_display:
                record_seek()
                sample = display_sample(symbol, read_app)
                if sample["view"] in (10, 11) and "denver_app_scan_report" in symbol:
                    seq, root, read_error, limited, count = struct.unpack(
                        "<5i", read_app(symbol["denver_app_scan_report"], 20))
                    if seq != last_app_scan:
                        journal.record("player_app_scan", view=sample["view"], root_result=root,
                                       directory_error=read_error, memory_limited=bool(limited), files=count)
                        last_app_scan = seq
                if sample["view"] == 22 and "denver_photo_report" in symbol:
                    seq, heap, w, h, pw, ph, memory_error = struct.unpack(
                        "<7I", read_app(symbol["denver_photo_report"], 28))
                    if seq != last_photo:
                        journal.record("player_photo", largest_free_block=heap, source_size=[w, h],
                                       preview_size=[pw, ph], memory_error=bool(memory_error))
                        last_photo = seq
                if sample != previous_display:
                    if sample["failed_frames"] and (previous_display is None or
                            sample["failed_frames"] != previous_display["failed_frames"]):
                        pending, *free_lists = [struct.unpack("<I", read(address, 4))[0]
                                                for address in (STOCK_LCD_PENDING, *STOCK_LCD_FREE_LISTS)]
                        pending_buffer = None
                        if not pending % 4 and 0x02000000 <= pending <= 0x020FFFF8:
                            address, = struct.unpack("<I", read(pending + 4, 4))
                            pending_buffer = hex(address)
                        journal.record("player_lcd_queue", pending=hex(pending),
                                       pending_buffer=pending_buffer, free_lists=[hex(head) for head in free_lists])
                    address = sample["last_buffer"]
                    if address in STOCK_LCD_BUFFERS:
                        pixels = b"".join(read(address + y * 256, 240) for y in (64, 128, 192, 256))
                        journal.record("player_display", **sample, pixel_sample_sha256=hashlib.sha256(pixels).hexdigest())
                    else:
                        journal.record("player_display", **sample)
                    previous_display = sample
                next_display = now + 0.2
            time.sleep(0.002)
        else:
            print("The interactive test timed out. Cleaning up.", flush=True)
        record_seek()
        record_equalizer()
        result = linked("player_result", "lyra_denver_result", announce=False)
        if sd_state and result & 8:
            saved = linked("save_sd_state", "lyra_denver_save_state", announce=False)
            journal.record("sd_state_saved", result=saved)
            record_queue("sd_queue_snapshot")
            print("Lyra state saved." if saved == 0 else f"Lyra state save failed ({saved:#x}).", flush=True)
        else:
            linked("audio_stop", "_ZN4lyra5audio13stop_and_waitEm")
    linked("display_detach", "_Z18denver_lvgl_detachv")
    linked("lvgl_deinit", "lv_deinit")
    linked("media_shutdown", "_ZN4lyra5media8shutdownEm", expected=0)
    linked("runtime_cleanup", "denver_runtime_cleanup")
    return result
