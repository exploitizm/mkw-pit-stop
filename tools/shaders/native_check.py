"""Compare independently dumped C translator stages with the Python reference on extracted programs.

The native library must be built ahead of time with sm86/native/build.py; no compilation occurs in this checker.
Usage: uv run tools/shaders/native_check.py [--shaders build/shaders-180] [--sample N] [--stages program,flow]
"""

import argparse
import csv
import ctypes
import hashlib
import json
import re
import subprocess
from concurrent.futures import ThreadPoolExecutor, as_completed
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "sm86/translate"), str(ROOT / "sm86/translate/frontend"), str(ROOT / "tools/shaders")]

import flow
import glsl
from extract import mesh_control, trim
from program import Decoder
from native_lib import Translator, NativeError


class Branch(ctypes.Structure):
    _fields_ = [("at", ctypes.c_int), ("target", ctypes.c_int), ("condition", ctypes.c_char_p)]


class Result(ctypes.Structure):
    _fields_ = [("data", ctypes.c_void_p), ("error", ctypes.c_void_p), ("arena_bytes", ctypes.c_size_t)]


class Native:
    def __init__(self, path: Path):
        self.lib = ctypes.CDLL(str(path))
        self.lib.sm86_dump_program.argtypes = [
            ctypes.c_void_p,
            ctypes.c_size_t,
            ctypes.c_void_p,
            ctypes.c_size_t,
            ctypes.c_char_p,
            ctypes.POINTER(Result),
        ]
        self.lib.sm86_dump_alu.argtypes = self.lib.sm86_dump_program.argtypes
        self.lib.sm86_dump_operations.argtypes = self.lib.sm86_dump_program.argtypes
        self.lib.sm86_dump_flow.argtypes = [
            ctypes.POINTER(ctypes.c_char_p),
            ctypes.c_size_t,
            ctypes.POINTER(Branch),
            ctypes.c_size_t,
            ctypes.c_int,
            ctypes.POINTER(Result),
        ]
        self.lib.sm86_stage_free.argtypes = [ctypes.POINTER(Result)]
        self.lib.st_oracle.argtypes = [ctypes.c_uint, ctypes.c_char_p, ctypes.c_uint]
        self.lib.st_oracle.restype = ctypes.c_uint
        self.peak = 0

    def result(self, fn, *args):
        r = Result()
        try:
            ok = fn(*args, ctypes.byref(r))
            self.peak = max(self.peak, r.arena_bytes)
            if not ok:
                raise RuntimeError(ctypes.string_at(r.error).decode() if r.error else "native allocation failed")
            return json.loads(ctypes.string_at(r.data))
        finally:
            self.lib.sm86_stage_free(ctypes.byref(r))

    def program(self, code, ctl, stage):
        return self.result(self.lib.sm86_dump_program, code, len(code), ctl, len(ctl), stage.encode())

    def operations(self, code, ctl, stage):
        try:
            return self.result(self.lib.sm86_dump_operations, code, len(code), ctl, len(ctl), stage.encode())
        except RuntimeError as e:
            return {"error": str(e)}

    def alu(self, code, ctl, stage):
        try:
            return self.result(self.lib.sm86_dump_alu, code, len(code), ctl, len(ctl), stage.encode())
        except RuntimeError as e:
            return {"error": str(e)}

    def flow(self, stmts, branches, raw=False):
        s = (ctypes.c_char_p * len(stmts))(*(x.encode() for x in stmts))
        b = (Branch * len(branches))(
            *(Branch(k, t, c.encode() if c is not None else None) for k, (t, c) in branches.items())
        )
        return self.result(self.lib.sm86_dump_flow, s, len(s), b, len(b), int(raw))


def program_dump(dec, code, ctl, stage):
    trimmed = trim(code, stage)
    sph, insns = dec.program(trimmed, stage)
    return {
        "stage": stage,
        "trim_size": len(trimmed),
        "shape": list(glsl.compute_shape(ctl)),
        "sph": {"stage": sph.stage, "words": list(sph.words)} if sph else None,
        "insns": [
            {
                "pc": i.pc,
                "word": f"{i.word:032x}",
                "op": i.op,
                "cls": i.cls,
                "fields": {
                    name: [[value, slot.width] for slot, value in iv.slot_values] + ["|".join(iv.symbols or ())]
                    for name, iv in i.f.items()
                },
            }
            for i in insns
        ],
    }


ALU_OPS = set(
    "FSETP ISETP UISETP IADD3 UIADD3 IMAD UIMAD SHF USHF LEA ULEA LOP3 ULOP3 PLOP3 UPLOP3 MOV UMOV FADD FFMA FMUL MUFU FMNMX FSEL SEL USEL IMNMX R2UR UBREV POPC UPOPC IABS FLO UFLO SGXT PRMT P2R UP2UR R2P F2FP I2F I2FP F2I FRND FSET CS2R HADD2 HMNMX2 HSETP2".split()
)


def alu_dump(dec, code, stage):
    from glsl.core import Builder

    sph, insns = dec.program(trim(code, stage), stage)
    b, statements = Builder(sph, stage), []
    try:
        for i in insns:
            b.predicated = i.v("Pg", 7) != 7 or bool(i.v("Pg@not", 0)) or i.v("UPg", 7) != 7
            statements.append(b.insn(i) if i.op in ALU_OPS else None)
    except (glsl.Unsupported, KeyError, ValueError, IndexError) as e:
        return {"error": str(e)}
    return {"statements": statements, "regs": sorted(b.regs), "uregs": sorted(b.uregs), "cbufs": sorted(b.cbufs)}


def operations_dump(dec, code, stage):
    from glsl.core import Builder

    sph, insns = dec.program(trim(code, stage), stage)
    b, statements = Builder(sph, stage), []
    writes = [i for i in insns if i.op == "ISBEWR"]
    b.task = stage == "vs" and bool(writes) and all(i.sym("base") == "ATTR" and i.sym("skew") != "SKEW" for i in writes)
    b.mesh = any(i.sym("skew") == "SKEW" for i in insns)
    b.zombie = stage == "cs" and any(i.op == "BAR" for i in insns)
    try:
        for i in insns:
            b.predicated = i.v("Pg", 7) != 7 or bool(i.v("Pg@not", 0)) or i.v("UPg", 7) != 7
            if i.op in ("BRA", "CALL", "RET", "BRX", "BRXU"):
                statements.append(None)
                continue
            b.fold_new.clear()
            stmt = b.insn(i)
            b.track_ssbo(i)
            for n in {int(x) for x in re.findall(r"\br(\d+) = ", stmt or "")} - b.fold_new:
                b.fold.pop(n, None)
            statements.append(stmt)
    except (glsl.Unsupported, KeyError, ValueError, IndexError) as e:
        return {"error": str(e)}
    out = {"statements": statements, "lmem_bytes": b.lmem_bytes}
    for key in ("regs", "uregs", "cbufs", "cbufs_w", "in_attrs", "out_attrs", "ssbos", "ssbos_written"):
        out[key] = sorted(getattr(b, key))
    for key in ("ur_ssbo", "ur_derived", "reg_ssbo"):
        out[key] = [list(x) for x in sorted(getattr(b, key).items())]
    for key in ("textures", "images"):
        out[key] = [[*k, v] for k, v in getattr(b, key).items()]
    return out


def first_difference(a, b, path=""):
    if type(a) is not type(b):
        return f"{path}: {type(a).__name__} != {type(b).__name__}"
    if isinstance(a, dict):
        if a.keys() != b.keys():
            return f"{path}: keys {a.keys() ^ b.keys()}"
        for key in a:
            d = first_difference(a[key], b[key], path + "." + str(key))
            if d:
                return d
    elif isinstance(a, list):
        if len(a) != len(b):
            return f"{path}: lengths {len(a)} != {len(b)}"
        for k, (x, y) in enumerate(zip(a, b)):
            d = first_difference(x, y, path + f"[{k}]")
            if d:
                return d
    elif a != b:
        if isinstance(a, str):
            at = next((k for k, (x, y) in enumerate(zip(a, b)) if x != y), min(len(a), len(b)))
            return f"{path} at character {at}: {a[max(0, at - 60) : at + 180]!r} != {b[max(0, at - 60) : at + 180]!r}"
        return f"{path}: {str(a)[:240]!r} != {str(b)[:240]!r}"
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--shaders", type=Path, default=ROOT / "build/shaders")
    ap.add_argument("--library", type=Path, default=ROOT / "build/sm86-translator/libsm86.so")
    ap.add_argument("--sample", type=int)
    ap.add_argument("--stages", default="program,flow,alu,operations,final")
    ap.add_argument("--dump-dir", type=Path, help="write Python/native intermediate JSON pairs for each selected stage")
    ap.add_argument("--json", type=Path)
    ap.add_argument("--jobs", type=int, default=1)
    ap.add_argument("--shard", default="0/1", help=argparse.SUPPRESS)
    args = ap.parse_args()
    if args.jobs > 1:
        destination = args.json or ROOT / "build/sm86-translator/check-parallel.json"
        destination.parent.mkdir(parents=True, exist_ok=True)
        started = time.monotonic()

        def shard(k):
            output = destination.with_name(destination.stem + f"-part{k}.json")
            command = [
                sys.executable,
                str(Path(__file__).resolve()),
                "--shaders",
                str(args.shaders),
                "--library",
                str(args.library),
                "--stages",
                args.stages,
                "--shard",
                f"{k}/{args.jobs}",
                "--json",
                str(output),
            ]
            if args.dump_dir:
                command += ["--dump-dir", str(args.dump_dir)]
            if args.sample:
                command += ["--sample", str(args.sample)]
            output.unlink(missing_ok=True)  # a failed worker must never reuse an earlier passing shard report
            with output.with_suffix(".log").open("w") as log:
                run = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT)
            result = (
                json.loads(output.read_text())
                if output.exists()
                else {
                    "programs": 0,
                    "flow_programs": 0,
                    "differences": 1,
                    "first": [{"error": f"worker {k} exited {run.returncode}"}],
                    "peak_arena_bytes": 0,
                }
            )
            if run.returncode and not result["differences"]:
                result["differences"] = 1
                result["first"] = [{"error": f"worker {k} exited {run.returncode}"}]
            return result

        results = []
        with ThreadPoolExecutor(args.jobs) as pool:
            for future in as_completed([pool.submit(shard, k) for k in range(args.jobs)]):
                results.append(future.result())
                print(f"{len(results)}/{args.jobs} shards finished", flush=True)
        result = {
            "programs": sum(r["programs"] for r in results),
            "flow_programs": sum(r["flow_programs"] for r in results),
            "differences": sum(r["differences"] for r in results),
            "first": [x for r in results for x in r["first"]][:5],
            "peak_arena_bytes": max(r["peak_arena_bytes"] for r in results),
            "seconds": time.monotonic() - started,
            "jobs": args.jobs,
        }
        destination.write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps(result, indent=2), flush=True)
        return int(bool(result["differences"]))
    native, dec = Native(args.library), Decoder()
    translator = Translator(args.library)
    for seed in range(4):
        for name in ("C0", "C1", "C99999", "X7"):
            for occurrence in (0, 1, 31, 19999):
                expected = hashlib.blake2b(f"{seed}:{name}:{occurrence}".encode(), digest_size=1).digest()[0] & 1
                assert native.lib.st_oracle(seed, name.encode(), occurrence) == expected
    rows = list(csv.DictReader((args.shaders / "index.csv").open()))
    if args.sample:
        rows = rows[:: max(1, len(rows) // args.sample)][: args.sample]
    part, parts = map(int, args.shard.split("/"))
    if not 0 <= part < parts:
        ap.error("invalid shard")
    rows = rows[part::parts]
    failures, flow_count = [], 0
    original = flow.structure
    current = ""
    if args.dump_dir:
        args.dump_dir.mkdir(parents=True, exist_ok=True)

    def dump(name, ref, got):
        if args.dump_dir:
            for side, value in (("python", ref), ("native", got)):
                (args.dump_dir / f"{current}-{name}-{side}.json").write_text(json.dumps(value, indent=1) + "\n")

    def record(stmts, branches):
        nonlocal flow_count
        flow_count += 1
        for raw, fn in ((True, flow._structure), (False, original)):
            try:
                ref = fn(stmts, branches)
            except flow.Fail:
                ref = None
            got = native.flow(stmts, branches, raw)
            dump(f"flow-{flow_count}-{int(raw)}", ref, got)
            diff = first_difference(ref, got)
            if diff:
                artifact = ROOT / "build/sm86-translator" / f"flow-diff-{current}.json"
                artifact.write_text(
                    json.dumps(
                        {"stmts": stmts, "branches": branches, "raw": raw, "python": ref, "native": got}, indent=1
                    )
                )
                failures.append({"program": current, "stage": "flow-raw" if raw else "flow", "difference": diff})
                print(failures[-1], flush=True)
        return original(stmts, branches)

    if "flow" in args.stages.split(","):
        flow.structure = record
    started = time.monotonic()
    k = 0
    for k, row in enumerate(rows, 1):
        current, stage = row["sha1"], row["stage"]
        code = (args.shaders / f"{current}.code").read_bytes()
        ctl = (args.shaders / f"{current}.ctl").read_bytes()
        if "program" in args.stages.split(","):
            ref, got = program_dump(dec, code, ctl, stage), native.program(code, ctl, stage)
            dump("program", ref, got)
            diff = first_difference(ref, got)
            if diff:
                failures.append({"program": current, "stage": "program", "difference": diff})
                print(failures[-1], flush=True)
        if "final" in args.stages.split(","):
            from glsl import int_hints

            sph, insns = dec.program(trim(code, stage), stage)
            c1 = args.shaders / f"{current}.c1"
            constants = c1.read_bytes() if c1.exists() else b""
            gs = args.shaders / f"{current}.gsph"
            gsph = gs.read_bytes() if gs.exists() else b""
            for driver in (False, True):
                try:
                    src, refl = glsl.translate(
                        sph,
                        insns,
                        stage,
                        glsl.compute_shape(ctl) if stage == "cs" else None,
                        constants,
                        mesh_control=mesh_control(ctl, gsph),
                    )
                    cs = refl.get("cs_glsl")
                    if driver:
                        refl.update(int_hints.hints(src, stage, refl))
                        if stage == "cs":
                            refl["cs_table"] = ",".join(str(ctl[o]) for o in (0xB1, 0xB2, 0xB3, 0xB6, 0xA9))
                        refl.pop("cs_glsl", None)
                    ref = {"glsl": src, "reflection": refl, "compute_glsl": cs}
                except (glsl.Unsupported, KeyError, ValueError, IndexError) as e:
                    ref = {"error": str(e)}
                try:
                    src, refl, cs = translator.translate(
                        code, ctl, stage, constants, gsph, driver=driver, specialize=glsl.core.SPEC_ON
                    )
                    got = {"glsl": src, "reflection": refl, "compute_glsl": cs}
                except NativeError as e:
                    got = {"error": str(e)}
                dump("driver" if driver else "final", ref, got)
                diff = first_difference(ref, got)
                if not diff and "reflection" in ref:
                    diff = first_difference(
                        json.dumps(ref["reflection"], indent=1),
                        json.dumps(got["reflection"], indent=1),
                        "reflection-json",
                    )
                if diff:
                    artifact = ROOT / "build/sm86-translator" / f"final-diff-{current}-{int(driver)}.json"
                    artifact.write_text(json.dumps({"python": ref, "native": got}, indent=1))
                    failures.append({"program": current, "stage": "driver" if driver else "final", "difference": diff})
                    print(failures[-1], flush=True)
        if "operations" in args.stages.split(","):
            ref, got = operations_dump(dec, code, stage), native.operations(code, ctl, stage)
            dump("operations", ref, got)
            diff = first_difference(ref, got)
            if diff:
                artifact = ROOT / "build/sm86-translator" / f"operations-diff-{current}.json"
                artifact.write_text(json.dumps({"python": ref, "native": got}, indent=1))
                failures.append({"program": current, "stage": "operations", "difference": diff})
                print(failures[-1], flush=True)
        if "alu" in args.stages.split(","):
            ref, got = alu_dump(dec, code, stage), native.alu(code, ctl, stage)
            dump("alu", ref, got)
            diff = first_difference(ref, got)
            if diff:
                artifact = ROOT / "build/sm86-translator" / f"alu-diff-{current}.json"
                artifact.write_text(json.dumps({"python": ref, "native": got}, indent=1))
                failures.append({"program": current, "stage": "alu", "difference": diff})
                print(failures[-1], flush=True)
        if "flow" in args.stages.split(","):
            sph, insns = dec.program(trim(code, stage), stage)
            try:
                c1 = args.shaders / f"{current}.c1"
                glsl.translate(
                    sph,
                    insns,
                    stage,
                    glsl.compute_shape(ctl) if stage == "cs" else None,
                    c1.read_bytes() if c1.exists() else b"",
                )
            except glsl.Unsupported, KeyError, ValueError, IndexError:
                pass
        if failures:
            break
        if k % 1000 == 0:
            print(f"{k}/{len(rows)} programs checked", flush=True)
    result = {
        "programs": k,
        "flow_programs": flow_count,
        "differences": len(failures),
        "first": failures[:3],
        "peak_arena_bytes": max(native.peak, translator.peak_arena),
        "seconds": time.monotonic() - started,
    }
    print(json.dumps(result, indent=2), flush=True)
    if args.json:
        args.json.write_text(json.dumps(result, indent=2) + "\n")
    return int(bool(failures))


if __name__ == "__main__":
    raise SystemExit(main())
