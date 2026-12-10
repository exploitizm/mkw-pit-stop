"""Check MKW_SHADOW_HOT and MKW_SHADOW_HOT_KEEP (runtime/gfx/vk/mem/vk_shadow_hot.h) on the host, with ASan and UBSan.

Why: T-060 found the 2P write-fault storm in the shadow sync's re-arms of the game's per-frame ring pool; the hot rule
is pure C, so its effect on a pool written at every sync, its cooling and its keep-off equivalence are checked here as
the runtime compiles it (t_shadow_hot.c, with a never-cooling rule as the negative control).
Run: uv run pytest tests/runtime/test_shadow_hot.py
"""

import os
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]


def test_shadow_hot(tmp_path: Path) -> None:
    cc = shutil.which("clang") or shutil.which("cc")
    if not cc:
        pytest.skip("requires a C compiler")
    exe = tmp_path / "shadow-hot"
    flags = ["-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", f"-I{ROOT / 'runtime/gfx/vk/mem'}"]
    source = str(ROOT / "tests/runtime/t_shadow_hot.c")
    sanitizers = ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"]
    # as test_ps5_heap_grain.py: Windows CI's clang cannot start an ASan program, so it builds without the sanitizers
    with_san = [cc, *flags, *sanitizers, source, "-o", str(exe)]
    if os.name == "nt" or subprocess.run(with_san, capture_output=True).returncode:
        subprocess.run([cc, *flags, source, "-o", str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    assert "shadow hot: ok" in result.stdout
