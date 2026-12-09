"""The PS5's DualSense light bar (runtime/platform/ps5_lightbar.c), built on the host under ASan+UBSan with its console
call stubbed (tests/runtime/t_ps5_lightbar.c), and six mutated copies of it that must fail.

Why: the bar's colours, the drift tiers' charge times, the flashes and the call rate only show on the console, and a
light bar call every frame would put IPC on the pads' path (T-042). The harness checks the tiers at 0.8, 2.0 and 3.8 s
of charge, the release flash and the reset, no charge driving straight, the impact flash and its guard against
strobing, the item colour, the 2-4 player fallback to player colours and the way back, Pit Stop, menus, player, off,
reconnect and shutdown at once, the player's colour while the system UI has the pad (Home, a suspend), no call for an unchanged colour and none closer than 34 ms under constant change, the
switch's values. Negative controls, each a copy of the module with one thing broken, must fail: the 2-player fallback,
the dedup, the rate limit, the tier progression, the impact guard and the lifecycle's pause.

Run: uv run --with pytest pytest tests/runtime/test_ps5_lightbar.py
"""

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
MODULE = ROOT / "runtime/platform/ps5_lightbar.c"

# (name, text in the module, its broken replacement)
BROKEN = [
    ("no2p", ".multi = connected >= 2", ".multi = connected >= 99"),
    ("nodedup", "if (pd->have_sent && !memcmp(pd->sent, rgb, 3)) { skipped_same++; return; }", ""),
    ("nogap", "if (!force && pd->have_sent && now - pd->sent_at < MIN_GAP_NS)", "if (0)"),
    ("notiers", "m->tier = m->charge >= TIER3_S ? 3 : m->charge >= TIER2_S ? 2 : m->charge >= TIER1_S ? 1 : 0;",
     "m->tier = m->charge >= TIER1_S ? 1 : 0;"),
    ("noguard", "m->impact_quiet_until = m->flash_until + IMPACT_COOL_NS;", "m->impact_quiet_until = 0;"),
    ("nopause", "int paused = plat_life_paused();", "int paused = 0;"),
]  # fmt: skip


def _cc():
    for c in ("clang", "cc", "gcc"):
        if shutil.which(c):
            return c
    return None


def _build(tmp_path, cc, src):
    exe = tmp_path / "t_ps5_lightbar"
    cmd = [cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-DMKW_PS5_NATIVE", f'-DSRC="{src}"',
           "-I", str(ROOT / "runtime/platform"), str(ROOT / "tests/runtime/t_ps5_lightbar.c"), "-o", str(exe),
           "-lpthread", "-lm"]  # fmt: skip
    return exe, subprocess.run(cmd, capture_output=True, text=True)


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX and sanitizers")
def test_ps5_lightbar(tmp_path):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    exe, r = _build(tmp_path, cc, MODULE)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
    assert r.returncode == 0 and r.stdout.strip().startswith("ok"), r.stdout + r.stderr


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX and sanitizers")
@pytest.mark.parametrize("name,good,bad", BROKEN, ids=[b[0] for b in BROKEN])
def test_ps5_lightbar_negative_control(tmp_path, name, good, bad):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    text = MODULE.read_text(encoding="utf-8")
    assert text.count(good) == 1, f"{name}: the module changed, update the control"
    broken = tmp_path / f"ps5_lightbar_{name}.c"
    broken.write_text(text.replace(good, bad), encoding="utf-8")
    exe, r = _build(tmp_path, cc, broken)
    assert r.returncode == 0, r.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
    assert r.returncode != 0 and "FAILED" in r.stdout, f"{name} passed: " + r.stdout + r.stderr
