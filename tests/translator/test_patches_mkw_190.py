"""1.9.0 zstd sites: every direct call to ZSTD_decompressMultiFrame without a DDict reaches host_multiframe.

With the optional private binary database, every direct caller must have a patch site. The second wrapper's
missing patch left Classic VS decoding in the lifted decoder (#1113); the DDict thunk uses a tail branch.

Usage: uv run pytest tests/translator/test_patches_mkw_190.py
"""

from __future__ import annotations

from pathlib import Path
import re
import subprocess
import sys

import pytest

ROOT = Path(__file__).resolve().parents[2]
TABLE = ROOT / "recomp/patches-mkw-190.txt"
DB = ROOT / "build/bindb-190.sqlite"
VERSION_ROW = (ROOT / "runtime/core/boot/version.c").read_text().split(".number = 190,", 1)[1]
MULTIFRAME = int(re.search(r"\.zstd_multiframe = (0x[0-9a-f]+)", VERSION_ROW)[1], 16)


def bl_target(at: int, word: int) -> int:
    assert word >> 26 == 0b100101, f"{word:08x} at main+{at:x} is not a bl"
    imm = word & 0x3FFFFFF
    return at + ((imm - (1 << 26) if imm >> 25 else imm) << 2)


def zstd_sites() -> list[tuple[int, int, int]]:
    """The zstd set's sites that replace a bl to MultiFrame (excluding the stream decoder)."""
    rows = re.findall(r"^site zstd main ([0-9a-f]+) ([0-9a-f]{8}) ([0-9a-f]{8})", TABLE.read_text(), re.M)
    sites = [(int(a, 16), int(old, 16), int(new, 16)) for a, old, new in rows]
    return [s for s in sites if bl_target(s[0], s[1]) == MULTIFRAME]


def test_sites_replace_bls_to_multiframe_with_one_host_slot():
    sites = zstd_sites()
    assert sites
    assert len({bl_target(a, new) for a, _, new in sites}) == 1


@pytest.mark.skipif(not DB.exists(), reason="needs build/bindb-190.sqlite (the game's 1.9.0 main)")
def test_every_function_calling_multiframe_with_a_bl_has_a_site():
    out = subprocess.run(
        [sys.executable, str(ROOT / "tools/analisis/bin/q.py"), "callers", f"main+{MULTIFRAME:#x}", "--db", str(DB)],
        capture_output=True,
        text=True,
        check=True,
    ).stdout
    callers = [int(m, 16) for m in re.findall(r"^\s+main\+(0x[0-9a-f]+)\s*$", out, re.M)]
    assert callers, out
    sites = [a for a, _, _ in zstd_sites()]
    # a site belongs to the closest caller start at or below it
    owners = {max(c for c in callers if c <= a) for a in sites if any(c <= a for c in callers)}
    assert sorted(set(callers) - owners) == [], f"callers of MultiFrame without a site: {out}"
