"""Build the trophy companion payload (tools/ps5/trophy_companion.c) and send it to a PS5's ELF loader.

Why: a PS5 title does not get libSceNotification, so the game's trophies show as the kernel's text-only toast unless
this payload runs beside it and posts the system's own toast for it (runtime/trophies/ps5_trophy_notify.c talks to it
over the loopback). It listens on 127.0.0.1 only, so the PC cannot reach it: whether it runs shows as its own
"Trophy companion running" toast on the TV, and in the game's log (MKW_TROPHIES=probe pings it).

Run:
  uv run tools/ps5/trophy_companion.py build          writes build/ps5-companion/trophy_companion.elf
  uv run tools/ps5/trophy_companion.py send HOST      builds if needed, then sends it to HOST:9021
The payload SDK is PS5_PAYLOAD_SDK, else ~/ps5-payload-sdk/ps5-payload-sdk (as tools/ps5/bench.py).
"""

import argparse
import os
import socket
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "tools/ps5/trophy_companion.c"
ELF = ROOT / "build/ps5-companion/trophy_companion.elf"
SDK = Path(os.environ.get("PS5_PAYLOAD_SDK", Path.home() / "ps5-payload-sdk/ps5-payload-sdk"))
ELF_PORT = 9021


def build() -> Path:
    clang = SDK / "bin/prospero-clang"
    if not clang.exists():
        sys.exit(f"no PS5 payload SDK at {SDK} (set PS5_PAYLOAD_SDK)")
    ELF.parent.mkdir(parents=True, exist_ok=True)
    cmd = [str(clang), "-Wall", "-Wextra", "-Werror", "-O2", "-o", str(ELF), str(SRC), "-lSceNotification"]
    subprocess.run(cmd, check=True)
    print(f"built {ELF} ({ELF.stat().st_size} bytes)")
    return ELF


def send(host: str) -> None:
    elf = ELF if ELF.exists() and ELF.stat().st_mtime >= SRC.stat().st_mtime else build()
    with socket.create_connection((host, ELF_PORT), timeout=10) as s:
        s.sendall(elf.read_bytes())
    print(f"sent {elf.name} to {host}:{ELF_PORT}: its 'Trophy companion running' toast shows on the TV")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("command", choices=("build", "send"))
    ap.add_argument("host", nargs="?")
    a = ap.parse_args()
    if a.command == "build":
        build()
    elif not a.host:
        ap.error("send needs HOST")
    else:
        send(a.host)
    return 0


if __name__ == "__main__":
    sys.exit(main())
