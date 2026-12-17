#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Deploy gtavi-ps5-native-subs to PS5 via PS5Upload local MCP (http://127.0.0.1:19113/mcp)."""
from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import socket
import sys
import urllib.request

DEFAULT_MCP = os.environ.get("PS5UPLOAD_MCP", "http://127.0.0.1:19113/mcp")
DEFAULT_CONSOLE = os.environ.get("PS5_HOST", "")

DEFAULT_CONFIG = """; gtavi-ps5-native-subs configuration (docs/RENDER_ARCH.md section 7)
[channels]
radio = on
music = on
police = on

[text]
mode = bilingual
script = hans

[style]
font_px = 38
secondary_pct = 74
hud_font_px = 34
backdrop_opacity = 60
text_opacity = 100
show_title = on

[hdr]
paper_white_nits = 203
output = auto

[layout]
left_x = 96
left_bottom = 640
left_width = 1400
right_x = 48
right_top = 600
right_width = 1000
native_safe_top = 400

[police]
lines = 3
hold_ms = 5000

[timing]
title_hold_ms = 6000
fade_ms = 220
cue_linger_ms = 600

[memory]
glyph_cache_kib = 1536

[paths]
font = /data/gtavi-subs/font.otf
latin_font = /data/gtavi-subs/latin.ttf
subs = /data/gtavi-subs/subs.raw.bin
"""


class McpClient:
    def __init__(self, url: str) -> None:
        self.url = url
        self.sid: str | None = None
        self.rid = 0
        self.rpc("initialize", {
            "protocolVersion": "2024-11-05",
            "capabilities": {},
            "clientInfo": {"name": "gtavi-subs-deploy", "version": "1.0"},
        })

    def rpc(self, method: str, params: dict | None = None, timeout: int = 180) -> dict:
        self.rid += 1
        body: dict = {"jsonrpc": "2.0", "id": self.rid, "method": method}
        if params is not None:
            body["params"] = params
        headers = {
            "Content-Type": "application/json",
            "Accept": "application/json, text/event-stream",
        }
        if self.sid:
            headers["Mcp-Session-Id"] = self.sid
        req = urllib.request.Request(self.url, data=json.dumps(body).encode("utf-8"), headers=headers)
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            self.sid = resp.headers.get("Mcp-Session-Id") or self.sid
            raw = resp.read().decode("utf-8", errors="replace")
            for line in raw.splitlines():
                if line.startswith("data: "):
                    raw = line[6:]
                    break
            return json.loads(raw)

    def call(self, name: str, args: dict, timeout: int = 180) -> dict:
        res = self.rpc("tools/call", {"name": name, "arguments": args}, timeout=timeout)
        if "error" in res:
            raise RuntimeError(f"{name} error: {res['error']}")
        result = res.get("result", {})
        if result.get("isError"):
            raise RuntimeError(f"{name} failed: {result}")
        return result


def do_upload(mcp: McpClient, console: str, db_dir: Path, latin_font: Path) -> None:
    try:
        mcp.call("files_mkdir", {"console": console, "path": "/data/gtavi-subs"})
    except Exception as exc:
        print(f"mkdir note: {exc}", flush=True)
    try:
        mcp.call("files_delete", {"console": console, "path": "/data/gtavi-subs/stop", "wait_s": 5})
    except Exception:
        pass

    uploads = [
        (db_dir / "font.otf", "/data/gtavi-subs/font.otf"),
        (db_dir / "subs.raw.bin", "/data/gtavi-subs/subs.raw.bin"),
    ]
    if latin_font.is_file():
        uploads.insert(1, (latin_font, "/data/gtavi-subs/latin.ttf"))

    for src, dst in uploads:
        sz = src.stat().st_size
        print(f"uploading {src} ({sz} B) -> {dst} ...", flush=True)
        r = mcp.call("upload_file", {"console": console, "src": str(src), "dest": dst}, timeout=300)
        sc = r.get("structuredContent") or {}
        job_id = sc.get("job_id") or sc.get("id")
        if job_id:
            print(f"  waiting job {job_id} ...", flush=True)
            w = mcp.call("jobs_wait", {"job_id": job_id, "timeout_s": 240}, timeout=260)
            print("  done:", json.dumps(w.get("structuredContent") or w.get("content"), ensure_ascii=False)[:300], flush=True)
        else:
            print("  done:", json.dumps(sc or r.get("content"), ensure_ascii=False)[:300], flush=True)

    print("writing /data/gtavi-subs/config.ini ...", flush=True)
    mcp.call("files_write", {"console": console, "path": "/data/gtavi-subs/config.ini", "text": DEFAULT_CONFIG})
    ls = mcp.call("files_list", {"console": console, "path": "/data/gtavi-subs"})
    print("remote /data/gtavi-subs:", json.dumps(ls.get("structuredContent") or ls.get("content"), ensure_ascii=False)[:2000], flush=True)


def do_send_elf(console: str, port: int, elf_path: Path) -> None:
    data = elf_path.read_bytes()
    print(f"sending {elf_path} ({len(data)} B) -> {console}:{port} ...", flush=True)
    with socket.create_connection((console, port), timeout=10) as s:
        s.sendall(data)
        s.shutdown(socket.SHUT_WR)
        s.settimeout(25)
        chunks = []
        while True:
            try:
                c = s.recv(4096)
                if not c:
                    break
                chunks.append(c)
            except socket.timeout:
                break
    out = b"".join(chunks).decode("utf-8", errors="replace")
    print(f"elfldr reply ({len(out)} B):\n{out}", flush=True)


def do_logs(mcp: McpClient, console: str) -> None:
    for name in ("gtavi-subs-loader.log", "gtavi-subs.log"):
        path = f"/data/gtavi-subs/{name}"
        print(f"=== {path} ===", flush=True)
        try:
            r = mcp.call("files_read", {"console": console, "path": path, "offset": 0, "max_bytes": 65536})
            sc = r.get("structuredContent") or {}
            txt = sc.get("text") or sc.get("content")
            if txt is None:
                parts = r.get("content") or []
                txt = "\n".join(p.get("text", "") for p in parts if isinstance(p, dict))
            print(txt, flush=True)
        except Exception as exc:
            print(f"(unreadable: {exc})", flush=True)


def do_stop(mcp: McpClient, console: str) -> None:
    mcp.call("files_write", {"console": console, "path": "/data/gtavi-subs/stop", "text": "stop\n"})
    print("wrote /data/gtavi-subs/stop", flush=True)


def main() -> None:
    repo = Path(__file__).resolve().parents[1]
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("action", choices=["upload", "send-elf", "logs", "stop", "ls"])
    p.add_argument("--mcp", default=DEFAULT_MCP)
    p.add_argument("--console", default=DEFAULT_CONSOLE, required=not bool(DEFAULT_CONSOLE))
    p.add_argument("--port", type=int, default=9021)
    p.add_argument("--db-dir", type=Path, default=Path(os.environ.get("GTAVI_SUBS_DB_DIR", str(repo / "build" / "db"))))
    p.add_argument("--latin-font", type=Path, default=Path(os.environ.get("GTAVI_SUBS_LATIN_FONT", "")))
    p.add_argument("--elf", type=Path, default=Path(os.environ.get("GTAVI_SUBS_ELF", str(repo / "build" / "ps5" / "gtavi-subs.elf"))))
    args = p.parse_args()

    if args.action == "send-elf":
        do_send_elf(args.console, args.port, args.elf)
        return
    mcp = McpClient(args.mcp)
    if args.action == "upload":
        do_upload(mcp, args.console, args.db_dir, args.latin_font)
    elif args.action == "logs":
        do_logs(mcp, args.console)
    elif args.action == "stop":
        do_stop(mcp, args.console)
    elif args.action == "ls":
        ls = mcp.call("files_list", {"console": args.console, "path": "/data/gtavi-subs"})
        print(json.dumps(ls.get("structuredContent") or ls.get("content"), ensure_ascii=False))


if __name__ == "__main__":
    main()
