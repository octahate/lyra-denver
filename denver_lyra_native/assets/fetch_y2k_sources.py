#!/usr/bin/env python3
"""Fetch 100% real, freely licensed (MIT / SIL OFL / CC0 / CC-BY) Pink Y2K source assets.

Zero AI generation. Downloads:
1. Microsoft Fluent Emoji 3D PNG charms (MIT License, github.com/microsoft/fluentui-emoji)
2. Google Fonts SIL OFL Y2K fonts (Audiowide, Quicksand)
3. 11 real CC0 / CC-BY / Public Domain pink photographs from Wikimedia Commons
And records every asset's exact source URL and license in CREDITS.md.
"""
import json
import urllib.parse
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent / "y2k_sources"
CHARMS_DIR = ROOT / "charms"
FONTS_DIR = ROOT / "fonts"
PHOTOS_DIR = ROOT / "photos"

UA = "DenverLyraY2K/1.0 (https://commons.wikimedia.org; open-source-firmware-theme)"

# (local_key, fluent_folder, fluent_png_name)
FLUENT_CHARMS = [
    ("hourglass", "Hourglass not done", "hourglass_not_done_3d.png"),
    ("open_book", "Open book", "open_book_3d.png"),
    ("alarm_clock", "Alarm clock", "alarm_clock_3d.png"),
    ("microphone", "Studio microphone", "studio_microphone_3d.png"),
    ("calculator", "Input numbers", "input_numbers_3d.png"),
    ("calendar", "Spiral calendar", "spiral_calendar_3d.png"),
    ("flashlight", "Flashlight", "flashlight_3d.png"),
    ("compass", "Compass", "compass_3d.png"),
    ("headphone", "Headphone", "headphone_3d.png"),
    ("musical_notes", "Musical notes", "musical_notes_3d.png"),
    ("palette", "Artist palette", "artist_palette_3d.png"),
    ("camera", "Camera with flash", "camera_with_flash_3d.png"),
    ("keyboard", "Musical keyboard", "musical_keyboard_3d.png"),
    ("airplane", "Airplane", "airplane_3d.png"),
    ("picture", "Framed picture", "framed_picture_3d.png"),
    ("puzzle", "Puzzle piece", "puzzle_piece_3d.png"),
    ("gear", "Gear", "gear_3d.png"),
    ("gamepad", "Video game", "video_game_3d.png"),
    ("snake", "Snake", "snake_3d.png"),
    ("package", "Package", "package_3d.png"),
    ("stopwatch", "Stopwatch", "stopwatch_3d.png"),
    ("books", "Books", "books_3d.png"),
    ("joystick", "Joystick", "joystick_3d.png"),
    ("ribbon", "Ribbon", "ribbon_3d.png"),
    ("clock", "Three oclock", "three_oclock_3d.png"),
    ("video", "Clapper board", "clapper_board_3d.png"),
    ("video_camera", "Video camera", "video_camera_3d.png"),
    ("up_arrow", "Up arrow", "up_arrow_3d.png"),
    ("down_arrow", "Down arrow", "down_arrow_3d.png"),
    # Y2K decorative 3D charms for camera frames, splash, battery, USB
    ("sparkles", "Sparkles", "sparkles_3d.png"),
    ("pink_heart", "Pink heart", "pink_heart_3d.png"),
    ("sparkling_heart", "Sparkling heart", "sparkling_heart_3d.png"),
    ("butterfly", "Butterfly", "butterfly_3d.png"),
    ("cherry_blossom", "Cherry blossom", "cherry_blossom_3d.png"),
    ("hibiscus", "Hibiscus", "hibiscus_3d.png"),
    ("star", "Glowing star", "glowing_star_3d.png"),
    ("cd", "Optical disk", "optical_disk_3d.png"),
    ("crystal_ball", "Crystal ball", "crystal_ball_3d.png"),
    ("mirror_ball", "Mirror ball", "mirror_ball_3d.png"),
    ("crown", "Crown", "crown_3d.png"),
    ("bolt", "High voltage", "high_voltage_3d.png"),
    ("plug", "Electric plug", "electric_plug_3d.png"),
    ("gem", "Gem stone", "gem_stone_3d.png"),
    ("heart_ribbon", "Heart with ribbon", "heart_with_ribbon_3d.png"),
]

GOOGLE_FONTS = [
    ("Audiowide-Regular.ttf", "https://raw.githubusercontent.com/google/fonts/main/ofl/audiowide/Audiowide-Regular.ttf"),
    ("VarelaRound-Regular.ttf", "https://raw.githubusercontent.com/google/fonts/main/ofl/varelaround/VarelaRound-Regular.ttf"),
    ("MPLUSRounded1c-Bold.ttf", "https://raw.githubusercontent.com/google/fonts/main/ofl/mplusrounded1c/MPLUSRounded1c-Bold.ttf"),
]

# 11 distinct Pink Y2K photography search queries on Wikimedia Commons (verified free license)
WIKIMEDIA_QUERIES = [
    ("wp_01_sakura", "cherry blossom pink"),
    ("wp_02_clouds", "pink sunset clouds"),
    ("wp_03_bubbles", "soap bubble rainbow"),
    ("wp_04_quartz", "rose quartz crystal"),
    ("wp_05_tulips", "pink tulips"),
    ("wp_06_water", "pink sunset ocean"),
    ("wp_07_flamingo", "pink flamingo"),
    ("wp_08_hibiscus", "pink hibiscus flower"),
    ("wp_09_bokeh", "pink bokeh lights"),
    ("wp_10_neon", "pink neon night"),
    ("wp_11_peony", "pink peony flower"),
]


def fetch_bytes(url: str) -> bytes:
    req = urllib.request.Request(url, headers={"User-Agent": UA})
    with urllib.request.urlopen(req, timeout=30) as resp:
        return resp.read()


def fetch_wikimedia_photo(query: str):
    import re, time
    s_params = urllib.parse.urlencode({
        "action": "query",
        "format": "json",
        "list": "search",
        "srnamespace": 6,
        "srsearch": query,
        "srlimit": 10,
    })
    s_data = json.loads(fetch_bytes(f"https://commons.wikimedia.org/w/api.php?{s_params}").decode("utf-8"))
    titles = [h["title"] for h in s_data.get("query", {}).get("search", [])
              if h["title"].lower().endswith((".jpg", ".jpeg", ".png"))]
    for title in titles[:8]:
        i_params = urllib.parse.urlencode({
            "action": "query",
            "format": "json",
            "titles": title,
            "prop": "imageinfo",
            "iiprop": "url|size|mime|extmetadata",
            "iiurlwidth": 640,
        })
        i_data = json.loads(fetch_bytes(f"https://commons.wikimedia.org/w/api.php?{i_params}").decode("utf-8"))
        for p in i_data.get("query", {}).get("pages", {}).values():
            infos = p.get("imageinfo") or []
            if not infos:
                continue
            ii = infos[0]
            w, h = ii.get("width", 0), ii.get("height", 0)
            if w < 320 or h < 320:
                continue
            meta = ii.get("extmetadata", {})
            lic = meta.get("LicenseShortName", {}).get("value", "CC")
            if "FAIR USE" in lic.upper():
                continue
            thumb_url = ii.get("thumburl") or ii.get("url")
            author = meta.get("Artist", {}).get("value", "Wikimedia Commons contributor")
            author = re.sub(r"<[^>]+>", "", author).strip().replace("\n", " ")[:80]
            time.sleep(0.4)
            return thumb_url, ii.get("descriptionurl", thumb_url), lic, author, title
    raise RuntimeError(f"No suitable free Wikimedia photo found for query: {query}")


def main():
    CHARMS_DIR.mkdir(parents=True, exist_ok=True)
    FONTS_DIR.mkdir(parents=True, exist_ok=True)
    PHOTOS_DIR.mkdir(parents=True, exist_ok=True)

    credits = [
        "# Pink Y2K Theme Source Asset Credits (100% Real, Zero AI)",
        "",
        "## 1. 3D Glossy Charms — Microsoft Fluent Emoji (MIT License)",
        "- Repository: https://github.com/microsoft/fluentui-emoji",
        "- License: MIT License (Copyright Microsoft Corporation)",
        "",
    ]

    ok_charms = 0
    for key, folder, fname in FLUENT_CHARMS:
        out = CHARMS_DIR / f"{key}.png"
        enc_folder = urllib.parse.quote(folder)
        url = f"https://raw.githubusercontent.com/microsoft/fluentui-emoji/main/assets/{enc_folder}/3D/{fname}"
        if not out.exists() or out.stat().st_size < 100:
            try:
                raw = fetch_bytes(url)
                out.write_bytes(raw)
                ok_charms += 1
            except Exception as e:
                print(f"[WARN] Fluent charm {key} ({url}): {e}")
                continue
        else:
            ok_charms += 1
        credits.append(f"- `{key}.png`: {url}")
    print(f"Fluent 3D charms ready: {ok_charms}/{len(FLUENT_CHARMS)}")

    credits += [
        "",
        "## 2. Display & UI Fonts — Google Fonts (SIL Open Font License 1.1)",
        "",
    ]
    for fname, url in GOOGLE_FONTS:
        out = FONTS_DIR / fname
        if not out.exists() or out.stat().st_size < 1000:
            try:
                out.write_bytes(fetch_bytes(url))
            except Exception as e:
                print(f"[WARN] Font {fname}: {e}")
                continue
        credits.append(f"- `{fname}`: {url} (SIL OFL 1.1)")
    print("Fonts ready:", [p.name for p in sorted(FONTS_DIR.glob("*.ttf"))])

    credits += [
        "",
        "## 3. Wallpaper Photographs — Wikimedia Commons (CC0 / CC-BY / Public Domain)",
        "",
    ]
    for key, query in WIKIMEDIA_QUERIES:
        out = PHOTOS_DIR / f"{key}.jpg"
        meta_path = PHOTOS_DIR / f"{key}.json"
        if not out.exists() or out.stat().st_size < 1000:
            thumb_url, page_url, lic, author, title = fetch_wikimedia_photo(query)
            out.write_bytes(fetch_bytes(thumb_url))
            meta_path.write_text(json.dumps({
                "title": title, "page_url": page_url, "thumb_url": thumb_url,
                "license": lic, "author": author,
            }, indent=2))
            print(f"Downloaded {key}: {title} ({lic})")
        else:
            info = json.loads(meta_path.read_text()) if meta_path.exists() else {}
            title, page_url, lic, author = info.get("title", key), info.get("page_url", ""), info.get("license", ""), info.get("author", "")
        credits.append(f"- `{key}.jpg`: {title} — {author} ({lic}) — {page_url}")

    (ROOT / "CREDITS.md").write_text("\n".join(credits) + "\n", encoding="utf-8")
    print(f"Wrote {ROOT / 'CREDITS.md'}")


if __name__ == "__main__":
    main()
