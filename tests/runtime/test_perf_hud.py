"""The compact performance HUD's rules (runtime/ui/menu/perf_hud.c), built on the host under ASan+UBSan
(tests/runtime/t_perf_hud.c), and mutated copies of it that must fail.

Why: MKW_PERF_OVERLAY=compact draws from these on the present thread every frame; a ring that writes past its end, a
graph that is not clamped or a stall drawn as one long spike would only show on the TV (T-041). The harness checks
the mode names and the F10 cycle (off -> fps -> compact -> full -> off), that compact is off for perfmon (no
sampling thread), the 120-frame ring's wrap, reset and stall handling, frame generation's made frames, the graph's
scale and clamping (0, 16.7, 33.3 ms, spikes, NaN), the severities at 60 and 30 fps and the memory thresholds.
Negative controls, each a copy of the module with one thing broken, must fail: the ring's wrap, the graph's clamp, the
stall reset, the cycle, compact sent to perfmon as full.

Run: uv run --with pytest pytest tests/runtime/test_perf_hud.py
"""

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
MODULE = ROOT / "runtime/ui/menu/perf_hud.c"

# (name, text in the module, its broken replacement)
BROKEN = [
    ("wrap", "h->head = (h->head + 1) % PERF_HUD_N;", "h->head = (h->head + 1) % (PERF_HUD_N + 1);"),
    ("clamp", "return v > 1 ? 1 : v;", "return v;"),
    ("stall", "perf_hud_reset(h);   // a stall", "(void)0;   // a stall"),
    ("cycle", 'case PERF_MODE_COMPACT: return "full";', 'case PERF_MODE_COMPACT: return "off";'),
    ("perfmon", "mode == PERF_MODE_COMPACT ? PERF_MODE_OFF : mode", "mode == PERF_MODE_COMPACT ? PERF_MODE_FULL : mode"),
]  # fmt: skip


def _cc():
    for c in ("clang", "cc", "gcc"):
        if shutil.which(c):
            return c
    return None


def _build(tmp_path, cc, src):
    exe = tmp_path / "t_perf_hud"
    cmd = [cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
           "-fno-sanitize-recover=all", f'-DSRC="{src}"', "-I", str(ROOT / "runtime"),
           str(ROOT / "tests/runtime/t_perf_hud.c"), "-o", str(exe), "-lm"]  # fmt: skip
    return exe, subprocess.run(cmd, capture_output=True, text=True)


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX and sanitizers")
def test_perf_hud(tmp_path):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    exe, r = _build(tmp_path, cc, MODULE)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    assert r.returncode == 0 and r.stdout.strip() == "ok", r.stdout + r.stderr


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX and sanitizers")
@pytest.mark.parametrize("name,good,bad", BROKEN, ids=[b[0] for b in BROKEN])
def test_perf_hud_negative_control(tmp_path, name, good, bad):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    text = MODULE.read_text(encoding="utf-8")
    assert text.count(good) == 1, f"{name}: the module changed, update the control"
    broken = tmp_path / f"perf_hud_{name}.c"
    broken.write_text(text.replace(good, bad), encoding="utf-8")
    exe, r = _build(tmp_path, cc, broken)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    # a check that fails, or the sanitizer stopping an out-of-bounds write
    assert r.returncode != 0 and ("FAILED" in r.stdout or "Sanitizer" in r.stderr), f"{name} passed: " + r.stdout
