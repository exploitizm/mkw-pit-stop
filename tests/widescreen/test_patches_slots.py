"""The patch page's host slots (patches.c, race_scene.c, game.c, graphchk*.c, ov_zstd.c): no two hosts share one.

Each set of recomp/patches-mkw*.txt branches into the patch page at a fixed offset whose host the runtime registers;
two hosts at the same offset stop the game at start with "rt_register_host: … registered twice" (uw388b, 07/12/2026:
a new host at 0xe10, which is race_scene.c's RT_RACE_HOST + 0x10).
"""

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def test_no_two_hosts_share_a_patch_page_slot():
    slots = []
    for path in sorted((ROOT / "runtime").rglob("*.[ch]")):
        text = path.read_text(errors="replace")
        slots += [int(v, 16) for v in re.findall(r"#define \w+_HOST\s+(0x[0-9a-f]{3})\b", text)]
    version = (ROOT / "runtime/core/boot/version.h").read_text()
    race = int(re.search(r"#define RT_RACE_HOST (0x[0-9a-f]+)", version)[1], 16)
    count = int(re.search(r"#define RT_RACE_EVENTS (\d+)", version)[1])
    slots = [s for s in slots if s != race] + [race + 0x10 * k for k in range(count)]
    shared = sorted({hex(s) for s in slots if slots.count(s) > 1})
    assert not shared, f"patch page slots used twice: {shared}"
    assert all(s < 0x1000 for s in slots), "a host outside the patch page"
