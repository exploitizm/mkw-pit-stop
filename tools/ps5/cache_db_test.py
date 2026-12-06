"""Host test of ps5_mesa-cache-db-io-unlocked.patch: RADV's shader-cache lookups must not wait for its file writes.

Why: on the PS5 a title's writes slow to ~2 MiB/s after a ~2 GB burst (23/11/2026), and Mesa's cache database held
a part's lock through each write. Every shader compile looks its shaders up first (a miss reads every part), so
compiles waited seconds, and the draws needing them with them (T-008: 0.9-10.9 s frames and a 40.7 s hang on a cold
cache, a 3.0 s frame warm).

What: copies the four cache-database files of the pinned PS5_Mesa checkout twice, applies the patch to one, builds
cache_db_test.c against each with the host gcc and the checkout's util sources, and runs them with fwrite slowed to
the console's rate. The unpatched build must show the stall (a lookup over 500 ms: the test reproduces the bug); the
patched one must pass in every mode (lookups under 50 ms, everything read back right, after a reopen too, compaction).
No console, no game files.

Run: uv run tools/ps5/cache_db_test.py [--mesa build/ps5-stack/PS5_Mesa]
"""

import argparse
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[1]
FILES = ["mesa_cache_db.c", "mesa_cache_db.h", "mesa_cache_db_multipart.c", "mesa_cache_db_multipart.h"]
UTIL = ["crc32.c", "hash_table.c", "ralloc.c", "os_time.c", "u_debug.c", "simple_mtx.c", "futex.c", "u_call_once.c",
        "u_atomic.c"]
DEFINES = ["-D_GNU_SOURCE", "-DHAVE_PTHREAD", "-DHAVE_ENDIAN_H", "-DHAVE_SECURE_GETENV", "-DHAVE_DLFCN_H",
           "-DHAVE_DLADDR", "-DHAVE_TIMESPEC_GET", "-DHAVE_FLOCK", "-DHAVE_STRUCT_TIMESPEC", "-DENABLE_SHADER_CACHE"]
# (arguments, what they exercise): size limit in MiB and number of parts
MODES = [([], "default limit, 50 parts"), (["100"], "100 MiB, 50 parts"), (["2", "2"], "2 MiB, 2 parts: compaction")]
LINE = re.compile(r"longest miss ([\d.]+) ms, longest hit ([\d.]+) ms, (\d+) wrong results")


def build(mesa: Path, src: Path, out: Path) -> Path:
    inc = out / "inc/util"
    inc.mkdir(parents=True)
    for f in FILES:
        if f.endswith(".h"):
            shutil.copy(src / f, inc / f)
    flags = ["-O1", "-g", "-w", *DEFINES, f"-I{out / 'inc'}", f"-I{inc}", f"-I{mesa / 'src'}",
             f"-I{mesa / 'src/util'}", f"-I{mesa / 'include'}"]
    objs = []
    sources = [src / f for f in FILES if f.endswith(".c")] + [mesa / "src/util" / f for f in UTIL]
    for c in [*sources, HERE / "cache_db_test.c"]:
        o = out / (c.name + ".o")
        subprocess.run(["gcc", *flags, "-c", str(c), "-o", str(o)], check=True)
        objs.append(o)
    o = out / "u_qsort.o"
    subprocess.run(["g++", "-O1", "-w", "-DHAVE_ENDIAN_H", f"-I{mesa / 'src'}", f"-I{mesa / 'src/util'}",
                    f"-I{mesa / 'include'}", "-c", str(mesa / "src/util/u_qsort.cpp"), "-o", str(o)], check=True)
    exe = out / "cache_db_test"
    subprocess.run(["g++", "-o", str(exe), *map(str, objs), str(o), "-lpthread", "-ldl"], check=True)
    return exe


def run(exe: Path, args: list[str], work: Path) -> tuple[int, str, tuple[float, float, int] | None]:
    db = Path(tempfile.mkdtemp(dir=work))
    r = subprocess.run([str(exe), str(db), *args], capture_output=True, text=True, timeout=300)
    line = (r.stdout.strip().splitlines() or [r.stderr.strip()])[-1]
    m = LINE.search(line)
    return r.returncode, line, (float(m[1]), float(m[2]), int(m[3])) if m else None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--mesa", type=Path, default=REPO / "build/ps5-stack/PS5_Mesa", help="pinned PS5_Mesa checkout")
    a = ap.parse_args()
    mesa = a.mesa.resolve()
    if not (mesa / "src/util/mesa_cache_db.c").is_file():
        print(f"cache_db_test: no PS5_Mesa checkout at {mesa} (--mesa)", file=sys.stderr)
        return 2
    patch = HERE / "ps5_mesa-cache-db-io-unlocked.patch"
    ok = True
    with tempfile.TemporaryDirectory(prefix="cache_db_test-") as t:
        work = Path(t)
        trees = {}
        for v in ("unpatched", "patched"):
            d = work / v / "src/util"
            d.mkdir(parents=True)
            for f in FILES:
                shutil.copy(mesa / "src/util" / f, d / f)
            if v == "patched":
                subprocess.run(["patch", "-s", "-d", str(work / v), "-p1", "-i", str(patch)], check=True)
            trees[v] = build(mesa, d, work / f"build-{v}")
        rc, line, res = run(trees["unpatched"], [], work)
        reproduced = res is not None and max(res[0], res[1]) > 500
        print(f"unpatched, {MODES[0][1]}: {line}")
        print(f"  stall {'reproduced' if reproduced else 'NOT reproduced: the test no longer shows the bug'}")
        ok &= reproduced
        for args, what in MODES:
            rc, line, res = run(trees["patched"], args, work)
            print(f"patched, {what}: {line}")
            if rc != 0:
                print(f"  FAILED (exit {rc})")
                ok = False
    print("cache_db_test: " + ("passed" if ok else "FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
