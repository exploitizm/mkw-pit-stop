"""Check MKW_HEAP_GRAIN's policy (runtime/platform/heap_grain.h) on the host, with ASan and UBSan.

Why: the PS5 title heap's 16 MiB grow failed with 852 MiB of direct memory free in 6 MiB pieces (T-008); the policy
that sizes its segments from the largest free area is pure C, so it is checked here as the PS5 build compiles it.
Run: uv run pytest tests/ps5/test_ps5_heap_grain.py
"""

import os
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]


def test_ps5_heap_grain(tmp_path: Path) -> None:
    cc = shutil.which("clang")
    if not cc:
        pytest.skip("requires Clang")
    exe = tmp_path / "heap-grain"
    flags = ["-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", f"-I{ROOT / 'runtime/platform'}"]
    source = str(ROOT / "tests/ps5/ps5_heap_grain_host.c")
    sanitizers = ["-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"]
    # Windows CI's clang links ASan but its runtime DLL is not on PATH, so the program cannot start (0xC0000135): the
    # checks run there without the sanitizers, as they do with a compiler that has no sanitizer runtime at all
    with_san = [cc, *flags, *sanitizers, source, "-o", str(exe)]
    if os.name == "nt" or subprocess.run(with_san, capture_output=True).returncode:
        subprocess.run([cc, *flags, source, "-o", str(exe)], check=True)
    result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, result.stderr
    assert "heap grain:" in result.stdout
