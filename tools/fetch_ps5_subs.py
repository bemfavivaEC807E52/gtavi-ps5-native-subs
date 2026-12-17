#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Extract only the three subtitle resources from localizationplus-db-2026.12.7.

Requires Python 3.14 (compression.zstd) and curl. The Police ZIP uses stored
Zstandard members. Its release recipe hashes both the members and the databases.
"""
import argparse
from compression import zstd
import hashlib
import json
from pathlib import Path
import shutil
import struct
import subprocess
from zipfile import BadZipFile, ZipFile

TAG = "localizationplus-db-2026.12.7"
URL = "https://api.github.com/repos/liusihang/Veyra-LocalizationPlus/releases/tags/" + TAG


def fetch(url, path, interval=None):
    options = ["curl", "--fail", "--location", "--silent", "--show-error", "--retry", "3"]
    if interval:
        start, size = interval
        options += ["--range", f"{start}-{start+size-1}", "--max-filesize", str(size)]
    subprocess.run([*options, "--output", str(path), url], check=True)
    if interval and path.stat().st_size != size:
        raise ValueError(f"incomplete HTTP range for {path}")


def verify(path, expected):
    with path.open("rb") as f:
        sha = hashlib.file_digest(f, "sha256").hexdigest()
    if path.stat().st_size != expected["bytes"] or sha != expected["sha256"]:
        raise ValueError(f"size or SHA-256 mismatch for {path}")
    print(sha, path.name, flush=True)


def full_zip(folder, asset):
    path = folder / asset["name"]
    if not path.exists():
        fetch(asset["browser_download_url"], path)
    verify(path, {"bytes": asset["size"], "sha256": asset["digest"].removeprefix("sha256:")})
    return path


def media(folder, asset, channel):
    with ZipFile(full_zip(folder, asset)) as archive:
        for name in ("tracks.sqlite", "subtitles.zh-Hans.sqlite", "subtitles.zh-Hant.sqlite"):
            member = f"GameSub/{channel}/{name}"
            data = archive.read(member)
            dest = folder / member
            dest.parent.mkdir(parents=True, exist_ok=True)
            if dest.exists() and dest.read_bytes() != data:
                raise FileExistsError(dest)
            if not dest.exists():
                dest.write_bytes(data)


def police(folder, asset):
    url = asset["browser_download_url"]
    tail = folder / "tail"
    start = asset["size"] - 65536
    try:
        if not tail.exists():
            fetch(url, tail, (start, 65536))
        # zipfile adjusts header offsets relative to the shortened file.
        with ZipFile(tail) as archive:
            recipe = json.loads(archive.read("GameSub/.distribution/recipe.json"))["sqlite"]
            for name, expected in recipe.items():
                member = archive.getinfo("GameSub/.distribution/" + name + ".zst")
                if member.compress_type or member.extra or member.flag_bits & 1:
                    raise ValueError("unexpected ZIP member format")
                blob = folder / Path(member.filename).name
                if not blob.exists():
                    offset = start + member.header_offset + struct.calcsize("<I5H3I2H") + len(member.filename.encode())
                    fetch(url, blob, (offset, member.file_size))
                verify(blob, expected["blob"])
    except (BadZipFile, ValueError, subprocess.CalledProcessError) as exc:
        print(f"Range extraction failed ({exc}), verifying full Police ZIP")
        with ZipFile(full_zip(folder, asset)) as archive:
            recipe = json.loads(archive.read("GameSub/.distribution/recipe.json"))["sqlite"]
            for name, expected in recipe.items():
                blob = folder / (Path(name).name + ".zst")
                blob.write_bytes(archive.read("GameSub/.distribution/" + name + ".zst"))
                verify(blob, expected["blob"])
    for name in ("unified.tracks.sqlite", "unified.subtitles.zh-Hans.sqlite", "police-metadata.sqlite"):
        path = folder / "GameSub/police" / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if not path.exists():
            with zstd.open(folder / (name + ".zst"), "rb") as src, path.open("xb") as dst:
                shutil.copyfileobj(src, dst, 2**20)
        verify(path, recipe["police/" + name]["file"])


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("folder", type=Path, help="dedicated download and extraction directory")
    folder = cli.parse_args().folder
    folder.mkdir(parents=True, exist_ok=True)
    manifest = folder / "release.json"
    if not manifest.exists():
        fetch(URL, manifest)
    release = json.loads(manifest.read_bytes())
    if release["tag_name"] != TAG:
        raise ValueError("wrong release")
    assets = {a["name"]: a for a in release["assets"]}
    for channel in ("Radio", "Music", "Police"):
        asset = assets[f"LocalizationPlus-Database-{channel}-2026.12.7.zip"]
        if channel == "Police":
            police(folder, asset)
        else:
            media(folder, asset, channel.lower())


if __name__ == "__main__":
    main()
