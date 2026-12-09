"""The PS5 DualSense six-axis sensor and gyro steering (runtime/input/ps5_motion.c, ps5_motion_pad.c), built on the
host under ASan+UBSan with the console calls stubbed (tests/runtime/t_ps5_motion.c), plus mutated copies of
ps5_motion.c that the same checks must reject.

Why: the axes, the rest bias and the steering run on the console's motion thread beside the game; a flipped axis
steers the wrong way, a bias learnt from a moving pad walks the kart off the road over a Knockout Tour, a NaN reaches
the game's sensor fusion, and a missed disconnect keeps an old pad's bias. Only the hand on a console would notice. The
harness checks:
- part 1, ps5_motion.c alone: DualSense -> Switch frame (flat face up z = -1 G, tilts, pitch, pure rotations, the
  mapping is a rotation, both accelerometer signs), refused samples (NaN, Inf, out of range, all zero), the sign vote,
  the bias (1.5 deg/s learnt to < 0.05; a turning, slowly turning or shaken pad does not corrupt it; capped), the tilt
  a still pad as noisy as the console's (+-0.035 G, stray samples) learnt to 0.1 deg/s; the tilt through a gyro-only turn and settled by the accelerometer, roll independent of pitch, the steering value (dead zone,
  symmetry, clamp, sensitivity, NaN) and the stick mix (override, clamp, no jump);
- part 2, ps5_motion_pad.c: players 1-4 from the login list, the sensor enabled per handle and again every 2 s, each
  player's fusion fed from the reports the game's poll reads through the tap (the game gets them byte for byte; no
  read of its own, which emptied the game's queue on the console; every report of a 4-report poll fed 4 ms apart; a
  stalled thread's ring drops, never overruns; nothing copied while nobody wants the sensor), a disconnect, a failed read and a changed handle starting over, the intercepted pad and
  MKW_MOTION=0 not fed, steering only with MKW_PS5_GYRO_STEER=1 (left mirrors right, sensitivity live, bad knobs fall
  back, stale after 100 ms, none in probe mode).
Negative controls: ps5_motion.c with the face axis's sign flipped, with the steering clamp removed, with the bias learnt
from any sample, and with the stillness checks on raw samples (no low pass), must fail.

Run: uv run --with pytest pytest tests/runtime/test_ps5_motion.py
"""

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
SAN = "address,undefined"


def _cc():
    for c in ("clang", "cc", "gcc"):
        if shutil.which(c):
            return c
    return None


def _build(tmp_path, cc, part, motion_c, tag):
    exe = tmp_path / f"t_ps5_motion_{part}_{tag}"
    cmd = [cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           f"-fsanitize={SAN}", "-fno-sanitize-recover=all", f"-DPART={part}", "-DMKW_PS5_NATIVE",
           "-I", str(ROOT / "runtime"), "-I", str(ROOT / "runtime/input"), "-I", str(ROOT / "runtime/platform"),
           str(ROOT / "tests/runtime/t_ps5_motion.c"), str(motion_c), "-o", str(exe), "-lpthread", "-lm"]  # fmt: skip
    return exe, subprocess.run(cmd, capture_output=True, text=True)


def _run(exe):
    return subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)


@pytest.mark.skipif(sys.platform == "win32", reason="sanitizers")
@pytest.mark.parametrize("part", [1, 2])
def test_ps5_motion(tmp_path, part):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    exe, r = _build(tmp_path, cc, part, ROOT / "runtime/input/ps5_motion.c", "real")
    assert r.returncode == 0, r.stderr
    r = _run(exe)
    assert r.returncode == 0 and r.stdout.strip().startswith("ok"), r.stdout + r.stderr


MUTANTS = {
    # the out-of-face axis with the wrong sign: flat face up reads z = +1 G
    "flipped_face_axis": ("acc[2] = s * a[1];", "acc[2] = -s * a[1];"),
    # no clamp on the steering: past full lock it overflows +-32767
    "no_steer_clamp": ("    if (m > 1) m = 1;\n", ""),
    # the stillness checks on the raw samples (no low pass): the console's accelerometer noise breaks every window
    "no_acc_low_pass": ("#define ACC_LP_S 0.1 ", "#define ACC_LP_S 1e-9 "),
    # the bias learnt from any sample, still or not
    "bias_always": ("    if (!still) {", "    if (0 && !still) {"),
}


@pytest.mark.skipif(sys.platform == "win32", reason="sanitizers")
@pytest.mark.parametrize("name", sorted(MUTANTS))
def test_ps5_motion_negative_control(tmp_path, name):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    old, new = MUTANTS[name]
    src = (ROOT / "runtime/input/ps5_motion.c").read_text(encoding="utf-8")
    assert src.count(old) == 1, f"mutation site for {name} not found once"
    mutant = tmp_path / "ps5_motion.c"
    mutant.write_text(src.replace(old, new), encoding="utf-8")
    exe, r = _build(tmp_path, cc, 1, mutant, name)
    assert r.returncode == 0, r.stderr
    r = _run(exe)
    assert r.returncode != 0 and "FAILED" in r.stdout, f"{name} passed: the checks would miss it\n{r.stdout}"
