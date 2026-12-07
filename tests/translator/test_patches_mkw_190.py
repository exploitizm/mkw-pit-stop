"""recomp/patches-mkw-190.txt's zstd sites: every bl to ZSTD_decompressMultiFrame (main+0xf340) without a DDict goes
to host_multiframe.

- the `site zstd` rows whose expected word is a bl to main+0xf340 all replace it with a bl to one patch page slot.
- with the 1.9.0 binary DB (build/bindb-190.sqlite, tools/analisis/bin/bindb.py; skipped without it), every function
  that calls main+0xf340 with a bl holds a site: main+0xd040's call (d36c) was missing and a 1.9.0 run decoded 1 call
  on the host and the rest in the lifted decoder, so Classic VS never saw its archive (#1113). The thunk with a DDict
  (main+0xd030) reaches it with a tail b, which cannot be a site.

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
MULTIFRAME = 0xF340


def bl_target(at: int, word: int) -> int:
    assert word >> 26 == 0b100101, f"{word:08x} at main+{at:x} is not a bl"
    imm = word & 0x3FFFFFF
    return at + ((imm - (1 << 26) if imm >> 25 else imm) << 2)


def zstd_sites() -> list[tuple[int, int, int]]:
    """The zstd set's sites that replace a bl to MultiFrame (the set's other one, bc4c, is the stream's)."""
    rows = re.findall(r"^site zstd main ([0-9a-f]+) ([0-9a-f]{8}) ([0-9a-f]{8})", TABLE.read_text(), re.M)
    sites = [(int(a, 16), int(old, 16), int(new, 16)) for a, old, new in rows]
    return [s for s in sites if bl_target(s[0], s[1]) == MULTIFRAME]


def test_sites_replace_bls_to_multiframe_with_one_host_slot():
    sites = zstd_sites()
    assert sites
    assert len({bl_target(a, new) for a, _, new in sites}) == 1


@pytest.mark.skipif(not DB.exists(), reason="needs build/bindb-190.sqlite (the game's 1.9.0 main)")
def test_every_function_calling_multiframe_with_a_bl_has_a_site():
    out = subprocess.run([sys.executable, str(ROOT / "tools/analisis/bin/q.py"), "callers", f"main+{MULTIFRAME:#x}",
                          "--db", str(DB)], capture_output=True, text=True, check=True).stdout
    callers = [int(m, 16) for m in re.findall(r"^\s+main\+(0x[0-9a-f]+)\s*$", out, re.M)]
    assert callers, out
    sites = [a for a, _, _ in zstd_sites()]
    # a site belongs to the closest caller start at or below it
    owners = {max(c for c in callers if c <= a) for a in sites if any(c <= a for c in callers)}
    assert sorted(set(callers) - owners) == [], f"callers of MultiFrame without a site: {out}"
