"""Check road_score.c (MKW_ROAD_SCORE): the road score in host code equals the game's main+0x2183410 (1.9.0) and
main+0x2155ef0 (1.8.0) to the bit.

Why: the score picks the roads of a race, so one different bit could change it. Two levels, both with t_road_score.c:
always, the shortcuts (box rejection, the skipped distance and powf) against the same code without them; and, given the
user's own generated C and ExeFS, against the lifted original with the game's own powf and expf, on random courses, the
4000 and 5000 unit limits, equal, empty and NaN pieces, and every float the powf and expf arguments can take. Negative
control: a wrong limit must be caught. The copied game code stays in the test's temporary folder.
Run: MKW_TEST_GENERATED_190=<generated C, desktop layout> MKW_TEST_EXEFS_190=<exefs> \\
  uv run pytest tests/runtime/test_road_score.py (or _180, any layout; without them only the first level; skipped without Clang)
"""

import json
import os
import re
import shutil
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
BOOT = ROOT / "runtime/core/boot"
MAIN, SDK = 0x7000000000, 0x7004600000
FUNCTIONS = {
    "main": (0x2183410, 0x25DD4C0, 0x762AB0, 0x7EEAA0, 0x9F3C00, 0x2BE0300, 0x2BE0380, 0x2BE03A0),
    "sdk": (0x77F300, 0x77A4D0, 0x83ED40, 0x783060, 0x783090, 0x77ED60, 0x77ED70, 0x77ED90, 0x77EDC0, 0x74D870),
}
LIST_GOT = MAIN + 0x3701830
IMPORTS = {   # GOT slot: the sdk function (powf, expf, sqrtf in main; round in the sdk)
    MAIN + 0x37280B8: SDK + 0x77F300, MAIN + 0x37280C8: SDK + 0x77A4D0, MAIN + 0x3728078: SDK + 0x783090,
    SDK + 0xE3B958: SDK + 0x783060,
}
PARTS = min(os.cpu_count() or 1, 16)


def build(tmp, name, *flags, sources=()):
    cc = shutil.which("clang")
    if not cc or os.name == "nt":
        pytest.skip("requires Clang and mmap")
    exe = tmp / name
    cmd = [cc, "-std=gnu17", "-O2", "-march=x86-64-v3", "-fno-strict-aliasing", "-Wall", f"-I{BOOT}", *flags]
    cmd += [str(ROOT / "tests/runtime/t_road_score.c"), *map(str, sources), "-lm", "-o", str(exe)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr[-4000:]
    return exe


def run(exe, parts, courses, *extra):
    def one(i):
        args = [str(exe), str(1 + i * courses), str(courses), *([*extra, str(i), str(parts)] if extra else [])]
        return subprocess.run(args, capture_output=True, text=True, cwd=exe.parent)

    with ThreadPoolExecutor(parts) as pool:
        return list(pool.map(one, range(parts)))


def test_shortcuts_change_nothing(tmp_path):
    exe = build(tmp_path, "t", "-fsanitize=address,undefined", "-fno-sanitize-recover", sources=[BOOT / "road_score.c"])
    for r in run(exe, 4, 12):
        assert r.returncode == 0, r.stdout + r.stderr[-3000:]


def test_a_wrong_limit_is_caught(tmp_path):
    text = (BOOT / "road_score.c").read_text()
    assert text.count("low, 4000.0f)") == 1
    (tmp_path / "wrong.c").write_text(text.replace("low, 4000.0f)", "low, 3900.0f)"))
    exe = build(tmp_path, "t", sources=[tmp_path / "wrong.c"])
    assert any(r.returncode == 1 and "wrong" in r.stdout for r in run(exe, 4, 60))


def lifted_180(tmp, gen, exefs):
    """1.8.0's copy: the functions are followed from the score itself, the bases read from the generated layout.json."""
    sys.path.insert(0, str(ROOT / "recomp"))
    from module import Module

    base = {m["name"]: int(m["base"], 16) for m in json.loads((gen / "layout.json").read_text())}
    mods = {n: Module(n, exefs / n, base[n]) for n in ("main", "sdk")}
    score, list_got = base["main"] + 0x2155EF0, base["main"] + 0x36CE848
    code = {}
    for n in mods:
        for chunk in (gen / n).glob("*.c"):
            for m in re.finditer(r"^void (f_[0-9a-f]+)\(Cpu \*c\) \{\n.*?^\}\n", chunk.read_text(), re.S | re.M):
                code[m[1]] = m[0]
    sdk = {s[0]: base["sdk"] + s[3] for s in mods["sdk"].nso.syms if s[2]}
    slots = {}   # GOT slot: the sdk symbol it holds
    for m in mods.values():
        for off, _, sym, _ in m.nso.relocs:
            if sym and m.nso.syms[sym][0] in sdk:
                slots[m.base + off] = m.nso.syms[sym][0]
    bodies, todo, imports = {}, [f"f_{score:x}"], {}
    while todo:
        name = todo.pop()
        if name in bodies:
            continue
        body = bodies[name] = code[name]
        todo += re.findall(r"\bf_[0-9a-f]+\b", body)
        stub = r"x16 = \(uint64_t\)\((0x[0-9a-f]+)ull\);\n    \{ uint64_t ea = x16 \+ (0x[0-9a-f]+)ull"
        for page, off in re.findall(stub, body):
            at = int(page, 16) + int(off, 16)
            imports[at] = sdk[slots[at]]
            todo.append(f"f_{imports[at]:x}")
    decl = "".join(f"void {n}(Cpu *c);\n" for n in sorted(bodies))
    (tmp / "lifted.c").write_text('#include "cpu.h"\n#include "simd.h"\n' + decl + "\n".join(bodies.values()))
    pages = {int(a, 16) & ~0xFFF for b in bodies.values() for a in re.findall(r"\((0x[0-9a-f]{9,})ull\);", b)}
    pages |= {p + 0x1000 for p in pages} | {a & ~0xFFF for a in (list_got, *imports)}
    rows = []
    for p in sorted(pages):
        for m in mods.values():
            if m.in_image(p, 4096):
                (tmp / f"{p:x}").write_bytes(m.image[p - m.base : p - m.base + 4096])
                rows.append(f'{{{p:#x}, "{p:x}"}}')
    table = ", ".join(f"{{{slot:#x}, {fn:#x}, f_{fn:x}}}" for slot, fn in imports.items())
    (tmp / "lifted.h").write_text(
        decl + f"#define SCORE f_{score:x}\n#define POWF f_{sdk['powf']:x}\n#define EXPF f_{sdk['expf']:x}\n"
        f"#define LIST_GOT {list_got:#x}\n#define IMPORTS {table}\n#define PAGES {', '.join(rows)}\n"
    )
    return tmp


@pytest.fixture(scope="module", params=[180, 190])
def lifted(request, tmp_path_factory):
    if request.param == 180:
        gen, exefs = os.environ.get("MKW_TEST_GENERATED_180"), os.environ.get("MKW_TEST_EXEFS_180")
        if not gen or not exefs:
            pytest.skip("needs MKW_TEST_GENERATED_180 and MKW_TEST_EXEFS_180")
        return lifted_180(tmp_path_factory.mktemp("road180"), Path(gen), Path(exefs))
    gen, exefs = os.environ.get("MKW_TEST_GENERATED_190"), os.environ.get("MKW_TEST_EXEFS_190")
    if not gen or not exefs:
        pytest.skip("needs MKW_TEST_GENERATED_190 and MKW_TEST_EXEFS_190")
    tmp = tmp_path_factory.mktemp("road")
    sys.path.insert(0, str(ROOT / "recomp"))
    from module import Module

    base = {"main": MAIN, "sdk": SDK}
    bodies = {}
    for mod, offsets in FUNCTIONS.items():
        want = {f"f_{base[mod] + o:x}" for o in offsets}
        for chunk in sorted((Path(gen) / mod).glob("*.c")):
            text = chunk.read_text()
            for name in [n for n in want if f"\nvoid {n}(Cpu *c) {{" in text]:
                bodies[name] = re.search(rf"^void {name}\(Cpu \*c\) \{{\n.*?^\}}\n", text, re.S | re.M)[0]
            want -= bodies.keys()
            if not want:
                break
        assert not want, f"not in the generated C: {want}"
    names = sorted({n for b in bodies.values() for n in re.findall(r"\bf_[0-9a-f]+\b", b)} | bodies.keys())
    assert set(names) == set(bodies), f"also needed: {set(names) - set(bodies)}"
    decl = "".join(f"void {n}(Cpu *c);\n" for n in names)
    (tmp / "lifted.c").write_text('#include "cpu.h"\n#include "simd.h"\n' + decl + "\n".join(bodies.values()))
    pages = {int(a, 16) & ~0xFFF for b in bodies.values() for a in re.findall(r"\(0x(70[0-9a-f]{8})ull\);", b)}
    pages |= {p + 0x1000 for p in pages} | {a & ~0xFFF for a in (LIST_GOT, *IMPORTS)}
    rows = []
    for mod in ("main", "sdk"):
        m = Module(mod, Path(exefs) / mod, base[mod])
        for p in sorted(pages):
            if m.in_image(p, 4096) and not (mod == "main" and p >= SDK):
                (tmp / f"{p:x}").write_bytes(m.image[p - m.base : p - m.base + 4096])
                rows.append(f'{{{p:#x}, "{p:x}"}}')
    imports = ", ".join(f"{{{slot:#x}, {fn:#x}, f_{fn:x}}}" for slot, fn in IMPORTS.items())
    (tmp / "lifted.h").write_text(
        decl + f"#define SCORE f_{MAIN + 0x2183410:x}\n#define POWF f_{SDK + 0x77F300:x}\n"
        f"#define EXPF f_{SDK + 0x77A4D0:x}\n#define LIST_GOT {LIST_GOT:#x}\n"
        f"#define IMPORTS {imports}\n#define PAGES {', '.join(rows)}\n"
    )
    return tmp


def flags(tmp):
    return ["-DLIFTED", "-w", f"-I{ROOT / 'runtime/cpu'}", f"-I{tmp}"]


def test_equals_the_lifted_original(lifted):
    exe = build(lifted, "same", *flags(lifted), sources=[BOOT / "road_score.c", lifted / "lifted.c"])
    done = run(exe, PARTS, 400, "exhaustive")
    print("".join(r.stdout for r in done))
    for r in done:
        assert r.returncode == 0, r.stdout + r.stderr[-3000:]


def test_the_lifted_comparison_can_fail(lifted):
    text = (BOOT / "road_score.c").read_text()
    assert text.count("MADD(dir[2], v[2],") == 1   # one rounding more: a last-bit difference
    text = text.replace("MADD(dir[2], v[2],", "(dir[2] * v[2] +")
    (lifted / "wrong.c").write_text(text)
    exe = build(lifted, "wrong", *flags(lifted), sources=[lifted / "wrong.c", lifted / "lifted.c"])
    assert any(r.returncode == 1 and "wrong" in r.stdout for r in run(exe, 4, 12))
