"""MKW_SPARSE_UNBIND_DEFER's queue (runtime/gfx/vk/tex/vk_sparse_defer.h), built alone under ASan+UBSan and TSan.

Why: the switch keeps blocks MKW_SPARSE_STALE unbinds mapped for a while and unbinds them later in a call of their own
(T-029: 59 of 61 sync_subq stalls of 15 ms or more followed a call binding a terrain layer and unbinding its old copy).
A queued block the game binds again must never be unbound, a slot must never be freed while the GPU still maps it, and
an image destroyed with unbinds queued must drop every reference. t_sparse_defer.c models vk_sparse.c's bind_page and
its calls with the GPU's mapping tracked apart, and checks after every call:
- unbinds queued across several bulk requests stay out of the binds' calls; due by frames, by the cap, by page tables
  short, or by the switch going off ("ab"), they go out in one unbind-only call and the queue empties;
- a queued block bound again is cancelled, and mapped by the GPU where it is bound;
- an image destroyed with unbinds queued drops every reference (LeakSanitizer, refs 0);
- a stale block whose bind is still pending goes in that call;
- negative controls: built with the queue holding no slot reference, or without the cancellation, the checks fail;
- 20,000 random steps (bulk layers, single pages, the switch flipping): every bound block mapped there, no GPU mapping of
  freed memory, every slot's references = the blocks naming it + the queue's, no unbind-only call mixed with binds;
  under TSan the same with four threads under one lock (as sp_lock).

Run: uv run --with pytest pytest tests/runtime/test_sparse_defer.py
"""

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]


def _cc():
    for c in ("clang", "cc", "gcc"):
        if shutil.which(c):
            return c
    return None


def _build(tmp_path, cc, san, defines=()):
    exe = tmp_path / ("t_sparse_defer" + "".join("_" + d.lower() for d in defines))
    cmd = [
        cc,
        "-std=gnu11",
        "-O1",
        "-g",
        "-Wall",
        "-Wextra",
        "-Werror",
        f"-fsanitize={san}",
        "-fno-sanitize-recover=all",
        "-I",
        str(ROOT / "runtime/gfx/vk/tex"),
        str(ROOT / "tests/runtime/t_sparse_defer.c"),
        "-o",
        str(exe),
        "-lpthread",
    ]
    cmd[1:1] = [f"-D{d}" for d in defines]
    return exe, subprocess.run(cmd, capture_output=True, text=True)


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX threads and sanitizers")
@pytest.mark.parametrize("san", ["address,undefined", "thread"])
def test_sparse_defer(tmp_path, san):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    exe, r = _build(tmp_path, cc, san, ("THREADS",) if san == "thread" else ())
    if r.returncode and san == "thread" and "thread" in r.stderr:
        pytest.skip("no TSan here: " + r.stderr[-200:])
    assert r.returncode == 0, r.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
    assert r.returncode == 0 and r.stdout.strip().startswith("ok"), r.stdout + r.stderr


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX threads and sanitizers")
@pytest.mark.parametrize("broken", ["BROKEN_NOHOLD", "BROKEN_NOCANCEL"])
def test_sparse_defer_negative_control(tmp_path, broken):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    exe, r = _build(tmp_path, cc, "address,undefined", (broken,))
    assert r.returncode == 0, r.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
    assert r.returncode != 0 and "FAILED" in r.stdout, r.stdout + r.stderr
