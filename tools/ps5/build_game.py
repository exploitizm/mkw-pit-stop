"""Cross-build the MKW runtime and its local lift as a private PS5 title.

Use `uv run tools/ps5/build_game.py --stack DIR --inventory` for the
game-free compile and import report. Add the completed PS5 lift and extracted
ExeFS with `--generated DIR --exefs DIR` to build the loader-stage title.

`--pgo-use FILE` compiles the generated C with a profile (`llvm-profdata merge` of the .profraw files of a Linux
build with `tools/build/build.py --pgo-gen`, same generated tree): objects in `game-objects/lift-pgo`, so the
build without it keeps its own, and the clang warnings about functions whose profile is missing or out of date
are summed up at the end (a generator change since the profile shows there).
`--gen-opt O2` compiles the generated C at -O2 instead of -O1 (objects in `lift-O2` / `lift-pgo-O2`): plain -O2 lost
to -O1 (more instructions and memory operands in the hottest functions, docs/ps5/roadmap.md), but with a profile clang
optimizes only the hot code and keeps the cold paths small, so -O2 is meant to be measured together with --pgo-use.

The runtime itself (everything but the generated C: the replay, the memory layer, the kernel) has its own switches,
for a profile taken on the console (the PS5 SDK has no profile runtime, so the PC's could only profile the game code):
`--pgo-gen-runtime` instruments it (clang's front end, value profiling off) and links compiler-rt's buffer writer,
built here from LLVM 21.1.8's source (`--profile-rt-src`, the clang the SDK runs), with runtime/core/diag/pgo_ps5_rt.c;
the run writes logs/mkw-pgo-<pid>-*.profraw beside mkw.log (MKW_PGO_AT, core/diag/pgo.c). `--pgo-use-runtime FILE`
compiles it with the merged profile (`llvm-profdata merge`). `--lto thin` compiles it as ThinLTO bitcode, compiled to
code in the relocatable links (`ld.lld -r`, given `-mllvm -emulated-tls` as prospero-lld gives the final link: the
console needs it and the code generation of a link does not take it from the objects). Each combination has its own
object folder (game-objects/rt-gen, rt-pgo, rt-lto, rt-pgo-lto), so switching between them recompiles nothing twice.
By default the runtime is ThinLTO and takes build/pgo/rt.profdata when that file exists (`--lto off`,
`--pgo-use-runtime none` for neither): both builders link the runtime object made here, so a release gets the
profile's gain only when the build that makes it has the profile (release_ps5.py checks runtime-build.json).
"""

import argparse
import hashlib
import json
import re
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from contextlib import nullcontext
from pathlib import Path

from build_smoke import (APP_SDK, GLM, MESA, ROOT, TEMPLATE, VULKAN, png, require_checkout,
                         require_radv, write_changed)
from build import game_id, module_glue, port_version
import hud_layouts  # noqa: E402  (recomp/, on the path through build: patches.c's screen-edge HUD table)
from ext_glue import ext_sources, ext_table
from plugin_glue import plugin_ninja, plugin_table

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "i18n"))
import catalog  # noqa: E402  (tools/i18n: the menu texts of every language, from i18n/*.po)
from layout import output_lock, placement_defines, read_checked
from nup_writer import write_nup

WORK = ROOT / "build/ps5-game"
# The runtime's console profile, used by default when present (--pgo-use-runtime); kept out of git (taken from a
# game run). RT_BUILD_JSON beside the objects says how the runtime was compiled (release_ps5.py checks it).
RT_PROFILE = ROOT / "build/pgo/rt.profdata"
RT_BUILD_JSON = "runtime-build.json"
PROFILE = "ps5-high144"
TITLE_ID = "PPSA99193"
TITLE_NAME = "Mario Kart World: Pit Stop"
ICON = ROOT / "docs/images/icon0.png"
# param.json flexibleMemorySize, MiB. Flexible and direct memory share the app's budget on the PS5: 1024 left 11,712
# MiB of direct memory, which long sessions ran out of (docs/ps5/roadmap.md section 4), while flexible memory peaked at
# ~460-490 MiB in use ("flex free 562 MiB" in run pack1, 16/11/2026; task 38's report). 640 keeps ~150 MiB of that
# spare and should give the direct memory ~384 MiB more; the census line's "dmem free N of M MiB" shows M.
FLEXIBLE_MIB = 640
# --pgo-gen-runtime: compiler-rt's profile runtime, the part that lays the raw profile out in memory (no file I/O, no
# value profiling, no atexit); pgo_ps5_rt.c gives it the section bounds. Its source, LLVM 21.1.8 = the SDK's clang
# (prospero-llvm-config --version), Apache-2.0 WITH LLVM-exception, fetched into build/, not part of the tree.
PROFILE_RT_SRC = ROOT / "build/pgo/src/compiler-rt-21.1.8.src"
PROFILE_RT_FILES = ("InstrProfiling", "InstrProfilingBuffer", "InstrProfilingWriter", "InstrProfilingInternal",
                    "InstrProfilingVersionVar")   # the raw format version, which front-end instrumentation leaves to it
RUNTIME = ROOT / "runtime"
PLATFORM_SOURCES = {
    "common", "prot_watch", "ps5_guest_memory", "ps5_memory", "ps5_mixed", "ps5_loader_io",
    "ps5_heap_pieces", "ps5_memcmp", "ps5_mutex", "ps5_threads", "ps5_fiber", "ps5_recv", "ps5_sys", "ps5_audio", "ps5_haptics", "ps5_pad_speaker",
    "ps5_triggers",
    "ps5_lightbar",
    "ps5_lifecycle",
    "sigsample",
    "fault_guard",
}
SDL_EXCLUDES = {
    "gfx_window_sdl.c", "input_sdl.c", "menu_sdl.cpp",
    "imgui_impl_sdl3.cpp", "imgui_impl_sdlrenderer3.cpp",
}


def source_files() -> list[Path]:
    sources = []
    for source in RUNTIME.rglob("*"):
        if source.suffix not in (".c", ".cpp"):
            continue
        relative = source.relative_to(ROOT)
        if relative.parts[:3] == ("runtime", "ui", "launcher"):
            continue
        if relative.parts[:2] == ("runtime", "platform") and source.stem not in PLATFORM_SOURCES:
            continue
        if source.stem.endswith("_win"):
            continue
        if source.name in SDL_EXCLUDES:
            continue
        sources.append(source)
    return sorted(sources)


def title_setup(template: Path, title: Path) -> None:
    if not title.is_dir():
        # new-title.py rejects ':' in --name; pass a plain name and set the full title in param.json below.
        safe_name = re.sub(r"[^A-Za-z0-9 ._-]", "", TITLE_NAME)[:40].strip()
        identity = dict(os.environ, GIT_AUTHOR_NAME=TITLE_NAME, GIT_COMMITTER_NAME=TITLE_NAME,
                        GIT_AUTHOR_EMAIL="mkw@localhost", GIT_COMMITTER_EMAIL="mkw@localhost")
        with tempfile.TemporaryDirectory(dir=title.parent) as directory:
            staged = Path(directory) / "title"
            # No --flexible-memory: the template offers only 448 or 1024 and refused 640, so a fresh checkout's first
            # build failed (18/11/2026; older checkouts had a title already). param.json gets FLEXIBLE_MIB below.
            subprocess.run([sys.executable, str(template / "ps5/tools/new-title.py"), str(staged),
                            "--title-id", TITLE_ID, "--name", safe_name, "--refresh", "60"], check=True, env=identity)
            (staged / "ps5/sce_sys/icon0.png").unlink(missing_ok=True)
            staged.rename(title)
    # The home screen icon: our own "MKW: Pit Stop" drawing (tools/build/pit_stop_icon.py), rewritten on every build so a
    # title made before it, or a changed drawing, picks it up; link-title.sh copies it into dist/<title>/sce_sys.
    icon = title / "ps5/sce_sys/icon0.png"
    write_changed(icon, ICON.read_bytes() if ICON.is_file() else png(512))
    param_path = title / "ps5/sce_sys/param.json"
    param = json.loads(param_path.read_text(encoding="utf-8"))
    changed = False
    loc = param.setdefault("localizedParameters", {}).setdefault("en-US", {})
    if loc.get("titleName") != TITLE_NAME:
        loc["titleName"] = TITLE_NAME
        changed = True
    kernel = param.setdefault("kernel", {})
    if kernel.get("flexibleMemorySize") != FLEXIBLE_MIB << 20:
        kernel["flexibleMemorySize"] = FLEXIBLE_MIB << 20
        changed = True
    if "flexibleMemorySize" in param:   # a top-level key does nothing: the kernel section's is the one read
        param.pop("flexibleMemorySize")
        changed = True
    if "pagetableMemorySizeInMib" in param.get("amm", {}):
        param["amm"].pop("pagetableMemorySizeInMib", None)
        if not param["amm"]:
            param.pop("amm", None)
        changed = True
    if changed:
        param_path.write_text(json.dumps(param, indent=2) + "\n", encoding="utf-8")


def ninja_path(path: Path) -> str:
    return str(path).replace("$", "$$").replace(" ", "$ ").replace(":", "$:")


def compile_objects(sdk: Path, template: Path, includes: list[Path], env: dict[str, str],
                    jobs: int, generated: Path | None, exefs: Path | None,
                    pgo_use: Path | None = None, gen_opt: str = "O1",
                    gen_frame_pointers: bool = False, ext: list[Path] | None = None,
                    plugins: list[Path] | None = None, rt_gen: bool = False, rt_use: Path | None = None,
                    lto: bool = False, pdirect: bool = False) -> tuple[list[Path], bool]:
    out = WORK / ("game-objects" if generated else "inventory-objects")
    out.mkdir(parents=True, exist_ok=True)
    write_changed(out / "guest_layout.h", ("#pragma once\n" + placement_defines(PROFILE)).encode())
    write_changed(out / "hud_layouts.h", hud_layouts.header_text().encode())   # as build.py writes it in rt/
    ident = game_id(PROFILE)
    common = ["-march=znver2", "-fPIC", "-fno-strict-aliasing", "-ffunction-sections", "-fdata-sections"]
    include_dirs = sorted({RUNTIME, *(p.parent for p in RUNTIME.rglob("*.h"))})
    volk = template / "ps5/third_party/volk"
    flags = [*common, "-O2", "-DMKW_PS5_NATIVE", "-DIMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS",
             f'-DRT_GAME_ID="{ident}"',
             "-fno-jump-tables", "-DVK_NO_PROTOTYPES", "-include", str(volk / "volk.h"),
             *(f"-I{p}" for p in [out, *include_dirs, *includes, template / "external", ROOT / "scratchpad/vma"])]
    if pdirect:
        flags.append("-DMKW_PDIRECT")
    # Without a frame pointer rbp is one more register in all the game's code (1.1 % less of it); the host's stack
    # walkers fall back on scanning the stack (sigsample.c), and --gen-frame-pointers keeps it for a profile.
    genflags = [*common, f"-{gen_opt}", "-fno-omit-frame-pointer" if gen_frame_pointers else "-fomit-frame-pointer",
                "-Wno-return-type", "-Wno-unused-label", "-fvisibility=hidden",
                f"-I{RUNTIME / 'cpu'}"]
    # PGO changes layout, inlining and branch weights only, never what a guest instruction computes.
    # -Wprofile-instr-missing: a function the profile does not know, i.e. not compiled in the instrumented build.
    if pgo_use is not None:
        genflags += [f"-fprofile-instr-use={pgo_use}", "-Wprofile-instr-missing"]
    # The runtime's own (--pgo-gen-runtime, --pgo-use-runtime, --lto): the cc and cxx rules only, never the generated C
    # (its profile is --pgo-use's) nor compiler-rt's files (the runtime must not count itself)
    rtflags = []
    if rt_gen:   # value profiling off: its runtime (InstrProfilingValue.c) allocates and prints, the buffer writer
        # leaves its data out anyway, and indirect-call promotion is not what this profile is for
        # The instrumentation through the compiler's own flag, not the driver's -fprofile-instr-generate: for PS
        # targets the driver also makes each object ask the link for libclang_rt.profile_nosubmission.a (a .deplibs
        # entry, which -fno-autolink keeps), and the SDK has none; the runtime is linked from source instead
        rtflags += ["-Xclang", "-fprofile-instrument=clang", "-mllvm", "-enable-value-profiling=false",
                    "-DMKW_PGO_GEN"]
    if rt_use is not None:
        rtflags += [f"-fprofile-instr-use={rt_use}", "-Wprofile-instr-missing"]
    if lto:
        rtflags += ["-flto=thin"]
    variant = ("rt-gen" if rt_gen else "rt-pgo" if rt_use is not None else "rt") + ("-lto" if lto else "")
    variant = "" if variant == "rt" else variant   # the plain build keeps its objects where they always were
    ninja = []
    for name, compiler, options in (
        ("cc", "prospero-clang", ["-std=gnu11", *flags, *rtflags]),
        ("cxx", "prospero-clang++", ["-std=c++17", *flags, *rtflags]),
        ("lift", "prospero-clang", [*genflags]),
    ):
        invocation = shlex.join([str(sdk / "bin" / compiler), *options]).replace("$", "$$")
        ninja += [f"rule {name}", f"  command = {invocation} $extra -MMD -MF $out.d -c $in -o $out",
                  "  depfile = $out.d", "  deps = gcc", "  description = compile $in"]
    files = [(source, source.relative_to(ROOT), "cxx" if source.suffix == ".cpp" else "cc")
             for source in source_files()]
    # Use the MIT template implementation itself, including the console log
    # sink and display dispatch loader. No template example main is linked.
    files += [(template / "ps5/src/platform.c", Path("template/platform.c"), "cc"),
              (template / "ps5/third_party/volk/volk.c", Path("template/volk.c"), "cc")]
    defaults = out / "defaults.c"
    defaults_src = (
        '#include "gamelib.h"\n'
        'const char rt_default_exefs[] = "/app0/exefs";\n'
        'const char rt_default_romfs[] = "/app0/romfs";\n'
        'const char rt_default_profile[] = "";\n'
        f"const char rt_port_version[] = {json.dumps(port_version())};\n"
    )
    if generated is None:
        # Weak so the game-free placeholder links alone while strong modules.o overrides it cleanly.
        defaults_src += "__attribute__((weak)) const RtGame *rt_game_builtin(void) { return 0; }\n"
    defaults_src += ext_table(ext or [])   # extensions linked in (--ext, runtime/core/ext)
    defaults_src += plugin_table(plugins or [])   # plugins linked in (--plugin; the table is there, empty, without)
    write_changed(defaults, defaults_src.encode())
    files.append((defaults, Path("defaults.c"), "cc"))
    # the menu texts (ui_text.c's text_<lang> arrays), generated as build.py does
    files += [(path, Path("i18n") / path.name, "cc") for path in sorted(catalog.generate(out / "i18n"))]
    if generated is not None:
        modules = out / "modules.c"
        if exefs is not None:
            write_changed(modules, module_glue(generated, exefs, False, PROFILE).encode())
        elif not modules.is_file():
            raise SystemExit(f"missing {modules}; pass --exefs to generate it")
        flags.append(f"-I{generated}")
        # Only modules.c needs the generated layout/patch metadata.
        invocation = shlex.join([str(sdk / "bin/prospero-clang"), "-std=gnu11", *flags]).replace("$", "$$")
        ninja += ["rule tables", f"  command = {invocation} -MMD -MF $out.d -c $in -o $out",
                  "  depfile = $out.d", "  deps = gcc", "  description = compile game tables"]
        files.append((modules, Path("modules.c"), "tables"))
        lift = "lift" + ("-pgo" if pgo_use is not None else "") + ("" if gen_opt == "O1" else f"-{gen_opt}")
        for name, _, _ in read_checked(generated, PROFILE):
            files += [(source, Path(lift) / name / source.name, "lift")
                      for source in sorted((generated / name).glob("*.c"))]
    if rt_gen:
        prt = PROFILE_RT_SRC / "lib/profile"
        if not (prt / "InstrProfiling.c").is_file():
            raise SystemExit(f"--pgo-gen-runtime: no compiler-rt profile source at {prt}; fetch it with\n"
                             "  mkdir -p build/pgo/src && cd build/pgo/src && curl -LO https://github.com/llvm/"
                             "llvm-project/releases/download/llvmorg-21.1.8/compiler-rt-21.1.8.src.tar.xz && tar -xf "
                             "compiler-rt-21.1.8.src.tar.xz compiler-rt-21.1.8.src/lib/profile "
                             "compiler-rt-21.1.8.src/include/profile")
        invocation = shlex.join([str(sdk / "bin/prospero-clang"), *common, "-O2", f"-I{PROFILE_RT_SRC / 'include'}",
                                 "-DCOMPILER_RT_HAS_ATOMICS=1"]).replace("$", "$$")
        ninja += ["rule prt", f"  command = {invocation} -MMD -MF $out.d -c $in -o $out",
                  "  depfile = $out.d", "  deps = gcc", "  description = compile $in"]
        files += [(prt / f"{name}.c", Path("compiler-rt") / f"{name}.c", "prt") for name in PROFILE_RT_FILES]
    # The template's pad poll reads through runtime/input/ps5_motion_pad.c's tap, which hands the motion thread the
    # gyro and accelerometer of every report (the template keeps buttons and sticks only). A second reader of its own
    # (scePadReadState) took the reports out of the game's queue: T-046, 09/12/2026.
    defines = {Path("template/platform.c"): "-DscePadRead=ps5_pad_read_tap"}
    # extensions (--ext): each folder's entry point renamed by its define (tools/build/ext_glue.py)
    for source, define in ext_sources(ext or []):
        relative = Path("ext") / define.rsplit("__", 1)[1] / source.name
        files.append((source, relative, "cxx" if source.suffix == ".cpp" else "cc"))
        defines[relative] = define
    objects = []
    for source, relative, rule in files:
        runtime_rule = rule in ("cc", "cxx")
        obj = out / ((Path(variant) / relative) if variant and runtime_rule else relative).with_suffix(".o")
        obj.parent.mkdir(parents=True, exist_ok=True)
        objects.append(obj)
        # a new profile in the same file rebuilds the code it is for: the profile is an input
        profile = pgo_use if rule == "lift" else rt_use if runtime_rule else None
        implicit = f" | {ninja_path(profile)}" if profile is not None else ""
        ninja.append(f"build {ninja_path(obj)}: {rule} {ninja_path(source)}{implicit}")
        if relative in defines:
            ninja.append(f"  extra = {defines[relative]}")
    # plugins (--plugin): each folder compiled as its own library would be and sealed into one object, so its names
    # never meet the runtime's (tools/build/plugin_glue.py). MKW_PS5_NATIVE tells a plugin it is on the console.
    tool = lambda name: str(sdk / "bin" / name) if (sdk / "bin" / name).is_file() else name  # noqa: E731
    plug_lines, plug_objs = plugin_ninja(
        plugins or [], out, tool("prospero-clang"), tool("prospero-clang++"),
        [*common, "-O2", "-DMKW_PS5_NATIVE"], tool("ld.lld"), tool("llvm-objcopy"), "ps5")  # fmt: skip
    ninja += plug_lines
    objects += [Path(obj) for obj in plug_objs]
    manifest = out / "build.ninja"
    write_changed(manifest, ("\n".join(ninja) + "\n").encode())
    log = out / "compile.log"
    with log.open("w") as stream:
        result = subprocess.run(["ninja", "-C", str(out), "-f", str(manifest), "-j", str(jobs), "-k", "0"],
                                env=env, stdout=stream, stderr=subprocess.STDOUT, check=False)
    print(f"Compile log: {log}", flush=True)
    if pgo_use is not None or rt_use is not None:
        pgo_report(log.read_text(errors="replace"))
    failed = {line.removeprefix("FAILED: ").strip() for line in log.read_text().splitlines()
              if line.startswith("FAILED: ")}
    available = [obj for obj in objects if obj.is_file() and str(obj) not in failed]
    if result.returncode:
        print(f"Compile incomplete. The import reports cover only {len(available)} of {len(objects)} objects.")
    return available, result.returncode == 0


def pgo_report(text: str) -> None:
    """Sums clang's per-file profile warnings: "of N functions, M have mismatched data" (the C of M functions is not
    what the profile was taken from: a generator or header change since) and "of N functions, M have no data" (not
    in the instrumented build). Ninja shows a file's warnings only when it compiles it: a no-op build reports nothing."""
    sums = {}
    for kind, pattern in (("mismatched (out of date)", r"of (\d+) functions?, (\d+) (?:has|have) mismatched data"),
                          ("without data (missing)", r"of (\d+) functions?, (\d+) (?:has|have) no data")):
        found = [(int(a), int(b)) for a, b in re.findall(pattern, text)]
        sums[kind] = (len(found), sum(b for _, b in found), sum(a for a, _ in found))
    other = sorted({m for m in re.findall(r"warning: (.*profile.*)", text) if "of " not in m})[:10]
    if not any(files for files, _, _ in sums.values()):
        print("PGO: clang reported no profile counts (no generated file was compiled this time, or every one matched)")
    for kind, (files, bad, total) in sums.items():
        if files:
            print(f"PGO: {kind}: {bad} of {total} functions in {files} files")
    for line in other:
        print(f"PGO: {line}")


def game_interface(sdk: Path, env: dict[str, str], runtime: Path) -> list[str]:
    """The runtime's global rt_* and fnprof_* functions (runtime/cpu/*.h: what the lifted code calls)."""
    out = subprocess.check_output([str(sdk / "bin/llvm-nm"), "--defined-only", "--extern-only", "--format=just-symbols",
                                   str(runtime)], env=env, text=True)
    return sorted({n for n in out.split() if n.startswith(("rt_", "fnprof_"))})


def import_inventory(sdk: Path, objects: list[Path], env: dict[str, str], out: Path, reachable: bool,
                     lto_args: list[str] | None = None) -> Path | None:
    if not objects:
        return None
    label = "loader" if reachable else "runtime"
    aggregate = out / f"{label}-inventory.o"
    log = out / f"{label}-link.log"
    report = out / f"{label}-imports.txt"
    # The loader object is what a game-free build (the placeholder, the PC builder's bundle) links: cut from main with
    # no game code, it would lose what only the game code calls, so that interface is kept by name: the runtime's rt_*
    # entry points and the function profiler's counter, each by name (lld's --undefined-glob makes no GC root) (rt_sj_owner, rt_spin_gate and rt_udf, new in upstream 0.1.13,
    # were cut and the builder's link failed, 17/11/2026). The whole runtime object instead keeps desktop-only code
    # whose SDL calls the PS5 has no library for.
    gc = ["--gc-sections", "-u", "main", "-u", "catchReturnFromMain",
          "-u__wrap_memcmp", "-u__wrap_ps5p_heap_map", "-u__wrap_ps5p_heap_unmap", "-u__wrap_create_mspace",   # the final link's wraps
          *(f"-u{name}" for name in game_interface(sdk, env, out / "runtime-inventory.o"))] if reachable else []
    result = subprocess.run([str(sdk / "bin/ld.lld"), "-r", *gc, *(lto_args or []), *map(str, objects), "-o", str(aggregate)],
                            env=env, text=True, capture_output=True, check=False)
    log.write_text(result.stdout + result.stderr)
    if result.returncode:
        report.unlink(missing_ok=True)
        print(f"{label} relocatable link failed. See {log}")
        return None
    output = subprocess.check_output([str(sdk / "bin/llvm-nm"), "--undefined-only", str(aggregate)],
                                     env=env, text=True)
    report.write_text(output)
    print(f"{label} imports from {len(objects)} input objects: {report}")
    return aggregate


def write_symbols(sdk: Path, env: dict[str, str], elf: Path, out: Path) -> None:
    """mkw.sym: the host functions of the unstripped image (link/link/llvm-pie.elf, the eboot's addresses from VA 0),
    "<hex address> <name>" per line, for the sampling profiler's names (runtime/core/diag/prof_posix.c). The eboot
    keeps no symbols. Lifted functions (f_<guest address>) are left out: the runtime names them from its own tables."""
    nm = sdk / "bin/llvm-nm"
    listing = subprocess.run([str(nm if nm.is_file() else "llvm-nm"), "--defined-only", "-n", str(elf)], env=env,
                             text=True, capture_output=True, check=False).stdout
    lines = []
    for line in listing.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[1] in "tTwW" and not parts[2].startswith("f_"):
            lines.append(f"{int(parts[0], 16):x} {parts[2]}")
    out.write_text("\n".join(lines) + "\n")
    print(f"{out}: {len(lines)} host functions")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--stack", type=Path, required=True, help="pinned PS5 build checkouts")
    parser.add_argument("--include", type=Path, action="append", default=[], help="additional portable dependency headers")
    parser.add_argument("--library", type=Path, action="append", default=[], help="native static dependency archive")
    parser.add_argument("--pdirect", type=Path, metavar="DIR",
                        help="a ProsperoDirect checkout, for MKW_GPU=pdirect (runtime/gfx/pdirect); its library for the PS5 goes to --library")
    parser.add_argument("--jobs", type=int, default=min(8, os.cpu_count() or 1))
    parser.add_argument("--inventory", action="store_true", help="compile and report unresolved imports without packaging")
    parser.add_argument("--generated", type=Path, help="completed ps5-high144 lift")
    parser.add_argument("--ext", type=Path, action="append", default=[], metavar="DIR",
                        help="link the extension in this folder in (docs/project/extensions.md); repeatable")
    parser.add_argument("--exefs", type=Path, help="local extracted ExeFS for the built-in module hashes")
    parser.add_argument("--spirv", type=Path, metavar="DIR",
                        help="the translator's SPIR-V folder (translate.py --out), packaged as spirv.nup")
    parser.add_argument("--plugin", type=Path, action="append", default=[], metavar="DIR",
                        help="link the plugin in this folder in (runtime/plugin, tools/plugin/README.md); repeatable")
    parser.add_argument("--gen-opt", choices=("O1", "O2"), default="O1",
                        help="optimization level of the generated C (default O1; O2 is meant for --pgo-use)")
    parser.add_argument("--gen-frame-pointers", action="store_true",
                        help="keep frame pointers in the generated C (profiling; default: omitted)")
    parser.add_argument("--pgo-use", type=Path, metavar="FILE",
                        help="profile for the generated C (.profdata from tools/build/build.py --pgo-gen runs)")
    parser.add_argument("--pgo-gen-runtime", action="store_true",
                        help="instrument the runtime (not the generated C) for a profile taken on the console")
    parser.add_argument("--pgo-use-runtime", metavar="FILE|none",
                        help="profile for the runtime (.profdata merged from --pgo-gen-runtime runs; default "
                             f"{RT_PROFILE.relative_to(ROOT)} when it exists, 'none' for no profile)")
    parser.add_argument("--lto", choices=("off", "thin"), default="thin",
                        help="ThinLTO for the runtime, compiled in the relocatable links (default thin)")
    args = parser.parse_args()
    if args.pgo_gen_runtime and args.pgo_use_runtime not in (None, "none"):
        parser.error("--pgo-gen-runtime and --pgo-use-runtime exclude each other")
    # The console runtime profile by default (docs/ps5/ps5.md, "Runtime PGO"): 1% low +1.5 fps with ThinLTO, worst
    # frame -15 ms (1.8.0 GP, 3 alternating rounds, 30/11/2026). An instrumented build takes none.
    if args.pgo_use_runtime == "none" or args.pgo_gen_runtime:
        rt_use = None
    elif args.pgo_use_runtime:
        rt_use = Path(args.pgo_use_runtime).resolve()
        if not rt_use.is_file():
            parser.error(f"--pgo-use-runtime: {rt_use} is not a file")
    else:
        rt_use = RT_PROFILE if RT_PROFILE.is_file() else None
    print(f"build_game: runtime {'PGO with ' + str(rt_use) if rt_use else 'without a profile'}, "
          f"LTO {args.lto}", flush=True)
    if not args.inventory and args.generated is None:
        parser.error("use --inventory or specify --generated (with --exefs on first build)")
    if args.jobs < 1:
        parser.error("--jobs must be at least 1")
    generated = args.generated.resolve() if args.generated else None
    pgo_use = args.pgo_use.resolve() if args.pgo_use else None
    if pgo_use is not None and not pgo_use.is_file():
        parser.error(f"--pgo-use: {pgo_use} is not a file")
    exefs = args.exefs.resolve() if args.exefs else None
    spirv = args.spirv.resolve() if args.spirv else None
    if spirv is not None and not spirv.is_dir():
        parser.error(f"--spirv: {spirv} is not a folder")
    includes = [path.resolve() for path in args.include]
    if args.pdirect:
        if not (args.pdirect / "include/pdirect/nvn2.h").is_file():
            parser.error(f"--pdirect: no include/pdirect/nvn2.h in {args.pdirect}")
        includes.append(args.pdirect.resolve() / "include")
    libraries = [path.resolve() for path in args.library]
    stack = args.stack.resolve()
    template, vulkan, mesa, sdk_fork = (stack / name for name in
                                       ("PS5_VulkanTemplate", "PS5_Vulkan", "PS5_Mesa", "PS5_PayloadSDK"))
    for checkout, revision in ((template, TEMPLATE), (template / "external/glm", GLM), (vulkan, VULKAN),
                               (mesa, MESA), (sdk_fork, APP_SDK)):
        require_checkout(checkout, revision)
    WORK.mkdir(parents=True, exist_ok=True)
    title = WORK / "title"
    title_setup(template, title)
    for checkout in (vulkan, mesa, sdk_fork):
        link = WORK / checkout.name
        if link.is_symlink() and link.resolve() != checkout:
            link.unlink()
        if not link.exists():
            link.symlink_to(checkout, target_is_directory=True)
    env = dict(os.environ, PS5_PAYLOAD_SDK_FORK=str(sdk_fork))
    llvm_config = shutil.which("llvm-config-22")
    if llvm_config:
        env.setdefault("LLVM_CONFIG", llvm_config)
    clang22 = shutil.which("clang-22")
    if clang22:
        env.setdefault("PS5_CLANG", clang22)
    sdk = Path(subprocess.check_output(["bash", str(title / "ps5/tools/setup-sdk.sh")], env=env, text=True).strip())
    with output_lock(generated) if generated else nullcontext():
        objects, complete = compile_objects(sdk, template, includes, env, args.jobs, generated, exefs, pgo_use,
                                            args.gen_opt, args.gen_frame_pointers,
                                            [path.resolve() for path in args.ext],
                                            [path.resolve() for path in args.plugin],
                                            args.pgo_gen_runtime, rt_use, args.lto == "thin", args.pdirect is not None)
    out = WORK / ("game-objects" if generated else "inventory-objects")
    lto_args = None
    if args.lto == "thin":   # the code generation of both relocatable links: emulated TLS as prospero-lld's link
        (WORK / "lto-cache").mkdir(exist_ok=True)
        lto_args = ["-mllvm", "-emulated-tls", f"--thinlto-jobs={args.jobs}",
                    f"--thinlto-cache-dir={WORK / 'lto-cache'}"]
    aggregate = import_inventory(sdk, objects, env, out, reachable=False, lto_args=lto_args)
    loader = import_inventory(sdk, objects, env, out, reachable=True, lto_args=lto_args)
    # How the runtime in these objects was compiled, for release_ps5.py (the builders link loader-inventory.o)
    write_changed(out / RT_BUILD_JSON, (json.dumps({
        "pgo": "gen" if args.pgo_gen_runtime else "use" if rt_use else "none",
        "profile_sha256": hashlib.sha256(rt_use.read_bytes()).hexdigest() if rt_use else None,
        "lto": args.lto,
    }, indent=2) + "\n").encode())
    if args.inventory or not complete:
        return 0 if complete and aggregate and loader else 1
    if not loader:
        return 1
    archive, _ = require_radv(vulkan)
    env["RADV_ARCHIVE"] = str(archive)
    link = WORK / "link"
    link.mkdir(exist_ok=True)
    (link / "samples.txt").write_text("\n")
    log = link / "title-link.log"
    with log.open("w") as stream:
        result = subprocess.run(["bash", str(title / "ps5/tools/link-title.sh"), str(link), str(vulkan), str(sdk),
                                 str(loader), *map(str, libraries),
                                 "--wrap=memcmp", "--wrap=ps5p_heap_map", "--wrap=ps5p_heap_unmap",
                                 "--wrap=create_mspace"], env=env, stdout=stream,
                                stderr=subprocess.STDOUT, check=False)
    print(f"Title link log: {log}")
    if result.returncode:
        return 1
    package = title / "dist" / TITLE_ID
    write_changed(package / "pitstop-game.id", (game_id(PROFILE) + "\n").encode())
    write_changed(package / "pitstop-runtime.json", (json.dumps({
        "title_id": TITLE_ID, "port_version": port_version(), "rt_game_id": game_id(PROFILE), "profile": PROFILE,
    }, indent=2) + "\n").encode())
    write_symbols(sdk, env, link / "link/llvm-pie.elf", package / "mkw.sym")
    for seq_nodes in ROOT.glob("build/seq_nodes*.tsv"):   # each version's (1.0.0: seq_nodes.tsv, 1.8.0: -180)
        shutil.copy2(seq_nodes, package / seq_nodes.name)
    if exefs is not None:
        destination = package / "exefs"
        destination.mkdir(exist_ok=True)
        for source in sorted(exefs.iterdir()):
            if source.is_file() and not source.name.startswith("."):
                shutil.copy2(source, destination / source.name)
    package_shaders(package, spirv)
    print(package)
    return 0


# The PC setup's shader files, which the PS5 title must not get: with spirv/shaders.pack the boot loads every program
# and keeps it, and pipeline-pairs.bin builds every pair the programs can form. On the console that took the runtime's
# C heap from 688 to 3030 MiB and the 1.9.0 Knockout Tour ran out of memory in its first race; with spirv.nup but the
# pairs file it finished at 1741 MiB with 687 out-of-memory reliefs (T-037, 08/12/2026). The title boots from
# pipeline-keys.bin, which it writes itself as it draws: the console keeps that file across builds, and its records
# name shaders by program key, so they carry over a game update (1.8.0's file on 1.9.0: 3594 of 3595 built).
PC_ONLY = ("spirv", "pipeline-pairs.bin")


def package_shaders(package: Path, spirv: Path | None) -> None:
    """spirv.nup from the translator's folder (its .spv and .res.json, as prepare_ps5.py's), written again only when
    those files changed; the PC-only files out of the package."""
    for name in PC_ONLY:
        path = package / name
        if path.is_dir() and not path.is_symlink():
            shutil.rmtree(path)
        elif path.exists() or path.is_symlink():
            path.unlink()
        else:
            continue
        print(f"build_game: removed {name} from the package (PC setup only)")
    if spirv is None:
        return
    keep = lambda name: name.endswith((".spv", ".res.json"))  # noqa: E731
    key = hashlib.sha256(str(spirv).encode())
    for entry in sorted(os.scandir(spirv), key=lambda e: e.name):
        if entry.is_file() and keep(entry.name):
            st = entry.stat()
            key.update(f"{entry.name}\0{st.st_size}\0{st.st_mtime_ns}\n".encode())
    out, stamp = package / "spirv.nup", WORK / "spirv-nup.key"
    if out.is_file() and stamp.is_file() and stamp.read_text().strip() == key.hexdigest():
        return
    part = out.with_name(out.name + ".part")
    n = write_nup(spirv, part, keep=keep)
    part.replace(out)
    stamp.write_text(key.hexdigest() + "\n")
    print(f"build_game: {n} files in spirv.nup ({out.stat().st_size / 2**20:.0f} MiB)")


if __name__ == "__main__":
    raise SystemExit(main())
