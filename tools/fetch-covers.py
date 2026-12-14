#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fill Loquat's cover cache from public title databases.

Loquat shows a cover from ``covers/<TITLEID>.<ext>`` before falling back to the icon embedded
in a game file. Some dumps (notably many Switch 2 ``.nup`` packages) carry no icon at all, so
this helper scans a library's NUP packages and loose ``main.npdm`` files for title IDs and
downloads the official eShop artwork that public databases already index. Switch 2 titles that
those databases do not list fall back to the square artwork on Nintendo's store pages. Anything
it still cannot find is listed at the end so it can be added by hand with *Set Cover Image...*
in Loquat.

Examples::

    tools/fetch-covers.py ~/Desktop/"Switch 2 Roms"
    tools/fetch-covers.py --covers ~/.local/share/eden/covers --id 0400C3F00006E000
"""

from __future__ import annotations

import argparse
import json
import os
import re
import struct
import sys
import unicodedata
import urllib.error
import urllib.request
from pathlib import Path

TITLEDB_REGIONS = ("US.en", "JP.ja")
TITLEDB_URL = "https://raw.githubusercontent.com/blawar/titledb/master/{}.json"
TINFOIL_URL = "https://tinfoil.media/ti/{title_id}/256/256"
NLIB_URL = "https://api.nlib.cc/nx/{title_id}/icon"
NINTENDO_STORE_SITEMAP = "https://www.nintendo.com/us/store/sitemap.xml"
NINTENDO_STORE_PRODUCT = "https://www.nintendo.com/us/store/products/{slug}/"
NINTENDO_STORE_IMAGE = "https://assets.nintendo.com/image/upload/q_auto/f_auto/"
USER_AGENT = "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 Loquat-Cover-Fetch/1.0"

STORE_EDITION_WORDS = {
    "deluxe",
    "complete",
    "definitive",
    "collector",
    "collectors",
    "bundle",
    "edition",
    "upgrade",
    "expansion",
    "digital",
    "steelbook",
    "pack",
    "pass",
    "dlc",
}
STORE_STOP_WORDS = {
    "the",
    "and",
    "of",
    "for",
    "a",
    "to",
    "in",
    "on",
    "with",
    "switch",
    "2",
}
STORE_MERCHANDISE_WORDS = {
    "amiibo",
    "plush",
    "keychain",
    "sweatshirt",
    "shirt",
    "poster",
    "figure",
    "mug",
    "bag",
    "case",
    "controller",
    "headset",
    "wallet",
    "notebook",
    "patch",
    "pin",
    "statue",
    "replica",
    "soundtrack",
    "artbook",
}

GAME_EXTENSIONS = {".nup", ".nsp", ".xci", ".nsz", ".xcz"}
TITLE_ID_IN_NAME = re.compile(r"\[([0-9A-Fa-f]{16})\]")

IMAGE_EXTENSIONS = {
    b"\xff\xd8\xff": ".jpg",
    b"\x89PNG\r\n\x1a\n": ".png",
    b"GIF87a": ".gif",
    b"GIF89a": ".gif",
    b"BM": ".bmp",
}


def data_root() -> Path:
    """Return the data root Loquat uses, matching the emulator's portable/global rules."""
    override = os.environ.get("LOQUAT_DATA_DIR")
    if override:
        return Path(override).expanduser()
    data_home = Path(
        os.environ.get("XDG_DATA_HOME", Path.home() / ".local" / "share")
    ).expanduser()
    for name in ("orchid", "eden"):
        candidate = data_home / name
        if candidate.is_dir():
            return candidate
    return data_home / "orchid"


def default_covers_dir() -> Path:
    return data_root() / "covers"


def base_title_id(title_id: int) -> int:
    return title_id & 0xFFFFFFFFFFFFE000


def is_switch2_title(title_id: int) -> bool:
    return (title_id >> 56) == 0x04


def switch1_id(title_id: int) -> int:
    return (title_id & 0x00FFFFFFFFFFFFFF) | 0x0100000000000000


def read_npdm_title_id(path: Path) -> int | None:
    """Read the program ID from an exefs main.npdm."""
    try:
        with path.open("rb") as file:
            header = file.read(0x80)
            if len(header) < 0x80 or header[:4] != b"META":
                return None
            aci_offset = struct.unpack_from("<I", header, 0x70)[0]
            file.seek(aci_offset)
            aci = file.read(0x40)
    except (OSError, struct.error):
        return None
    if len(aci) < 0x18 or aci[:4] != b"ACI0":
        return None
    return struct.unpack_from("<Q", aci, 0x10)[0]


def read_nup_title_ids(path: Path) -> list[int]:
    """Read package title IDs from a NUP superblock/TOC without decompressing anything."""
    try:
        with path.open("rb") as file:
            header = file.read(0x80)
            if len(header) != 0x80 or header[:4] != b"NUP\x01":
                return []
            toc_offset = struct.unpack_from("<Q", header, 0x08)[0]
            package_count = struct.unpack_from("<I", header, 0x48)[0]
            file.seek(toc_offset + 0x30)  # TOC header is 0x30 bytes.
            records = file.read(0x40 * package_count)
    except OSError:
        return []

    title_ids: list[int] = []
    base_id: int | None = None
    for index in range(package_count):
        offset = index * 0x40
        if offset + 0x19 > len(records):
            break
        title_id, _root, _exefs, _romfs, _version = struct.unpack_from("<QIIII", records, offset)
        kind = records[offset + 0x18]  # 0 = base game, 1 = update, 2 = add-on.
        title_ids.append(title_id)
        if kind == 0 and base_id is None:
            base_id = title_id
    if base_id is not None:
        title_ids.remove(base_id)
        title_ids.insert(0, base_id)
    return title_ids


def collect_title_ids(paths: list[Path]) -> dict[int, str]:
    """Map title ID -> display name for every game found under the given paths."""
    found: dict[int, str] = {}
    seen_files = 0
    for root in paths:
        if root.is_file():
            candidates = [root]
        elif root.is_dir():
            candidates = root.rglob("*")
        else:
            continue
        for path in candidates:
            if not path.is_file():
                continue
            seen_files += 1
            name = path.name
            ids: list[int] = []
            if path.suffix.lower() in GAME_EXTENSIONS:
                if path.suffix.lower() == ".nup":
                    ids = read_nup_title_ids(path)
                if not ids:
                    ids = [int(match, 16) for match in TITLE_ID_IN_NAME.findall(name)]
            elif path.name == "main.npdm":
                title_id = read_npdm_title_id(path)
                if title_id is None:
                    continue
                ids = [title_id]
                try:
                    relative = path.relative_to(root).parts
                except ValueError:
                    relative = path.parts
                name = relative[0] if len(relative) > 1 else path.parent.parent.name
            for title_id in ids:
                found.setdefault(base_title_id(title_id), name)
    print(f"Scanned {seen_files} file(s); found {len(found)} title ID(s).")
    return found


def load_titledb(cache_dir: Path) -> dict[str, dict]:
    """Merge the region databases into one id -> entry mapping, caching the downloads."""
    cache_dir.mkdir(parents=True, exist_ok=True)
    merged: dict[str, dict] = {}
    for region in TITLEDB_REGIONS:
        cache = cache_dir / f"titledb-{region}.json"
        if not cache.is_file():
            url = TITLEDB_URL.format(region)
            print(f"Downloading {region} title database...")
            try:
                request = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
                with urllib.request.urlopen(request, timeout=120) as response:
                    cache.write_bytes(response.read())
            except (OSError, urllib.error.URLError) as error:
                print(f"  could not download {region}: {error}", file=sys.stderr)
                continue
        try:
            entries = json.loads(cache.read_text(encoding="utf-8"))
        except (OSError, ValueError) as error:
            print(f"  could not read {cache}: {error}", file=sys.stderr)
            continue
        for entry in entries.values():
            title_id = str(entry.get("id") or "").upper()
            if title_id:
                merged.setdefault(title_id, entry)
    return merged


def title_id_candidates(title_id: int) -> list[int]:
    base = base_title_id(title_id)
    candidates: list[int] = [title_id]
    if base != title_id:
        candidates.append(base)
    if is_switch2_title(title_id):
        # A Switch 2 title never reuses the 0100... ID of its Switch 1 release: that artwork
        # is the previous generation's box art, including "Nintendo Switch 2 Edition" entries
        # whose cover and icon are stored under the original game's ID.
        return candidates
    for candidate in (switch1_id(base), switch1_id(title_id)):
        if candidate not in candidates:
            candidates.append(candidate)
    return candidates


def lookup_entry(titledb: dict[str, dict], title_id: int) -> dict | None:
    for candidate in title_id_candidates(title_id):
        entry = titledb.get(f"{candidate:016X}")
        if entry is not None:
            return entry
    if is_switch2_title(title_id):
        return None
    suffix = f"{title_id & 0x00FFFFFFFFFFFFFF:014X}"
    for key, entry in titledb.items():
        if key.endswith(suffix):
            return entry
    return None


def image_extension(data: bytes) -> str | None:
    for magic, extension in IMAGE_EXTENSIONS.items():
        if data.startswith(magic):
            return extension
    if len(data) >= 12 and data[:4] == b"RIFF" and data[8:12] == b"WEBP":
        return ".webp"
    return None


def download(url: str, timeout: int = 15) -> bytes | None:
    try:
        request = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
        with urllib.request.urlopen(request, timeout=timeout) as response:
            if response.status != 200:
                return None
            return response.read()
    except (OSError, urllib.error.URLError, ValueError):
        return None


def clean_store_name(name: str) -> str:
    name = re.sub(r"\[[^\]]*\]", " ", name)
    name = re.sub(r"\([^)]*\)", " ", name)
    name = re.sub(r"\.(?:nup|nsp|xci|nsz|xcz)$", "", name, flags=re.IGNORECASE)
    name = name.replace("_", " ")
    name = re.sub(r"\bnetwork test ver\b", " ", name, flags=re.IGNORECASE)
    name = re.sub(r"\bswitch 2 edition\b", " ", name, flags=re.IGNORECASE)
    name = re.sub(r"\bbase game\b", " ", name, flags=re.IGNORECASE)
    name = re.sub(r"\bupdate\b", " ", name, flags=re.IGNORECASE)
    return " ".join(name.split())


def store_words(text: str) -> list[str]:
    text = unicodedata.normalize("NFKD", text)
    text = text.encode("ascii", "ignore").decode("ascii")
    text = text.lower().replace("&", " and ")
    return [word for word in re.split(r"[^a-z0-9]+", text) if word]


def stem_word(word: str) -> str:
    """Collapse simple plurals so library folder names match store slugs."""
    if len(word) > 3 and word.endswith("s") and not word.endswith("ss"):
        return word[:-1]
    return word


def store_slug_words(slug: str) -> list[str]:
    words = store_words(slug)
    for suffix in (["switch", "2"], ["switch"]):
        if words[-len(suffix) :] == suffix:
            return words[: -len(suffix)]
    return words


def is_switch2_slug(slug: str) -> bool:
    return (
        slug.endswith("-switch-2")
        or "-nintendo-switch-2-edition" in slug
        or slug.startswith("nintendo-switch-2-")
    )


def score_store_slug(name_words: list[str], slug: str) -> float:
    slug_words = store_slug_words(slug)
    if not name_words or not slug_words:
        return 0.0
    name_set = {stem_word(word) for word in name_words}
    slug_set = {stem_word(word) for word in slug_words}
    score = len(name_set & slug_set) / len(name_set)
    if slug_set == name_set:
        score += 1.0
    for word in slug_set:
        if word in STORE_MERCHANDISE_WORDS and word not in name_set:
            score -= 0.5
        elif word in STORE_EDITION_WORDS and word not in name_set:
            score -= 0.15
    return score


def load_nintendo_store_sitemap(cache_dir: Path) -> list[str]:
    cache_dir.mkdir(parents=True, exist_ok=True)
    cache = cache_dir / "nintendo-store-sitemap.xml"
    if not cache.is_file():
        print("Downloading Nintendo store sitemap...")
        data = download(NINTENDO_STORE_SITEMAP, timeout=120)
        if data is None:
            return []
        cache.write_bytes(data)
    try:
        text = cache.read_text(encoding="utf-8")
    except OSError:
        return []
    slugs: list[str] = []
    for slug in re.findall(r"/us/store/products/([a-z0-9-]+)/", text):
        if slug not in slugs:
            slugs.append(slug)
    return slugs


def store_candidates(title_id: int, name: str, slugs: list[str]) -> list[str]:
    name_words = store_words(clean_store_name(name))
    core_words = {
        stem_word(word)
        for word in name_words
        if word not in STORE_STOP_WORDS | STORE_EDITION_WORDS
    }
    wants_switch2 = is_switch2_title(title_id)
    scored: list[tuple[float, str]] = []
    for slug in slugs:
        if wants_switch2 != is_switch2_slug(slug):
            continue
        slug_words = {stem_word(word) for word in store_slug_words(slug)}
        if wants_switch2 and {"upgrade", "pack"} <= slug_words:
            continue
        if core_words and not core_words <= slug_words:
            continue
        score = score_store_slug(name_words, slug)
        if score >= 0.3:
            scored.append((score, slug))
    scored.sort(key=lambda item: (-item[0], len(item[1])))
    return [slug for _score, slug in scored[:8]]


def extract_store_square_image(page: bytes, product_url: str) -> str | None:
    match = re.search(
        r'<script id="__NEXT_DATA__" type="application/json">(.*?)</script>',
        page.decode("utf-8", "replace"),
        re.DOTALL,
    )
    if match is None:
        return None
    try:
        data = json.loads(match.group(1))
    except ValueError:
        return None

    matches: list[tuple[str, str]] = []

    def walk(node) -> None:
        if isinstance(node, dict):
            image = None
            for key, value in node.items():
                if key.startswith("productImage(") and isinstance(value, dict):
                    image = value.get("url") or value.get("publicId")
            seo = node.get("seo")
            canonical = seo.get("canonicalUrl") if isinstance(seo, dict) else None
            if image and canonical:
                matches.append((canonical.rstrip("/"), image))
            for value in node.values():
                walk(value)
        elif isinstance(node, list):
            for value in node:
                walk(value)

    walk(data)
    for canonical, image in matches:
        if canonical == product_url.rstrip("/"):
            return image
    return None


def fetch_nintendo_store_cover(title_id: int, name: str, slugs: list[str]) -> tuple[bytes, str] | None:
    for slug in store_candidates(title_id, name, slugs):
        product_url = NINTENDO_STORE_PRODUCT.format(slug=slug)
        page = download(product_url, timeout=30)
        if page is None:
            continue
        image_url = extract_store_square_image(page, product_url)
        if not image_url:
            continue
        if not image_url.startswith("http"):
            image_url = NINTENDO_STORE_IMAGE + image_url
        data = download(image_url, timeout=30)
        if data is None:
            continue
        extension = image_extension(data)
        if extension is not None:
            return data, extension
    return None


def fetch_cover(title_id: int, entry: dict | None) -> tuple[bytes, str] | None:
    candidates: list[str] = []
    if entry is not None:
        icon_url = entry.get("iconUrl") or ""
        if icon_url:
            candidates.append(icon_url)
    for candidate in title_id_candidates(title_id):
        candidates.append(TINFOIL_URL.format(title_id=f"{candidate:016X}"))
    for candidate in title_id_candidates(title_id):
        candidates.append(NLIB_URL.format(title_id=f"{candidate:016X}"))

    for url in candidates:
        data = download(url)
        if not data:
            continue
        extension = image_extension(data)
        if extension is not None:
            return data, extension
    return None


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Download missing Loquat cover art from public title databases."
    )
    parser.add_argument(
        "paths",
        nargs="*",
        type=Path,
        help="game files or directories to scan (default: the current directory)",
    )
    parser.add_argument(
        "--covers",
        type=Path,
        default=None,
        help="output directory (default: <orchid data>/covers)",
    )
    parser.add_argument(
        "--id",
        dest="title_ids",
        action="append",
        default=[],
        metavar="TITLEID",
        help="extra 16-digit title ID to fetch, even if it is not in the library",
    )
    parser.add_argument(
        "--list",
        action="store_true",
        help="print the title IDs found in the library and exit",
    )
    parser.add_argument(
        "--refresh",
        action="store_true",
        help="download covers again for titles that already have one",
    )
    args = parser.parse_args()

    paths = args.paths or [Path.cwd()]
    covers = args.covers.expanduser() if args.covers else default_covers_dir()
    covers.mkdir(parents=True, exist_ok=True)

    found = collect_title_ids(paths)
    for raw in args.title_ids:
        try:
            found.setdefault(base_title_id(int(raw, 16)), raw)
        except ValueError:
            parser.error(f"invalid title ID: {raw}")

    if not found:
        print("No title IDs found. Pass a game directory or use --id.")
        return 1

    if args.list:
        for title_id, name in found.items():
            print(f"{title_id:016X}  {name}")
        return 0

    titledb = load_titledb(covers.parent / "titledb-cache")
    downloaded = skipped = 0
    missing: list[tuple[int, str]] = []
    store_slugs: list[str] | None = None

    for title_id, name in found.items():
        existing = [
            covers / f"{title_id:016X}{extension}"
            for extension in (".png", ".jpg", ".jpeg", ".webp", ".bmp", ".gif")
            if (covers / f"{title_id:016X}{extension}").is_file()
        ]
        if existing and not args.refresh:
            skipped += 1
            continue

        entry = lookup_entry(titledb, title_id)
        label = (entry or {}).get("name") or name
        result = fetch_cover(title_id, entry)
        if result is None:
            if store_slugs is None:
                store_slugs = load_nintendo_store_sitemap(covers.parent / "titledb-cache")
            result = fetch_nintendo_store_cover(title_id, label, store_slugs)
        if result is None:
            if existing:
                skipped += 1
                print(f"  kept     {title_id:016X}  {label} (no replacement found)")
                continue
            missing.append((title_id, label))
            print(f"  missing  {title_id:016X}  {label}")
            continue

        data, extension = result
        target = covers / f"{title_id:016X}{extension}"
        for old in existing:
            if old != target:
                old.unlink(missing_ok=True)
        target.write_bytes(data)
        downloaded += 1
        print(f"  saved    {title_id:016X}  {label}")

    print()
    print(f"Downloaded {downloaded}, already present {skipped}, unavailable {len(missing)}.")
    if missing:
        print(f"Add these by hand with Set Cover Image... in Loquat, or drop files into {covers}:")
        for title_id, label in missing:
            print(f"  {title_id:016X}  {label}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
