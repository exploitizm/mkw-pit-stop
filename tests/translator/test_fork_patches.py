"""Fork texture-heap and fixed-resolution patches: host destinations and original callees agree with the runtime.

Optional checks validate every patch against a user's decrypted ExeFS and count all alloc/free branches. Run:
MKW_TEST_EXEFS_100=/path/to/100/exefs MKW_TEST_EXEFS_180=/path/to/180/exefs MKW_TEST_EXEFS_190=/path/to/190/exefs \\
  uv run pytest tests/translator/test_fork_patches.py
"""

import os
from pathlib import Path
import re
import sys

import numpy as np
import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "recomp"))
import patches  # noqa: E402
from layout import layout  # noqa: E402
from module import Module  # noqa: E402
from versions import detect  # noqa: E402


def version_fields(number):
    text = (ROOT / "runtime/core/boot/version.c").read_text()
    row = re.split(r"\.number\s*=\s*" + str(number) + r"\b", text)[1].split(".number", 1)[0]
    return {name: int(value, 16) for name, value in re.findall(r"\.(\w+)\s*=\s*(0x[0-9a-f]+)", row)}


def table_path(number):
    return ROOT / ("recomp/patches-mkw.txt" if number == 100 else f"recomp/patches-mkw-{number}.txt")


def sites(number, group):
    table = table_path(number).read_text()
    return [
        tuple(int(x, 16) for x in row)
        for row in re.findall(rf"^site {group} main ([0-9a-f]+) ([0-9a-f]+) ([0-9a-f]+)", table, re.M)
    ]


def bl_target(pc, word):
    assert word >> 26 == 0b100101
    return pc + (((word & 0x3FFFFFF) ^ 0x2000000) - 0x2000000) * 4


@pytest.mark.parametrize("number", [100, 180, 190])
def test_texheap_hosts_match_original_callees_and_patch_page(number):
    fields = version_fields(number)
    source = (ROOT / "runtime/core/boot/patches.c").read_text()
    slots = {
        fields[f"texheap_{kind}_fn"]: int(
            re.search(rf"#define TEXHEAP_{kind.upper()}_HOST (0x[0-9a-f]+)", source)[1], 16
        )
        for kind in ("init", "free", "alloc")
    }
    rows = sites(number, "texheap")
    assert len(rows) == 5
    callees = [bl_target(pc, old) for pc, old, _ in rows]
    assert callees.count(fields["texheap_init_fn"]) == 1
    assert callees.count(fields["texheap_free_fn"]) == 1
    assert callees.count(fields["texheap_alloc_fn"]) == 3
    pages = {bl_target(pc, new) - slots[bl_target(pc, old)] for pc, old, new in rows}
    assert len(pages) == 1
    assert next(iter(pages)) % patches.PAGE == 0
    assert all(
        fields[name] for name in ("texheap_pool_lr", "texheap_vt", "texheap_base_vt", "heap_roots", "expheap_vt")
    )


@pytest.mark.parametrize("number", [100, 180, 190])
def test_fixed_resolution_preserves_the_flags_register(number):
    rows = sites(number, "fixedres")
    assert len(rows) == 1
    _, old, new = rows[0]
    assert old == 0xB9400009  # ldr w9, [x0]
    assert new == 0x52800009  # mov w9, #0


@pytest.mark.parametrize("number", [100, 180, 190])
def test_decrypted_exefs_patches_and_complete_allocator_coverage(number):
    path = os.environ.get(f"MKW_TEST_EXEFS_{number}")
    if not path:
        pytest.skip(f"set MKW_TEST_EXEFS_{number} to validate the private executable")
    exefs = Path(path)
    assert detect(exefs).number == number
    mods = layout(exefs)
    table = patches.load(table_path(number), mods)
    fields = version_fields(number)
    for name, base, _ in mods:
        mod = Module(name, exefs / name, base)
        patches.check(table, mod, name)
        if name != "main":
            continue
        pc, _, new = sites(number, "texheap")[0]
        init_slot = int(
            re.search(r"#define TEXHEAP_INIT_HOST (0x[0-9a-f]+)", (ROOT / "runtime/core/boot/patches.c").read_text())[
                1
            ],
            16,
        )
        assert table.page - base == bl_target(pc, new) - init_slot
        words = mod.words.astype(np.int64)
        mask = (words & 0x7C000000) == 0x14000000  # BL and tail B: neither can escape the census
        offsets = np.flatnonzero(mask) * 4 + mod.nso.text[0]
        targets = offsets + (((words[mask] & 0x3FFFFFF) ^ 0x2000000) - 0x2000000) * 4
        rows = sites(number, "texheap")
        for kind in ("alloc", "free"):
            target = fields[f"texheap_{kind}_fn"]
            found = set(int(x) for x in offsets[targets == target])
            hooked = {pc for pc, old, _ in rows if bl_target(pc, old) == target}
            assert hooked <= found
            # Reset has one internal free in every version; all three allocations are external and hooked.
            assert len(found - hooked) == (1 if kind == "free" else 0)


@pytest.mark.parametrize("number", [180, 190])
def test_road_score_host_matches_original_callee_and_patch_page(number):
    fields = version_fields(number)
    source = (ROOT / "runtime/core/boot/patches.c").read_text()
    slot = int(re.search(r"#define ROAD_SCORE_HOST (0x[0-9a-f]+)", source)[1], 16)
    ((pc, old, new),) = sites(number, "roadscore")
    assert bl_target(pc, old) == fields["road_score_fn"]
    pc2, old2, new2 = sites(number, "texheap")[0]
    page = bl_target(pc2, new2) - int(re.search(r"#define TEXHEAP_INIT_HOST (0x[0-9a-f]+)", source)[1], 16)
    assert bl_target(pc, new) == page + slot
