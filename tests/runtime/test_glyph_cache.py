"""Check the button sheet's cache (runtime/ui/glyphs/glyphs.c, MKW_GLYPH_CACHE), built with t_glyph_cache.c.

Why: in the 2-rally Knockout Tour baseline (m1pt0, 06/12/2026) each upload of the game's button glyph sheet drew its 40
cells again, a 48-52 ms slot check under the texture lock on the replay thread, 5 times in the tour. With the cache on,
an upload with the same glyphs_generation copies the last drawing: the bytes must be those a fresh drawing gives, a
changed binding (another generation) must be drawn again, rows with padding keep their padding, and the switch's
"ab" mode follows rt_ab. The drawing's time with and without the cache is printed. Built with AddressSanitizer and
UndefinedBehaviorSanitizer when the compiler has them.

Run: uv run pytest tests/runtime/test_glyph_cache.py -s
"""

import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
RT = ROOT / "runtime"


def build(tmp_path: Path, sanitize: bool) -> Path:
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("no C compiler")
    exe = tmp_path / ("t_glyph_cache_san" if sanitize else "t_glyph_cache")
    flags = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-O1", "-g"] if sanitize else ["-O2"]
    cmd = [
        cc,
        "-std=gnu11",
        *flags,
        f"-I{RT}",
        f"-I{RT / 'input'}",
        f"-I{RT / 'core/base'}",
        f"-I{RT / 'ui/glyphs'}",
        str(Path(__file__).with_name("t_glyph_cache.c")),
        str(RT / "ui/glyphs/glyph_draw.c"),
        "-lm",
        "-o",
        str(exe),
    ]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode and sanitize:
        pytest.skip(f"no sanitizers here: {r.stderr[-300:]}")
    assert r.returncode == 0, r.stderr
    return exe


@pytest.mark.parametrize("sanitize", [False, True])
def test_glyph_cache(tmp_path: Path, sanitize: bool) -> None:
    exe = build(tmp_path, sanitize)
    r = subprocess.run([str(exe), str(RT / "ui/fonts/Roboto-Medium.ttf")], capture_output=True, text=True, timeout=120)
    print(r.stdout[-600:])
    assert r.returncode == 0, r.stdout + r.stderr
    assert r.stdout.rstrip().endswith("ok")
