"""Check the NVN recording path's 150-frame burst fix (T-017): MKW_NVN_SWEEP_SLICE (runtime/gfx/nvn/api/nvn_api_cmd.c,
on by default) and the MKW_TRACE=perf ledger kinds of that path.

Why: every 600 submits (~150 race frames) the copy-mark sweep held copy_lock exclusively for 6-7.6 ms and the pin sweep
held it shared for 12-13.5 ms, while the gfx workers that end recordings waited on it with their virtual cores
(T-013, decomp trial 10). The fixes change who holds that lock and for how long, and when copies are freed: a copy read
after it was freed, a copy released whose mark is intact, a recording buffer handed to two recorders or kept past the cap
must fail here. The harness runs under ASan/UBSan. A negative control builds it against a copy of nvn_api_cmd.c with
pin_hold never set and expects ASan to report the pin sweep reading a freed copy: it proves the concurrent test can see
the bug the hold prevents.

Run: uv run --with pytest pytest tests/runtime/test_nvn_burst.py (skipped without a C compiler; the command-buffer
harness needs scratchpad/vma/vk_mem_alloc.h and Vulkan headers, as the runtime's own build does)
"""

import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
RT = ROOT / "runtime"
VMA = ROOT / "scratchpad/vma"
HERE = Path(__file__).resolve().parent
SAN = ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-g", "-O1", "-pthread"]


def _cc() -> str:
    cc = shutil.which("clang") or shutil.which("cc")
    if not cc:
        pytest.skip("no C compiler")
    if os.name == "nt":
        pytest.skip("sanitizer runtime DLLs are not on PATH on Windows (as test_heap_grain.py)")
    return cc


def _flags(tmp_path: Path) -> list[str]:
    incs = sorted({p.parent for p in RT.rglob("*.h") if "third_party" not in p.parts})
    flags = ["-std=gnu11", "-D_GNU_SOURCE", "-Wall", "-Wno-unused-function", *SAN, f"-I{RT}"]
    flags += [f"-I{d}" for d in incs] + [f"-I{VMA}"]
    vk_inc = ROOT / "build/sysroot/usr/include"
    if (vk_inc / "vulkan/vulkan.h").is_file():
        flags.append(f"-idirafter{vk_inc}")
    sys.path.insert(0, str(ROOT / "recomp"))
    from layout import placement_defines

    (tmp_path / "guest_layout.h").write_text("#pragma once\n" + placement_defines("desktop"), encoding="utf-8")
    return [f"-I{tmp_path}", *flags]


def _build(cc: str, flags: list[str], tmp_path: Path, name: str) -> Path:
    exe = tmp_path / name
    r = subprocess.run([cc, *flags, str(HERE / "t_nvn_burst.c"), "-o", str(exe)], capture_output=True, text=True)
    if r.returncode and "vulkan/vulkan.h" in r.stderr:
        pytest.skip("no Vulkan headers")
    assert r.returncode == 0, r.stderr[-4000:]
    return exe


def _run(exe: Path, *args: str) -> subprocess.CompletedProcess:
    # leaks off: the copy index and the live copies of the harness are never torn down (the runtime keeps them too)
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0", UBSAN_OPTIONS="halt_on_error=1")
    return subprocess.run([str(exe), *args], capture_output=True, text=True, timeout=120, env=env)


def _need_vma():
    if not (VMA / "vk_mem_alloc.h").is_file():
        pytest.skip("scratchpad/vma/vk_mem_alloc.h missing (tools/build/README.md)")


def test_recording_burst(tmp_path):
    cc = _cc()
    _need_vma()
    out = _run(_build(cc, _flags(tmp_path), tmp_path, "t_nvn_burst"))
    assert out.returncode == 0 and "ok" in out.stdout, out.stdout + out.stderr[-4000:]
    assert "mark sweep in" in out.stdout and "pin sweep 1" in out.stdout and "pin sweep 0" in out.stdout


def test_pin_hold_negative_control(tmp_path):
    """Without pin_hold the pin sweep reads copies the recorder frees meanwhile: ASan must catch it."""
    cc = _cc()
    _need_vma()
    src = (RT / "gfx/nvn/api/nvn_api_cmd.c").read_text(encoding="utf-8")
    hold = "__atomic_store_n(&pin_hold, 1, __ATOMIC_RELEASE);"
    assert src.count(hold) == 1, "pin_hold is no longer set in one place: update this control"
    neg = tmp_path / "neg"
    neg.mkdir()
    (neg / "nvn_api_cmd.c").write_text(
        src.replace(hold, "/* pin_hold left out (negative control) */"), encoding="utf-8"
    )
    exe = _build(cc, [f"-I{neg}", *_flags(tmp_path)], tmp_path, "t_nvn_burst_nohold")
    for _ in range(5):  # a race: a few tries (each a 1.5 s sweep loop) catch it
        out = _run(exe, "pin")
        if out.returncode:
            break
    assert out.returncode != 0 and "heap-use-after-free" in out.stderr, out.stdout + out.stderr[-2000:]
