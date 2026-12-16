#!/usr/bin/env python3
"""Generate a zero-relocation packed English string table for Denver.

Replaces kCatalog's 936 char* pointers (+ 11.2 KiB of R_OR1K_RELATIVE entries in
.rela.dyn and ~3 KiB of unused ESP32-only strings) with one flat char pool and
uint16_t offsets in .rodata.
"""
import ast
import re
import sys
from pathlib import Path

GUI_SOURCES = [
    "lyra_gui.cpp",
    "lyra_font.cpp",
    "gui/lyra_gui_state.cpp",
    "gui/lifecycle/lyra_gui_lifecycle.cpp",
    "gui/shared/lyra_gui_status_artwork.cpp",
    "gui/shared/lyra_gui_theme_widgets.cpp",
    "gui/apps/lyra_gui_apps.cpp",
    "gui/queue/lyra_gui_queue_core.cpp",
    "gui/queue/lyra_gui_queue_view.cpp",
    "gui/library/lyra_gui_library_rows.cpp",
    "gui/library/lyra_gui_library_screens.cpp",
    "gui/library/lyra_gui_file_viewer.cpp",
    "gui/library/lyra_gui_folder_playlist.cpp",
    "gui/library/lyra_gui_page_jump.cpp",
    "gui/search/lyra_gui_search.cpp",
    "gui/track_details/lyra_gui_track_details.cpp",
    "gui/track_details/lyra_gui_track_details_player_art.cpp",
    "gui/now_playing/lyra_gui_now_playing.cpp",
    "gui/now_playing/lyra_gui_player_tools.cpp",
    "gui/settings/lyra_gui_settings_system.cpp",
]


def eval_c_str(expr: str) -> bytes:
    parts = re.findall(r'"(?:\\.|[^"\\])*"', expr)
    if not parts:
        raise ValueError(f"Expected C string literal, got: {expr!r}")
    text = "".join(ast.literal_eval(p) for p in parts)
    return text.encode("utf-8")


def parse_catalog(inc_text: str):
    entries = []
    for m in re.finditer(r"LYRA_I18N_(ENTRY|COUNT)\s*\(", inc_text):
        kind = m.group(1)
        start = m.end()
        depth = 1
        in_str = False
        esc = False
        i = start
        while i < len(inc_text) and depth > 0:
            c = inc_text[i]
            if in_str:
                if esc:
                    esc = False
                elif c == "\\":
                    esc = True
                elif c == '"':
                    in_str = False
            else:
                if c == '"':
                    in_str = True
                elif c == "(":
                    depth += 1
                elif c == ")":
                    depth -= 1
            i += 1
        body = inc_text[start : i - 1]
        id_m = re.match(r"\s*([A-Za-z0-9_]+)\s*,(.*)", body, re.S)
        if not id_m:
            raise ValueError(f"Malformed catalog entry: {body[:60]!r}")
        name = id_m.group(1)
        rest = id_m.group(2)
        args = []
        cur = []
        in_str = False
        esc = False
        for ch in rest:
            if in_str:
                cur.append(ch)
                if esc:
                    esc = False
                elif ch == "\\":
                    esc = True
                elif ch == '"':
                    in_str = False
            else:
                if ch == '"':
                    in_str = True
                    cur.append(ch)
                elif ch == ",":
                    args.append("".join(cur).strip())
                    cur = []
                else:
                    cur.append(ch)
        if cur:
            args.append("".join(cur).strip())
        one = eval_c_str(args[0])
        many = eval_c_str(args[1]) if kind == "COUNT" else None
        entries.append((kind, name, one, many))
    return entries


def collect_used_ids(root: Path) -> set[str]:
    files = [root / "main" / s for s in GUI_SOURCES]
    files += list((root / "main").rglob("*.h"))
    files += list((root / "denver_lyra_native").glob("*.cpp"))
    files += list((root / "denver_lyra_native").glob("*.h"))
    used = {"LanguageEnglish"}
    for path in files:
        if path.name == "lyra_i18n.h" or not path.exists():
            continue
        text = path.read_text(errors="ignore")
        used.update(re.findall(r"StringId::([A-Za-z0-9_]+)", text))
    return used


def main() -> None:
    if len(sys.argv) != 2:
        raise SystemExit(f"Usage: {sys.argv[0]} <output.inc>")
    out_path = Path(sys.argv[1])
    native_dir = Path(__file__).resolve().parent
    root = native_dir.parent
    catalog_path = root / "tools/i18n/lyra_i18n_catalog.inc"

    entries = parse_catalog(catalog_path.read_text())
    used = collect_used_ids(root)

    pool = bytearray(b"\x00")
    interned: dict[bytes, int] = {b"": 0}

    def add_string(raw: bytes) -> int:
        if raw in interned:
            return interned[raw]
        off = len(pool)
        pool.extend(raw)
        pool.append(0)
        interned[raw] = off
        return off

    offsets = []
    many_cases = []
    used_count = 0
    for kind, name, one, many in entries:
        if name in used or kind == "COUNT":
            used_count += 1
            offsets.append(add_string(one))
            if kind == "COUNT":
                many_cases.append((name, add_string(many)))
        else:
            offsets.append(0)

    if len(pool) >= 65536:
        raise RuntimeError(f"Denver i18n pool overflow ({len(pool)} bytes >= 65536)")

    lines = [
        "/* Auto-generated by denver_lyra_native/generate_denver_i18n.py. Do not edit. */",
        f"/* Entries: {len(entries)} total, {used_count} active, {len(pool)} bytes pool, 0 relocs */",
        "static const unsigned char kDenverPool[] = {",
    ]
    for i in range(0, len(pool), 16):
        chunk = ", ".join(str(b) for b in pool[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("")
    lines.append("static const uint16_t kDenverOffsets[] = {")
    for i in range(0, len(offsets), 12):
        chunk = ", ".join(str(v) for v in offsets[i : i + 12])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append(
        "static_assert(sizeof(kDenverOffsets) / sizeof(kDenverOffsets[0]) == "
        'static_cast<size_t>(StringId::Count), "Denver i18n offset table mismatch");'
    )
    lines.append("")
    lines.append("static uint16_t denver_count_many_offset(StringId id)")
    lines.append("{")
    lines.append("    switch (id) {")
    for name, off in many_cases:
        lines.append(f"        case StringId::{name}: return {off}u;")
    lines.append("        default: return kDenverOffsets[index_of(id)];")
    lines.append("    }")
    lines.append("}")
    lines.append("")

    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text("\n".join(lines))
    print(
        f"denver_i18n: {len(entries)} ids ({used_count} active), "
        f"pool={len(pool)} B, offsets={len(offsets)*2} B, total={len(pool)+len(offsets)*2} B (0 relocs)"
    )


if __name__ == "__main__":
    main()
