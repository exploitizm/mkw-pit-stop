"""Event-driven texture-heap hooks (runtime/core/diag/texheap_hooks.c): built alone with t_texheap_hooks.c under
AddressSanitizer + UndefinedBehaviorSanitizer.

Usage: uv run pytest tests/runtime/test_texheap_hooks.py
"""

import os
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]


def test_texheap_hooks(tmp_path: Path) -> None:
    if os.name == "nt":
        pytest.skip("uses pthreads + ASan/UBSan")
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    if not cc:
        pytest.skip("no C compiler")
    exe = tmp_path / "t_texheap_hooks"
    subprocess.run(
        [
            cc,
            "-std=gnu11",
            "-O1",
            "-g",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-fsanitize=address,undefined",
            "-pthread",
            f"-I{ROOT / 'runtime/core/diag'}",
            str(ROOT / "tests/runtime/t_texheap_hooks.c"),
            str(ROOT / "runtime/core/diag/texheap_hooks.c"),
            "-o",
            str(exe),
        ],
        check=True,
    )
    out = subprocess.run([str(exe)], capture_output=True, text=True)
    assert out.returncode == 0 and out.stdout.strip() == "ok", out.stdout + out.stderr
