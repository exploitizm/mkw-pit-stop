"""Hash the GLSL and reflection that sm86/translate gives for every extracted program, one line per program.

Why: a refactor of the translator must not change its output; two hash files compared with `cmp` say it in ~1 min,
without glslc (the census recompiles every program whose GLSL changed and does not show where).

Usage: uv run tools/shaders/glsl_hash.py OUT.tsv [--shaders DIR] [--decoder hand|spec] [--jobs N] [--native]
Compare the two outputs with `cmp before.tsv after.tsv`.
"""

import argparse
import csv
import hashlib
import json
import os
import sys
from concurrent.futures import ProcessPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "sm86/translate"), str(ROOT / "sm86/translate/frontend")]
sys.path.insert(0, str(ROOT / "tools/shaders"))

import glsl
from extract import mesh_control, trim
from program import Decoder
from translate import translator_hash
from native_lib import NativeError, Translator

_dec = None
_native = None
_shaders = ROOT / "build/shaders"


def init(shaders: Path, backend: str, spec: Path, native: Path | None = None) -> None:
    global _dec, _native, _shaders
    _shaders = shaders
    _native = Translator(native) if native else None
    _dec = None if native else Decoder(spec, backend=backend)


def one(row: tuple[str, str]) -> tuple[str, str]:
    sha, stage = row
    shaders = _shaders
    code = trim((shaders / f"{sha}.code").read_bytes(), stage)
    ctl = (shaders / f"{sha}.ctl").read_bytes()
    gs = shaders / f"{sha}.gsph"
    gsph = gs.read_bytes() if gs.exists() else b""
    try:
        if _native:
            src, refl, _ = _native.translate(
                code, ctl, stage, primitive_header=gsph, specialize=os.environ.get("SM86_SPEC", "0") == "1"
            )
        else:
            sph, insns = _dec.program(code, stage)
            shape = glsl.compute_shape(ctl) if stage == "cs" else None
            src, refl = glsl.translate(sph, insns, stage, shape, mesh_control=mesh_control(ctl, gsph))
        out = src + json.dumps(refl, sort_keys=True)
    except NativeError as e:
        out = f"Unsupported: {e}"
    except (glsl.Unsupported, KeyError, ValueError, IndexError) as e:  # the failure is the output to compare
        out = f"{type(e).__name__}: {e}"
    return sha, hashlib.sha256(out.encode()).hexdigest()


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("out", type=Path)
    ap.add_argument("--shaders", type=Path, default=ROOT / "build/shaders")
    ap.add_argument("--decoder", choices=("hand", "spec"), default=os.environ.get("SM86_DECODER", "hand"))
    ap.add_argument("--spec", type=Path, default=ROOT / "build/sm86/instructions.json")
    ap.add_argument("--native", action="store_true", help="hash the prebuilt C translator output")
    ap.add_argument("--native-library", type=Path, default=ROOT / "build/sm86-translator/libsm86.so")
    ap.add_argument("--jobs", type=int, default=min(os.cpu_count() or 1, 8))
    args = ap.parse_args()
    os.environ["SM86_DECODER"] = args.decoder
    with (args.shaders / "index.csv").open() as f:
        rows = [(r["sha1"], r["stage"]) for r in csv.DictReader(f)]
    native = args.native_library.resolve() if args.native else None
    lib_hash = hashlib.sha256(native.read_bytes()).digest() if native else None
    th = translator_hash(args.spec)
    with ProcessPoolExecutor(
        args.jobs, initializer=init, initargs=(args.shaders, args.decoder, args.spec, native)
    ) as pool:
        res = sorted(pool.map(one, rows, chunksize=16))
    # workers that started after an edit translate with other code than the first ones: the file would mix both
    # (12/11/2026: two censuses of the subroutine change taken while the translator was being edited)
    if translator_hash(args.spec) != th or (native and hashlib.sha256(native.read_bytes()).digest() != lib_hash):
        sys.exit("glsl_hash: the translator changed during the census: nothing written, run it again")
    args.out.write_text("".join(f"{sha}\t{h}\n" for sha, h in res))
    print(f"{len(res)} programs")


if __name__ == "__main__":
    main()
