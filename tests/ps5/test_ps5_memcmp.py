"""Check the PS5's memcmp (runtime/platform/memcmp_avx2.h, MKW_PS5_MEMCMP) against the C library's on the host.

Why: the whole title, RADV included, compares through it; a wrong sign or a read past the end would corrupt rendering or
crash far from the cause. Needs an x86-64 machine with AVX2, Linux.
Run: uv run pytest tests/ps5/test_ps5_memcmp.py
"""

import platform
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]


@pytest.mark.parametrize("flags", [["-O2"], ["-O1", "-g", "-fsanitize=undefined", "-fno-sanitize-recover=undefined"]])
def test_ps5_memcmp(tmp_path: Path, flags: list[str]) -> None:
    cc = shutil.which("clang")
    if not cc or not sys.platform.startswith("linux") or platform.machine() != "x86_64":
        pytest.skip("requires Clang on x86-64 Linux")
    if "avx2" not in Path("/proc/cpuinfo").read_text():
        pytest.skip("requires AVX2")
    exe = tmp_path / "memcmp"
    subprocess.run([cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", *flags, f"-I{ROOT / 'runtime/platform'}",
                    str(ROOT / "tests/ps5/ps5_memcmp_host.c"), "-o", str(exe)], check=True)  # fmt: skip
    result = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
    assert result.returncode == 0, result.stderr
    assert "comparisons agree" in result.stdout
