"""Check MKW_TEX_MOVE (runtime/gfx/vk/tex/vk_tex_move.c), built alone with the cache's maps real and the rest stubbed.

Why: agl::TextureDataMgr's compaction moves textures to other storage with the same bytes, and the cache made a new
image for each move (about half the texture heap's initializations in a 1.0.0 Grand Prix, decomp trial 7). Adoption
hands a released entry's image to the new key, so it must only take an entry whose image is exactly its last upload
(never GPU-written, no deferred upload, its hash known, full detail, CPU-filled storage), only when the new storage
hashes the same and the descriptor matches, never over a live entry at the new address, and must leave the cache
consistent: the entry gone from its old key and address and from the candidates, re-keyed, its image kept. "count"
and the A blocks of "ab" compare without taking; 0 indexes nothing. A young candidate is held from the release sweep
for MV_HOLD_FRAMES under a byte cap (the second hop comes at least 4 frames after the first).

Run: uv run pytest tests/runtime/test_tex_move.py (skipped without scratchpad/vma/vk_mem_alloc.h or Vulkan headers,
as the runtime's own build needs them)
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


def test_tex_move(tmp_path):
    cc = shutil.which("clang") or shutil.which("cc")
    if not cc:
        pytest.skip("no C compiler")
    if not (VMA / "vk_mem_alloc.h").is_file():
        pytest.skip("scratchpad/vma/vk_mem_alloc.h missing (tools/build/README.md)")
    incs = sorted({p.parent for p in RT.rglob("*.h") if "third_party" not in p.parts})
    flags = [
        "-std=gnu11",
        "-D_GNU_SOURCE",
        "-fsanitize=address,undefined",
        "-g",
        "-O1",
        "-Wall",
        "-Wno-unused-function",
    ]
    flags += [f"-I{RT}"] + [f"-I{d}" for d in incs] + [f"-I{VMA}"]
    vk_inc = ROOT / "build/sysroot/usr/include"  # the build's sysroot (tools/build/README.md), when the system has none
    if (vk_inc / "vulkan/vulkan.h").is_file():
        flags.append(f"-idirafter{vk_inc}")
    # host.h includes guest_layout.h, which the build emits (recomp/layout.py): the desktop one, as test_adpcm.py
    sys.path.insert(0, str(ROOT / "recomp"))
    from layout import placement_defines

    (tmp_path / "guest_layout.h").write_text("#pragma once\n" + placement_defines("desktop"), encoding="utf-8")
    flags.insert(0, f"-I{tmp_path}")
    exe = tmp_path / "t_tex_move"
    r = subprocess.run([cc, *flags, str(HERE / "t_tex_move.c"), "-o", str(exe)], capture_output=True, text=True)
    if r.returncode and "vulkan/vulkan.h" in r.stderr:
        pytest.skip("no Vulkan headers")
    assert r.returncode == 0, r.stderr[-4000:]
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0")  # the harness's own entries and maps are never freed
    out = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60, env=env)
    assert out.returncode == 0 and "ok" in out.stdout, out.stdout + out.stderr
