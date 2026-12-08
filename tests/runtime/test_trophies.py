"""The trophy engine (runtime/trophies), built on the host from its own folder alone and run by
tests/runtime/t_trophies.c under ASan+UBSan and under TSan, plus mutated copies that must fail.

Why: trophies are meant to be reused by other ports, so the folder must build with nothing of this game (only
-I runtime/trophies), and their calls sit on the game's threads, so idempotency, the clamp and the Platinum must hold
under racing threads without a lock. What it checks is listed at the top of t_trophies.c (instant and progressive
unlocks, the auto-Platinum, the save's round trip, unknown ids kept, corrupt files moved aside, the debounce, the
spacing, 8 racing threads, the PS5 request's 3120 bytes and text with a stubbed libkernel call, the badges). Here too:
the badges decode as PNG (zlib, CRC) and the size check of the PS5 request stops the build when the layout changes.
Negative controls, each a copy with one thing broken, must fail: idempotency, the auto-Platinum, the progress clamp,
keeping unknown ids, the request's size.

Run: uv run --with pytest pytest tests/runtime/test_trophies.py
"""

import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
TROPHIES = ROOT / "runtime/trophies"
HARNESS = ROOT / "tests/runtime/t_trophies.c"
SOURCES = ["trophy_engine.c", "trophy_store.c", "trophy_icons.c", "ps5_trophy_notify.c"]

# (name, file, [(text in the file, its broken replacement)])
BROKEN = [
    ("noidempotency", "trophy_engine.c", [
        ("if (atomic_load_explicit(&E.unlocked[i], memory_order_relaxed)) return;   // the fast path: already unlocked",
         ""),
        ("if (atomic_exchange_explicit(&E.unlocked[i], 1, memory_order_acq_rel)) return;   // another caller won",
         "atomic_store_explicit(&E.unlocked[i], 1, memory_order_release);"),
    ]),
    ("noplatinum", "trophy_engine.c", [
        ("atomic_fetch_sub_explicit(&E.locked_left, 1, memory_order_acq_rel) == 1) unlock_platinums();",
         "atomic_fetch_sub_explicit(&E.locked_left, 1, memory_order_acq_rel) == 0) unlock_platinums();"),
    ]),
    ("noclamp", "trophy_engine.c", [
        ("next = old >= d->target || delta >= d->target - old ? d->target : old + delta;", "next = old + delta;"),
    ]),
    ("nokeep", "trophy_engine.c", [
        ("if (E.kept && e->raw && !dup) E.kept[E.n_kept++] = *e, e->raw = NULL;", "(void)dup;"),
    ]),
]  # fmt: skip
SIZE_BREAK = ("ps5_trophy_notify.h", "    char unk[1024];\n", "    char unk[1020];\n")


def _cc():
    for c in ("clang", "cc", "gcc"):
        if shutil.which(c):
            return c
    return None


def _copy(tmp_path, edits=()):
    """The folder copied alone (nothing else on the include path), with edits applied: (file, good, bad)."""
    src = tmp_path / "trophies"
    shutil.copytree(TROPHIES, src)
    for file, good, bad in edits:
        p = src / file
        text = p.read_text(encoding="utf-8")
        assert text.count(good) == 1, f"{file}: the source changed, update the control: {good!r}"
        p.write_text(text.replace(good, bad), encoding="utf-8")
    return src


def _build(tmp_path, cc, src, sanitize):
    exe = tmp_path / f"t_trophies_{sanitize.split(',')[0]}"
    cmd = [cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wshadow",
           f"-fsanitize={sanitize}", "-fno-sanitize-recover=all", "-I", str(src), str(HARNESS),
           *(str(src / f) for f in SOURCES), "-o", str(exe), "-lpthread"]  # fmt: skip
    return exe, subprocess.run(cmd, capture_output=True, text=True)


def _run(exe, tmp_path):
    data = tmp_path / "data"
    data.mkdir(exist_ok=True)
    return subprocess.run([str(exe), str(data)], capture_output=True, text=True, timeout=600), data


pytestmark = pytest.mark.skipif(sys.platform == "win32", reason="POSIX and sanitizers")


def _need_cc():
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    return cc


def _png_ok(path):
    """A badge: signature, IHDR 8-bit RGBA, every chunk's CRC, the IDAT inflating to the rows."""
    b = path.read_bytes()
    assert b[:8] == b"\x89PNG\r\n\x1a\n"
    pos, idat, size = 8, b"", None
    while pos < len(b):
        (n,) = struct.unpack(">I", b[pos : pos + 4])
        kind, data = b[pos + 4 : pos + 8], b[pos + 8 : pos + 8 + n]
        (crc,) = struct.unpack(">I", b[pos + 8 + n : pos + 12 + n])
        assert zlib.crc32(kind + data) == crc, kind
        if kind == b"IHDR":
            w, h, depth, colour = struct.unpack(">IIBB", data[:10])
            assert depth == 8 and colour == 6
            size = (w, h)
        elif kind == b"IDAT":
            idat += data
        pos += 12 + n
    raw = zlib.decompress(idat)
    w, h = size
    assert len(raw) == h * (w * 4 + 1)
    centre = (h // 2) * (w * 4 + 1) + 1 + (w // 2) * 4
    assert raw[centre + 3] == 255, "the centre is opaque"
    assert raw[1 + 3] == 0, "the corner is transparent"


@pytest.mark.parametrize("sanitize", ["address,undefined", "thread"])
def test_trophies(tmp_path, sanitize):
    cc = _need_cc()
    src = _copy(tmp_path)
    exe, r = _build(tmp_path, cc, src, sanitize)
    assert r.returncode == 0, r.stderr
    r, data = _run(exe, tmp_path)
    assert r.returncode == 0 and r.stdout.strip().endswith("ok"), r.stdout + r.stderr
    for grade in ("bronze", "silver", "gold", "platinum"):
        _png_ok(data / "icons/sub" / f"{grade}.png")


def test_trophies_standalone_objects(tmp_path):
    """Each file of the folder compiles with only the folder on the include path and strict warnings, as C11."""
    cc = _need_cc()
    src = _copy(tmp_path)
    for f in SOURCES:
        cmd = [cc, "-std=c11", "-D_POSIX_C_SOURCE=200809L", "-Wall", "-Wextra", "-Wpedantic", "-Werror", "-I", str(src),
               "-c", str(src / f), "-o", str(tmp_path / (f + ".o"))]  # fmt: skip
        r = subprocess.run(cmd, capture_output=True, text=True)
        assert r.returncode == 0, f + ": " + r.stderr


@pytest.mark.parametrize("name,file,edits", BROKEN, ids=[b[0] for b in BROKEN])
def test_trophies_negative_control(tmp_path, name, file, edits):
    cc = _need_cc()
    src = _copy(tmp_path, [(file, good, bad) for good, bad in edits])
    exe, r = _build(tmp_path, cc, src, "address,undefined")
    assert r.returncode == 0, r.stderr
    r, _ = _run(exe, tmp_path)
    assert r.returncode != 0 and "FAILED" in r.stdout, f"{name} passed: " + r.stdout + r.stderr


def test_trophies_negative_control_request_size(tmp_path):
    cc = _need_cc()
    src = _copy(tmp_path, [SIZE_BREAK])
    _, r = _build(tmp_path, cc, src, "address,undefined")
    assert r.returncode != 0 and "3120" in r.stderr, "a request of another size built"
