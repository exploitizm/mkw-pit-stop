"""The PS5 DualSense haptics and speaker (runtime/platform/ps5_haptics.c, ps5_pad_speaker.c, ps5_pad_dsp.h), built on
the host under ASan+UBSan and TSan with their console calls stubbed (tests/runtime/t_ps5_pad.c).

Why: both run on threads of their own beside the game, fed by the sound output thread through a lock-free ring and by
the game thread through a sequence-locked slot (T-036); a ring that loses order, a torn rumble value, a NaN or an
out-of-range sample, a port left open or a pad left in advanced mode after its user signs out would only show on the
console, in the hand. The harness checks, in three builds:
- the DSP alone: ring wraparound over ~600,000 frames, all-or-nothing pushes, silence when short or empty, the lag drop;
  under TSan a producer and a consumer at once (every frame read once and in order, or counted dropped); the 30-180 Hz
  tactile band and the 400 Hz-8 kHz speaker band (pass and stop bands), the gate, NaN/Inf/huge inputs; the soft clipper
  and volume scaling; the probe chime (0.5 s, 880 Hz by zero crossings, bounded); the player table against the
  template's rule; the knob parser;
- ps5_haptics.c: players 1-4 opened and closed as users sign in and out, a pad not opened yet, a refused port or
  advanced mode (that pad alone back to the motors), an output that keeps failing, no port left at teardown; samples
  bounded at gain 4 with the texture far past full scale; PermitVibration(false) and stale sides silent; recovery
  after a NaN value; under TSan the game thread's writes racing the reader without a torn value;
- ps5_pad_speaker.c: off unless set, the PADSPK (4) mono (0) port and its stereo fallback, a refused port, the
  volume's range, the menu's chime request, 1 as the chimes alone and tv adding the TV copy.

Run: uv run --with pytest pytest tests/runtime/test_ps5_haptics_speaker.py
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


def _build(tmp_path, cc, part, san, threads):
    exe = tmp_path / f"t_ps5_pad_{part}_{san.replace(',', '_')}"
    cmd = [cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           f"-fsanitize={san}", "-fno-sanitize-recover=all", f"-DPART={part}", "-DMKW_PS5_NATIVE",
           "-I", str(ROOT / "runtime/platform"), str(ROOT / "tests/runtime/t_ps5_pad.c"), "-o", str(exe),
           "-lpthread", "-lm"]  # fmt: skip
    if threads:
        cmd.insert(1, "-DTHREADS")
    return exe, subprocess.run(cmd, capture_output=True, text=True)


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX threads and sanitizers")
@pytest.mark.parametrize("part", [1, 2, 3])
@pytest.mark.parametrize("san", ["address,undefined", "thread"])
def test_ps5_pad(tmp_path, part, san):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    exe, r = _build(tmp_path, cc, part, san, san == "thread")
    if r.returncode and san == "thread" and "thread" in r.stderr:
        pytest.skip("no TSan here: " + r.stderr[-200:])
    assert r.returncode == 0, r.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=300)
    assert r.returncode == 0 and r.stdout.strip().startswith("ok"), r.stdout + r.stderr
