"""Check MKW_QORDER_FAST (runtime/gfx/nvn/api/nvn_qorder.c): the queue order's streams, parts and held fills are
byte-identical with it off, on and in A/B blocks, and it finds recording ends without walking their ops.

Why: T-060 (10/12/2026, 1.9.0, 2P) found the render thread's submit spending 1.11 ms a frame in nvn_qorder_submit; the
fast way must not change one byte of what the replay gets. t_qorder_fast.c builds the real nvn_qorder.c with the back
end and recording copies stubbed, runs randomized three-queue frames with cross-queue event waits and CPU signals, and
prints a hash of every back-end call. Negative controls: MKW_QORDER_PARTS=0 must change the hash (it sees the parts);
recordings whose stored size misses their OP_END must fall back to the walk and keep the hash. ASan/UBSan.
Run: uv run pytest tests/runtime/test_qorder_fast.py (skipped on Windows and without Clang)
"""

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
RT = ROOT / "runtime"
SAN = ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-g", "-O1"]


def _exe(tmp_path: Path) -> Path:
    cc = shutil.which("clang")
    if not cc:
        pytest.skip("requires Clang")
    if os.name == "nt":
        pytest.skip("sanitizer runtime DLLs are not on PATH on Windows (as test_nvn_burst.py)")
    sys.path.insert(0, str(ROOT / "recomp"))
    from layout import placement_defines

    (tmp_path / "guest_layout.h").write_text("#pragma once\n" + placement_defines("desktop"), encoding="utf-8")
    incs = sorted({p.parent for p in RT.rglob("*.h") if "third_party" not in p.parts})
    flags = [
        "-std=gnu11",
        "-D_GNU_SOURCE",
        "-Wall",
        "-Wextra",
        "-Wno-unused-function",
        *SAN,
        f"-I{tmp_path}",
        f"-I{RT}",
    ]
    flags += [f"-I{d}" for d in incs]
    vk_inc = ROOT / "build/sysroot/usr/include"
    if (vk_inc / "vulkan/vulkan.h").is_file():
        flags.append(f"-idirafter{vk_inc}")
    exe = tmp_path / "qorder-fast"
    r = subprocess.run(
        [cc, *flags, str(ROOT / "tests/runtime/t_qorder_fast.c"), "-o", str(exe)], capture_output=True, text=True
    )
    if r.returncode and "vulkan/vulkan.h" in r.stderr:
        pytest.skip("no Vulkan headers")
    assert r.returncode == 0, r.stderr[-4000:]
    return exe


def _run(exe: Path, **env: str) -> dict[str, str]:
    e = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0", **env}
    r = subprocess.run([str(exe), "400"], capture_output=True, text=True, timeout=120, env=e)
    assert r.returncode == 0, r.stderr[-4000:]
    m = re.search(r"hash (\w+) calls (\d+) held (\d+) walked (\d+) fallback (\d+)", r.stdout)
    assert m, r.stdout
    return dict(zip(["hash", "calls", "held", "walked", "fallback"], m.groups(), strict=True))


def test_qorder_fast(tmp_path: Path) -> None:
    exe = _exe(tmp_path)
    off, on, ab = (_run(exe, MKW_QORDER_FAST=v) for v in ("0", "1", "ab"))
    assert int(off["held"]) > 100, off  # the frames hold submissions: the order runs
    assert off["hash"] == on["hash"] == ab["hash"], (off, on, ab)
    assert off["calls"] == on["calls"] == ab["calls"]
    assert int(off["walked"]) > 0 and on["walked"] == "0" and on["fallback"] == "0", (off, on)
    # negative control: the hash sees the parts
    assert _run(exe, MKW_QORDER_FAST="1", MKW_QORDER_PARTS="0")["hash"] != on["hash"]
    # negative control: a stored size past the OP_END (stale or foreign) is noticed and walked, the stream unchanged
    bad_off, bad_on = _run(exe, MKW_QORDER_FAST="0", T_BAD_PREFIX="1"), _run(exe, MKW_QORDER_FAST="1", T_BAD_PREFIX="1")
    assert int(bad_on["fallback"]) > 0 and int(bad_on["walked"]) > 0, bad_on
    assert bad_on["hash"] == bad_off["hash"] == off["hash"], (bad_on, bad_off, off)  # (same frames: no extra draws)
