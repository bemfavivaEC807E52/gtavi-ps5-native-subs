<#
.SYNOPSIS
Deploy /data/gtavi-subs/ assets over PS5 FTP (port 2121) and optionally send gtavi-subs.elf via elfldr (port 9021).
Supports -Stop to write /data/gtavi-subs/stop for clean runtime shutdown, and -Logs to fetch console logs.
#>
param(
    [Parameter(Mandatory = $true)]
    [string]$ConsoleHost,
    [int]$FtpPort = 2121,
    [int]$ElfPort = 9021,
    [string]$DbDir = (Join-Path $PSScriptRoot "..\build\db"),
    [string]$Ps5BuildDir = (Join-Path $PSScriptRoot "..\build\ps5"),
    [string]$LatinFont = "",
    [switch]$UploadAssets,
    [switch]$SendElf,
    [switch]$Logs,
    [switch]$Stop
)

$ErrorActionPreference = "Stop"

$pyScript = @'
import ftplib, os, socket, sys

action = sys.argv[1]
host = sys.argv[2]
port = int(sys.argv[3])

def connect_ftp():
    f = ftplib.FTP()
    f.connect(host, port, timeout=30)
    f.login()
    f.set_pasv(False)
    return f

def ensure_dir(f, path):
    try:
        f.cwd(path)
    except ftplib.all_errors:
        f.mkd(path)
        f.cwd(path)

def upload_file(f, local_path, remote_dir, remote_name):
    ensure_dir(f, remote_dir)
    try:
        f.delete(remote_name)
    except ftplib.all_errors:
        pass
    local_size = os.path.getsize(local_path)
    with open(local_path, "rb") as fh:
        try:
            f.storbinary("STOR " + remote_name, fh, blocksize=65536)
        except ftplib.all_errors as e:
            print(f"STOR note ({remote_name}): {e}")
    try:
        rsize = f.size(remote_name)
    except ftplib.all_errors:
        rsize = None
    print(f"uploaded {remote_dir}/{remote_name}: local={local_size} remote={rsize}")
    if rsize is not None and rsize != local_size:
        raise RuntimeError(f"size mismatch for {remote_name}: local={local_size} remote={rsize}")

if action == "upload":
    pairs = sys.argv[4:]
    f = connect_ftp()
    # Clear any stale stop marker before launching
    ensure_dir(f, "/data/gtavi-subs")
    try:
        f.delete("stop")
    except ftplib.all_errors:
        pass
    for item in pairs:
        local_path, remote_name = item.split("|", 1)
        upload_file(f, local_path, "/data/gtavi-subs", remote_name)
    f.quit()
elif action == "stop":
    import io
    f = connect_ftp()
    ensure_dir(f, "/data/gtavi-subs")
    try:
        f.storbinary("STOR stop", io.BytesIO(b"stop\n"))
    except ftplib.all_errors as e:
        print("stop note:", e)
    print("wrote /data/gtavi-subs/stop")
    f.quit()
elif action == "logs":
    f = connect_ftp()
    for name in ("gtavi-subs-loader.log", "gtavi-subs.log"):
        buf = bytearray()
        print(f"=== /data/gtavi-subs/{name} ===")
        try:
            f.retrbinary("RETR /data/gtavi-subs/" + name, buf.extend)
            print(buf.decode("utf-8", errors="replace"))
        except ftplib.all_errors as e:
            print(f"(not readable: {e})")
    f.quit()
elif action == "send_elf":
    elf_path = sys.argv[4]
    data = open(elf_path, "rb").read()
    with socket.create_connection((host, port), timeout=10) as s:
        s.sendall(data)
        s.shutdown(socket.SHUT_WR)
        s.settimeout(20)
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
    print(f"sent {len(data)} bytes -> {host}:{port}")
    if out:
        print(out)
'@

$tmpPy = Join-Path $Ps5BuildDir "deploy_helper.py"
$pyScript | Set-Content -Path $tmpPy -Encoding UTF8

if ($Stop) {
    python -I -B $tmpPy stop $ConsoleHost $FtpPort
    exit 0
}

if ($UploadAssets) {
    $subsRaw = Join-Path $DbDir "subs.raw.bin"
    $fontOtf = Join-Path $DbDir "font.otf"
    if (-not (Test-Path $subsRaw)) { throw "Missing $subsRaw" }
    if (-not (Test-Path $fontOtf)) { throw "Missing $fontOtf" }
    $pairs = @("$subsRaw|subs.raw.bin", "$fontOtf|font.otf")
    if (Test-Path $LatinFont) {
        $pairs += "$LatinFont|latin.ttf"
    }
    python -I -B $tmpPy upload $ConsoleHost $FtpPort @pairs
}

if ($SendElf) {
    $elf = Join-Path $Ps5BuildDir "gtavi-subs.elf"
    if (-not (Test-Path $elf)) { throw "Missing $elf" }
    python -I -B $tmpPy send_elf $ConsoleHost $ElfPort $elf
}

if ($Logs) {
    python -I -B $tmpPy logs $ConsoleHost $FtpPort
}
