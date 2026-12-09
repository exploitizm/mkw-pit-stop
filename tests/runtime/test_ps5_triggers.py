"""The PS5's DualSense adaptive triggers (runtime/platform/ps5_triggers.c), built on the host under ASan+UBSan with its
console calls stubbed (tests/runtime/t_ps5_triggers.c), and four mutated copies of it that must fail.

Why: scePadSetTriggerEffect takes a 120-byte block whose layout the payload SDK does not document, and values outside
the DualSense's ranges or a command every frame would only show on the console (T-039). The harness checks the
block's size and offsets; every command inside the ranges for all inputs and strengths; OFF at once when Pit Stop
opens, outside races, on disconnect, with strength 0 and at shutdown; no command for an unchanged block and at most
one per 33 ms under constant modulation; a refused pad left alone while players 1-4's others go on, and taken back on
reconnect; the switch's values. Negative controls, each a copy of the module with one thing broken, must fail: the
dedup removed, the range clamp removed, the ABI padding dropped, the lifecycle's pause ignored (the static asserts stop the build).

Run: uv run --with pytest pytest tests/runtime/test_ps5_triggers.py
"""

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
MODULE = ROOT / "runtime/platform/ps5_triggers.c"

# (name, text in the module, its broken replacement)
BROKEN = [
    ("nodedup", "if (pd->have_last && !memcmp(&pd->last, p, sizeof *p))", "if (0)"),
    ("noclamp", "return (uint8_t)(v < lo ? lo : v > hi ? hi : v);", "(void)lo, (void)hi; return (uint8_t)v;"),
    ("abi", "typedef struct { uint32_t mode; uint8_t padding[4]; TeData data; } TeCommand;",
     "typedef struct { uint32_t mode; TeData data; } TeCommand;"),
    ("nopause", "!plat_life_paused() && ", ""),
]  # fmt: skip


def _cc():
    for c in ("clang", "cc", "gcc"):
        if shutil.which(c):
            return c
    return None


def _build(tmp_path, cc, src):
    exe = tmp_path / "t_ps5_triggers"
    cmd = [cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-DMKW_PS5_NATIVE", f'-DSRC="{src}"',
           "-I", str(ROOT / "runtime/platform"), str(ROOT / "tests/runtime/t_ps5_triggers.c"), "-o", str(exe),
           "-lpthread", "-lm"]  # fmt: skip
    return exe, subprocess.run(cmd, capture_output=True, text=True)


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX and sanitizers")
def test_ps5_triggers(tmp_path):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    exe, r = _build(tmp_path, cc, MODULE)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
    assert r.returncode == 0 and r.stdout.strip().startswith("ok"), r.stdout + r.stderr


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX and sanitizers")
@pytest.mark.parametrize("name,good,bad", BROKEN, ids=[b[0] for b in BROKEN])
def test_ps5_triggers_negative_control(tmp_path, name, good, bad):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    text = MODULE.read_text(encoding="utf-8")
    assert text.count(good) == 1, f"{name}: the module changed, update the control"
    broken = tmp_path / f"ps5_triggers_{name}.c"
    broken.write_text(text.replace(good, bad), encoding="utf-8")
    exe, r = _build(tmp_path, cc, broken)
    if r.returncode:  # the ABI control: the static asserts stop the build
        assert "static assert" in r.stderr.lower() or "static_assert" in r.stderr.lower(), r.stderr
        return
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
    assert r.returncode != 0 and "FAILED" in r.stdout, f"{name} passed: " + r.stdout + r.stderr
