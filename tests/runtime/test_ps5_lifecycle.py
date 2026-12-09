"""The PS5 title's lifecycle (runtime/platform/ps5_lifecycle.c: Home, the Control Center, Rest Mode), built on the host
under ASan+UBSan with libSceSystemService and the runtime's hooks stubbed (tests/runtime/t_ps5_lifecycle.c), and
mutated copies of it that must fail.

Why: a suspend only happens on the console, where a hook in the wrong order (the declare before the GPU drain), a
pause that never happens or a resume that leaves the pacers on the old clock would show as a hang, a black screen or
a stuck trigger minutes into a test. The harness checks every transition and the hooks' exact order, an hour's clock
jump and a clock going backwards, the ABI blocks' sizes, and the console side's polling (events drained and bounded,
the MKW_PS5_SUSPEND values). Negative controls, each a copy with one thing broken, must fail: the declare before the
drain, no pause on a suspend, no generation bump on a resume, no false-suspend guard, the status block's size wrong
(the static asserts stop the build).

Run: uv run --with pytest pytest tests/runtime/test_ps5_lifecycle.py
"""

import shutil
import subprocess
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
MODULE = ROOT / "runtime/platform/ps5_lifecycle.c"
HEADER = ROOT / "runtime/platform/ps5_lifecycle.h"

# (name, file, text in it, its broken replacement)
BROKEN = [
    ("declare_first", MODULE,
     "    int drained = 1;\n    if (L->h.gpu_quiesce) {",
     "    if (L->h.declare_ready) L->h.declare_ready(L->h.user);\n    int drained = 1;\n    if (L->h.gpu_quiesce) {"),
    ("no_pause", MODULE, "    set_state(L, PS5_LIFE_SUSPENDING);\n    hold(L);", "    set_state(L, PS5_LIFE_SUSPENDING);"),
    ("no_gen", MODULE,
     "static void release(Ps5Life *L) {\n    __atomic_add_fetch(&plat_life_resume_gen_v, 1, __ATOMIC_RELEASE);",
     "static void release(Ps5Life *L) {"),
    ("no_false_guard", MODULE, "        else if (now > L->ready_at && now - L->ready_at >= L->false_ns) {",
     "        else if (0) {"),
    ("abi", HEADER, "    uint8_t reserved[127];", "    uint8_t reserved[131];"),
]  # fmt: skip


def _cc():
    for c in ("clang", "cc", "gcc"):
        if shutil.which(c):
            return c
    return None


def _build(tmp_path, cc, src, inc):
    exe = tmp_path / "t_ps5_lifecycle"
    cmd = [cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
           "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-DMKW_PS5_NATIVE", f'-DSRC="{src}"',
           "-I", str(inc), "-I", str(ROOT / "runtime/platform"), str(ROOT / "tests/runtime/t_ps5_lifecycle.c"),
           "-o", str(exe), "-lpthread", "-lm"]  # fmt: skip
    return exe, subprocess.run(cmd, capture_output=True, text=True)


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX and sanitizers")
def test_ps5_lifecycle(tmp_path):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    exe, r = _build(tmp_path, cc, MODULE, ROOT / "runtime/platform")
    assert r.returncode == 0, r.stderr
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    assert r.returncode == 0 and r.stdout.strip().startswith("ok"), r.stdout + r.stderr


@pytest.mark.skipif(sys.platform == "win32", reason="POSIX and sanitizers")
@pytest.mark.parametrize("name,path,good,bad", BROKEN, ids=[b[0] for b in BROKEN])
def test_ps5_lifecycle_negative_control(tmp_path, name, path, good, bad):
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    work = tmp_path / "src"
    work.mkdir()
    for f in (MODULE, HEADER):  # both copied: the module includes its header from its own folder first
        text = f.read_text(encoding="utf-8")
        if f == path:
            assert text.count(good) == 1, f"{name}: the module changed, update the control"
            text = text.replace(good, bad)
        (work / f.name).write_text(text, encoding="utf-8")
    exe, r = _build(tmp_path, cc, work / MODULE.name, work)
    if r.returncode:  # the ABI control: the static asserts stop the build
        assert name == "abi", r.stderr
        assert "static assert" in r.stderr.lower() or "static_assert" in r.stderr.lower(), r.stderr
        return
    assert name != "abi", "the wrong status size built"
    r = subprocess.run([str(exe)], capture_output=True, text=True, timeout=120)
    assert r.returncode != 0 and "FAILED" in r.stdout, f"{name} passed: " + r.stdout + r.stderr
