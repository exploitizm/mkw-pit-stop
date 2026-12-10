#!/usr/bin/env python3
"""Qualify and stage a PS5 release: offline checks, console backup, clean-console Knockout Tour benches per game
version, the 2 % regression gate, the console put back as it was, and the game-free release packed and summarised.

Why: each release so far was qualified by hand (ps5-0.2.0 to 0.4.3): which game versions ran, on what was left on the
console, against which numbers, changed from one release to the next, and the console's saves and mods were at risk
every time a run cleaned it (22/11/2026: a cleanup over FTP deleted the console's game dump). This drives
docs/ps5/release-plan.md end to end and stops only where a person has to say yes: before it touches the console
(--yes-console) and before anything is published (it has no tag, push or upload command at all: the summary it
writes, build/release/ps5/RELEASE_SUMMARY_<version>.md, ends with that stop).

Scope follows the release's SemVer: X.Y.0 (major or minor) benches every supported game version (recomp/versions.py:
1.0.0, 1.8.0, 1.9.0), X.Y.Z with Z > 0 (patch) only the newest; --versions overrides. Stages (--stage, default all):
  preflight  clean git tree, cfg_rows.py, docs/check.py, ruff, pytest, build/pgo/rt.profdata and a runtime object
             built with PGO + ThinLTO, each game dump present and of the version it is given for
  backup     profile/, backups/, mods/ and mkw.ini of the console's title folder into
             build/release-backups/<version>-<time>/ with backup.sha256.json, checked before anything is removed
  bench      per game version: kill the title, remove the title folder's files one by one (never updates/, game/,
             sce_sys/ or anything outside /data/homebrew/PPSA99193), build it fresh with prepare_ps5.py (gen.py,
             eboot.bin + mkw.sym with the PGO + ThinLTO runtime, spirv.nup), send it over FTP with the benchmark
             mkw.ini (60 fps, frame generation off, 1080p), a cold boot (a 1-rally Knockout Tour that also warms the
             caches), then the measured 2-rally Knockout Tour (bench.py run_once); logs and results in
             build/release-bench/<version>/<game version>/, gated against docs/ps5/release-baselines.json
  restore    the daily-driver version deployed (built again only when it was not the last benched) and the backed-up
             files uploaded and read back against their SHA-256
  package    release_ps5.py --target all --with-toolchain --include-radv, then SHA256SUMS, contentVersion and the
             no-game check verified, and the release summary written
Every stage records what it did in build/release-bench/<version>/state.json, so a stopped run picks up where it was
(a benched version is not benched again without --rebench). A failed gate still restores the console, then stops
before package. --update-baselines (alone, after the user approved the release) writes the run's numbers into
docs/ps5/release-baselines.json.

Usage:
  uv run tools/ps5/release_verify.py --version 0.5.0 --dry-run                       # the plan, touches nothing
  uv run tools/ps5/release_verify.py --version 0.5.0 --stage preflight
  uv run tools/ps5/release_verify.py --version 0.5.0 --host PS5_IP --yes-console     # everything, stops before publish
  uv run tools/ps5/release_verify.py --version 0.5.0 --update-baselines              # after the user's approval
Dumps: --dump-100/--dump-180/--dump-190 PATH, else MKW_DUMP_100/180/190, else build/game100, build/game180, build/game190.
"""

from __future__ import annotations

import argparse
import datetime
import ftplib
import hashlib
import json
import os
import posixpath
import re
import shutil
import subprocess
import sys
import time
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[1]
for _p in (HERE, ROOT / "tools/build", ROOT / "tools/prepare", ROOT / "recomp"):
    if str(_p) not in sys.path:
        sys.path.insert(0, str(_p))

from versions import VERSIONS  # noqa: E402

TITLE_ID = "PPSA99193"
TITLE_DIR = f"/data/homebrew/{TITLE_ID}"  # the only folder this script ever removes anything from
BASELINES = ROOT / "docs/ps5/release-baselines.json"
BENCH_OUT = ROOT / "build/release-bench"
BACKUP_OUT = ROOT / "build/release-backups"
WORK_OUT = ROOT / "build/release-work"
RELEASE_OUT = ROOT / "build/release/ps5"
GAME_WORK = ROOT / "build/ps5-game"  # build_game.py --inventory's runtime object, the bundle prepare_ps5.py links
PGO_PROFILE = ROOT / "build/pgo/rt.profdata"
MANIFEST = "backup.sha256.json"

SUPPORTED = [v.name for v in sorted(VERSIONS, key=lambda v: v.number)]  # oldest first: 1.0.0, 1.8.0, 1.9.0
LATEST = SUPPORTED[-1]
STAGES = ("preflight", "backup", "bench", "restore", "package")

# What a backup takes from the title folder (the player's), and what a clean never removes: a game copy kept on the
# console (updates/, game/ and the file pointing at them) and sce_sys/ (the registered title's own files).
BACKUP_ITEMS = ("profile", "backups", "mods", "mkw.ini")
PROTECTED = ("updates/", "game/", "sce_sys/", "pitstop-game-dirs.txt")
# Folders the game itself made: FTP may not remove what is in them (owned by the title's uid, 22/11/2026); a file left
# there is reported, not fatal. A cache or build file that stays is fatal: the bench would not start clean. cache/
# holds the fixed-resolution RomFS files the game writes per game version (general_format.Product_<ver>), and
# profile.<tag>/ are profile folders set aside by earlier test runs: both refused FTP removal on the first real run
# (ps5-0.5.0, 09/12/2026).
GAME_OWNED = ("profile/", "backups/", "mods/", "logs/", "cap/", "cache/", "profile.")

# The benchmark: what the console runs (the PS5 profile's 60 fps, no frame generation) at a fixed 1080p.
BENCH_INI = (
    "# tools/ps5/release_verify.py: release benchmark settings (the console's defaults at a fixed 1080p)\n"
    "FPS = 60\nFRAMEGEN = off\nRESOLUTION = 1080\n"
)
COLD_SETS = ["BENCH_RALLIES=1", "BENCH_MAX=1800"]
KO_SETS = ["BENCH_RALLIES=2", "BENCH_MAX=3600"]
KO_TIMEOUT = 3600 + 600
KO_STALL = 180

# The gate: within 2 % of the last release's numbers for these (higher is better), and the hard stability limits.
TOLERANCE = 0.02
GATE_METRICS = ("avg_fps", "low_1pct_fps", "low_01pct_fps", "free_min_mib", "largest_min_mib")
SPEED_MIN = 0.98
HARD_ZERO = ("crashes", "fatals", "oom_reliefs", "frames_over_500ms")
REPORT_METRICS = GATE_METRICS + (
    "frames_over_33ms", "frames_over_50ms", "frames_over_500ms", "worst_frame_ms", "game_speed_min",
    "oom_reliefs", "crashes",
)  # fmt: skip


class ReleaseError(Exception):
    """A stop: the message says what failed and what to do."""


# ---- version scope
def parse_semver(version: str) -> tuple[int, int, int]:
    m = re.fullmatch(r"(\d+)\.(\d+)\.(\d+)", version)
    if not m:
        raise ReleaseError(f"release version must be MAJOR.MINOR.PATCH, not {version!r}")
    return int(m[1]), int(m[2]), int(m[3])


def release_kind(version: str) -> str:
    major, minor, patch = parse_semver(version)
    return "patch" if patch else "minor" if minor else "major"


def select_versions(version: str, override: str | None = None) -> list[str]:
    """The game versions to bench: all supported for a major or minor release, the newest for a patch, or the override
    (any order and duplicates folded, kept in SUPPORTED's order)."""
    if override:
        asked = [v.strip() for v in override.split(",") if v.strip()]
        unknown = [v for v in asked if v not in SUPPORTED]
        if unknown or not asked:
            raise ReleaseError(f"--versions: {', '.join(unknown) or 'empty'} not in {', '.join(SUPPORTED)}")
        return [v for v in SUPPORTED if v in asked]
    parse_semver(version)
    return [LATEST] if release_kind(version) == "patch" else list(SUPPORTED)


def short(game_version: str) -> str:
    return game_version.replace(".", "")


def seq_table(game_version: str) -> Path | None:
    """build/seq_nodes-<nnn>.tsv (1.0.0 also build/seq_nodes.tsv): the phase table MKW_BENCH drives the menus by
    (seqwatch.c). prepare_ps5 copies build/seq_nodes*.tsv into a source checkout's stage; without it the bench sits
    in the menus until its timeout (ps5-0.5.0: 1.0.0 twice, 70 min each)."""
    names = [f"seq_nodes-{short(game_version)}.tsv"] + (["seq_nodes.tsv"] if game_version == "1.0.0" else [])
    return next((ROOT / "build" / n for n in names if (ROOT / "build" / n).is_file()), None)


def resolve_dumps(versions: list[str], given: dict[str, Path | None]) -> dict[str, Path]:
    """Each version's dump: the flag, else MKW_DUMP_<nnn>, else build/game<nnn> (paths stay out of git)."""
    out = {}
    for gv in versions:
        path = given.get(gv) or os.environ.get(f"MKW_DUMP_{short(gv)}") or ROOT / f"build/game{short(gv)}"
        out[gv] = Path(path)
    return out


def check_dump(path: Path, game_version: str) -> str:
    """'' when path is a dump the builder takes as game_version, else why not (ps5_prepare_common.check is what
    prepare_ps5.py runs: a folder holding several versions builds the newest, so it must be the one asked for)."""
    if not path.exists():
        return f"{game_version}: no dump at {path}"
    from machine import Failed  # noqa: PLC0415  (tools/prepare; heavy, only for this check)
    from ps5_prepare_common import check  # noqa: PLC0415

    try:
        _, _, v = check(path)
    except Failed as e:
        return f"{game_version}: {path}: {e}"
    if v.name != game_version:
        return f"{game_version}: {path} builds {v.name} (point at the folder holding that version's exefs/)"
    return ""


# ---- the regression gate
def evaluate_gate(metrics: dict, baseline: dict | None) -> dict:
    """PASS, NEW_BASELINE (no earlier numbers for this version: these become them) or FAIL, with every check.

    Hard limits hold with or without a baseline; a metric that is missing fails a hard limit (not measured is not
    zero). Each GATE_METRICS value must be at least 98 % of the baseline's."""
    checks, failures = [], []

    def add(metric: str, ok: bool, value, limit, delta=None, note: str = "") -> None:
        checks.append({"metric": metric, "value": value, "limit": limit, "delta_pct": delta, "ok": ok, "note": note})
        if not ok:
            failures.append(f"{metric}={value} ({note or f'limit {limit}'})")

    for m in HARD_ZERO:
        v = metrics.get(m)
        if m == "fatals" and v is None:
            continue  # older logs: crashes covers them
        add(m, v == 0, v, 0, note="" if v is not None else "not measured")
    sp = metrics.get("game_speed_min")
    add(
        "game_speed_min",
        sp is not None and sp >= SPEED_MIN,
        sp,
        SPEED_MIN,
        note="" if sp is not None else "not measured",
    )
    if metrics.get("cold_boot_ok") is False:
        add("cold_boot_ok", False, False, True, note="the cold boot did not reach its result")
    for m in GATE_METRICS:
        v = metrics.get(m)
        base = (baseline or {}).get(m)
        if base is None or not baseline:
            add(m, v is not None, v, None, note="" if v is not None else "not measured")
            continue
        if v is None:
            add(m, False, v, base, note="not measured")
            continue
        delta = (v - base) / base * 100 if base else 0.0
        floor = base * (1 - TOLERANCE)
        add(
            m,
            v >= floor - 1e-9,
            v,
            round(floor, 3),
            round(delta, 2),
            note="" if v >= floor - 1e-9 else f"{delta:+.2f}% vs {base}, more than {TOLERANCE:.0%} under",
        )
    status = "FAIL" if failures else "NEW_BASELINE" if not baseline else "PASS"
    return {"status": status, "checks": checks, "failures": failures}


def gate_ok(gate: dict) -> bool:
    return gate.get("status") in ("PASS", "NEW_BASELINE", "ACCEPTED")


def accept_checks(gate: dict, accepted: dict[str, str]) -> dict:
    """The gate with the user's accepted baseline checks ({metric: reason}) passed and noted: ACCEPTED when nothing
    else fails. Only a baseline comparison (GATE_METRICS) can be accepted, never a hard limit (crash, OOM ...)."""
    if not accepted:
        return gate
    out = json.loads(json.dumps(gate))
    for c in out["checks"]:
        if not c["ok"] and c["metric"] in accepted:
            c["ok"], c["note"] = True, f"accepted by the user: {accepted[c['metric']]}"
    out["failures"] = [f for f in out["failures"] if f.split("=", 1)[0] not in accepted]
    if gate["status"] == "FAIL" and not out["failures"]:
        out["status"] = "ACCEPTED"
    return out


# ---- the bench log
RESULT = re.compile(r"bench: result (.*)")
MEMRESULT = re.compile(r"bench: memresult (.*)")
OVER = re.compile(r"bench: frames over 33\.3 ms (\d+), over 50 ms (\d+)")
SPEED = re.compile(r"game: speed ([\d.]+)x")
SLOW = re.compile(r"perf: slow frame \d+: ([\d.]+) ms")
WINDOW = "bench: window starts"


def _kv(line: str) -> dict[str, str]:
    return dict(kv.split("=", 1) for kv in line.split() if "=" in kv)


def parse_bench_log(text: str, ended: str | None = None) -> dict:
    """The gate's metrics from one MKW_BENCH=ko run's mkw.log (bench.c's result lines, bench_mem.c's memresult,
    game.c's speed windows inside the bench window). ended is bench.py's reason the run stopped, when known."""
    metrics: dict = {}
    res = mem = None
    for m in RESULT.finditer(text):
        res = _kv(m.group(1))
    for m in MEMRESULT.finditer(text):
        mem = _kv(m.group(1))
    if res:
        metrics["avg_fps"] = float(res.get("fps", 0)) or None
        metrics["low_1pct_fps"] = float(res["low1"]) if "low1" in res else None
        metrics["low_01pct_fps"] = float(res["low01"]) if "low01" in res else None
        metrics["worst_frame_ms"] = float(res["worst_ms"]) if "worst_ms" in res else None
    over = OVER.findall(text)
    if over:
        metrics["frames_over_33ms"], metrics["frames_over_50ms"] = int(over[-1][0]), int(over[-1][1])
    if mem:
        for key, name in (("free_min", "free_min_mib"), ("largest_min", "largest_min_mib")):
            if key in mem:
                metrics[name] = float(mem[key])
        if "relieves" in mem:
            metrics["oom_reliefs"] = int(mem["relieves"])
    start = text.find(WINDOW)
    end = text.rfind("bench: result")
    window = text[start if start >= 0 else 0 : end if end >= 0 else len(text)]
    # Racing only (race_scene.c's "race: in a race" / "out of the race"): MKW_DYN_FPS (on in the PS5 profile) holds a
    # race at 1.00x but allows at most 2 steps a frame outside one and leaves movies to the game, so a rally's opening
    # read 0.85-0.94x in ps5-0.5.0's benches while every race window was 0.99-1.00x.
    # The whole log is walked: the first race begins just before the window opens.
    speeds, racing, inside = [], False, start < 0
    for line in text.splitlines():
        if WINDOW in line:
            inside = True
        elif "bench: result" in line:
            break
        elif "race: in a race" in line:
            racing = True
        elif "race: out of the race" in line:
            racing = False
        elif inside and racing and (m := SPEED.search(line)):
            speeds.append(float(m.group(1)))
    metrics["game_speed_min"] = min(speeds) if speeds else None
    slow = sum(1 for s in SLOW.findall(window) if float(s) > 500)
    worst = metrics.get("worst_frame_ms")
    metrics["frames_over_500ms"] = max(slow, 1 if worst and worst > 500 else 0) if res else None
    metrics["fatals"] = sum(1 for line in text.splitlines() if "FATAL" in line)
    metrics["crashes"] = 0 if res and ended in (None, "result") else 1
    return metrics


# ---- console safety
def assert_title_dir(path: str) -> str:
    """path, when it is exactly the title folder; otherwise refuse (no parent, no sibling, no '..', no trailing '/')."""
    if path != TITLE_DIR or posixpath.normpath(path) != TITLE_DIR:
        raise ReleaseError(f"refusing to clean {path!r}: only {TITLE_DIR} is ever cleaned")
    return path


def plan_clean(files: list[str]) -> tuple[list[str], list[str]]:
    """(remove, keep) of the title folder's files (relative paths): everything but PROTECTED, deepest first."""
    remove, keep = [], []
    for rel in files:
        if rel.startswith(("/", "../")) or "/../" in f"/{rel}/" or rel in (".", ".."):
            raise ReleaseError(f"refusing a listed path outside the title folder: {rel!r}")
        (keep if rel.startswith(PROTECTED) or rel in PROTECTED else remove).append(rel)
    remove.sort(key=lambda r: (-r.count("/"), r))
    return remove, keep


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def write_manifest(backup: Path, files: dict[str, int]) -> dict:
    """backup.sha256.json for the files fetched into backup (rel -> the console's size)."""
    entries = {}
    for rel, remote_size in sorted(files.items()):
        local = backup / "files" / rel
        size = local.stat().st_size
        if size != remote_size:
            raise ReleaseError(f"backup of {rel}: {size} bytes here, {remote_size} on the console")
        entries[rel] = {"size": size, "sha256": sha256_file(local)}
    manifest = {"title_dir": TITLE_DIR, "created": time.strftime("%Y-%m-%dT%H:%M:%S"), "files": entries}
    (backup / MANIFEST).write_text(json.dumps(manifest, indent=1) + "\n", encoding="utf-8")
    return manifest


def verify_backup(backup: Path | None) -> list[str]:
    """Every problem with a backup ([] when each file in its manifest is there with its size and SHA-256)."""
    if not backup or not (backup / MANIFEST).is_file():
        return [f"no backup manifest {backup / MANIFEST if backup else MANIFEST}"]
    try:
        manifest = json.loads((backup / MANIFEST).read_text(encoding="utf-8"))
        entries = manifest["files"]
    except (OSError, ValueError, KeyError) as e:
        return [f"unreadable backup manifest: {e}"]
    errors = []
    for rel, want in entries.items():
        local = backup / "files" / rel
        if not local.is_file():
            errors.append(f"{rel}: missing")
        elif local.stat().st_size != want["size"] or sha256_file(local) != want["sha256"]:
            errors.append(f"{rel}: SHA-256 mismatch")
    return errors


def require_backup(backup: Path | None) -> None:
    errors = verify_backup(backup)
    if errors:
        raise ReleaseError("refusing to clean the console without a verified backup: " + "; ".join(errors[:5]))


# ---- baselines
def load_baselines(path: Path = BASELINES) -> dict:
    return json.loads(path.read_text(encoding="utf-8"))


def validate_baselines(data: dict) -> list[str]:
    errors = []
    if data.get("schema") != 1:
        errors.append("schema must be 1")
    versions = data.get("versions")
    if not isinstance(versions, dict):
        return errors + ["versions must be an object"]
    for gv in SUPPORTED:
        if gv not in versions:
            errors.append(f"versions.{gv} missing (null until its first release run)")
    for gv, entry in versions.items():
        if gv not in SUPPORTED:
            errors.append(f"versions.{gv}: not a supported game version")
        if entry is None:
            continue
        if not isinstance(entry, dict):
            errors.append(f"versions.{gv}: must be null or an object")
            continue
        for key in ("release", "date"):
            if not isinstance(entry.get(key), str):
                errors.append(f"versions.{gv}.{key}: string required")
        for key in GATE_METRICS + ("oom_reliefs", "crashes"):
            if not isinstance(entry.get(key), (int, float)) or isinstance(entry.get(key), bool):
                errors.append(f"versions.{gv}.{key}: number required")
        for key, value in entry.items():
            if key not in ("release", "date") and not isinstance(value, (int, float, type(None))):
                errors.append(f"versions.{gv}.{key}: only numbers (benchmark metrics) belong here")
    return errors


def baselines_with(data: dict, version: str, results: dict, date: str) -> dict:
    """data with each benched version's numbers as its new baseline (every result must have passed its gate)."""
    failed = [gv for gv, r in results.items() if not gate_ok(r.get("gate", {}))]
    if failed or not results:
        raise ReleaseError(f"no baselines written: {', '.join(failed) or 'no results'} did not pass the gate")
    out = json.loads(json.dumps(data))
    for gv, r in results.items():
        entry = {"release": f"ps5-{version}", "date": date}
        entry.update({k: r["metrics"].get(k) for k in REPORT_METRICS if r["metrics"].get(k) is not None})
        out["versions"][gv] = entry
    errors = validate_baselines(out)
    if errors:
        raise ReleaseError("new baselines invalid: " + "; ".join(errors))
    return out


# ---- the summary
def _fmt(v) -> str:
    return "-" if v is None else f"{v:.1f}" if isinstance(v, float) else str(v)


def scorecard(results: dict, baselines: dict) -> str:
    rows = ["| Game | Gate | " + " | ".join(REPORT_METRICS) + " |", "|---|---|" + "---|" * len(REPORT_METRICS)]
    for gv, r in results.items():
        base = baselines.get("versions", {}).get(gv) or {}
        cells = []
        for m in REPORT_METRICS:
            v, b = r["metrics"].get(m), base.get(m)
            delta = (
                f" ({(v - b) / b * 100:+.1f}%)"
                if isinstance(v, (int, float)) and isinstance(b, (int, float)) and b
                else ""
            )
            cells.append(_fmt(v) + delta)
        rows.append(f"| {gv} | {r['gate']['status']} | " + " | ".join(cells) + " |")
    return "\n".join(rows)


def write_summary(
    version: str,
    commit: str,
    results: dict,
    baselines: dict,
    artifacts: list[Path],
    sums: str,
    content_ver: str,
    restore: dict | None,
    out: Path,
) -> Path:
    """build/release/ps5/RELEASE_SUMMARY_<version>.md: everything the user reads before saying yes or no."""
    kind = release_kind(version)
    placeholder = next((a for a in artifacts if a.name.endswith(f"-placeholder-{TITLE_ID}.zip")), None)
    sha = {line.split()[1]: line.split()[0] for line in sums.splitlines() if len(line.split()) == 2}
    lines = [
        f"# Release readiness: ps5-{version} ({kind})",
        "",
        f"- Commit: `{commit}`",
        f"- Game versions benched: {', '.join(results) or 'none'}",
        f"- contentVersion: `{content_ver}`",
        f"- Gate: {'PASS' if results and all(gate_ok(r['gate']) for r in results.values()) else 'FAIL'}",
        f"- Console restored: {restore.get('daily_driver') + ', ' + str(restore.get('files')) + ' files sha256-verified' if restore else 'not yet'}",
        "",
        "## Scorecard (2-rally Knockout Tour, warm cache; delta vs docs/ps5/release-baselines.json)",
        "",
        scorecard(results, baselines),
        "",
    ]
    accepted = [(gv, m, why) for gv, r in results.items() for m, why in r.get("accepted", {}).items()]
    if accepted:
        lines += ["Checks the user accepted (--accept):", ""]
        lines += [f"- {gv} `{m}`: {why}" for gv, m, why in accepted] + [""]
    lines += [
        "## Staged artifacts",
        "",
        "| File | MiB | SHA-256 |",
        "|---|---|---|",
    ]
    for a in artifacts:
        size = f"{a.stat().st_size / 2**20:.1f}" if a.is_file() else "-"
        lines.append(f"| `{a.name}` | {size} | `{sha.get(a.name, '-')}` |")
    lines += ["", "```", sums.rstrip(), "```", "", "## Draft GitHub release notes", ""]
    notes = RELEASE_OUT / f"notes-ps5-{version}.md"
    lines += [
        f"Notes made by release_ps5.py: `{notes.relative_to(ROOT) if notes.is_relative_to(ROOT) else notes}`. "
        "Add this scorecard under a Performance heading.",
        "",
    ]
    lines += [
        "## ProsperoStore entry",
        "",
        "```json",
        json.dumps(
            {
                "version": version,
                "contentVersion": content_ver,
                "asset": placeholder.name if placeholder else None,
                "sha256": sha.get(placeholder.name) if placeholder else None,
                "changelog": f"CHANGELOG.md section ps5-{version}",
            },
            indent=1,
        ),
        "```",
        "",
    ]
    lines += [
        "## STOP: final approval",
        "",
        "Nothing is tagged, pushed, released or sent to ProsperoStore. Ask the user for an explicit go before "
        "`git tag`, `gh release create` or the ProsperoStore catalog update; after it, record the numbers with "
        f"`uv run tools/ps5/release_verify.py --version {version} --update-baselines`.",
        "",
    ]
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text("\n".join(lines), encoding="utf-8")
    return out


# ---- state
class State:
    """build/release-bench/<version>/state.json: what each stage finished, for a run that stops and starts again."""

    def __init__(self, version: str, root: Path = BENCH_OUT) -> None:
        self.path = root / version / "state.json"
        self.data = json.loads(self.path.read_text(encoding="utf-8")) if self.path.is_file() else {"version": version}

    def save(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text(json.dumps(self.data, indent=1) + "\n", encoding="utf-8")

    @property
    def results(self) -> dict:
        return self.data.setdefault("results", {})


# ---- runner
class Runner:
    def __init__(self, args: argparse.Namespace) -> None:
        self.a = args
        self.version = args.version
        self.versions = select_versions(args.version, args.versions)
        given = {"1.0.0": args.dump_100, "1.8.0": args.dump_180, "1.9.0": args.dump_190}
        self.dumps = resolve_dumps(sorted(set(self.versions) | {args.daily_driver}), given)
        self.state = State(self.version)
        self.dry = args.dry_run

    def say(self, text: str) -> None:
        print(f"release_verify: {text}", flush=True)

    def run(self, cmd: list[str], check: bool = True) -> int:
        self.say("$ " + " ".join(str(c) for c in cmd))
        if self.dry:
            return 0
        rc = subprocess.run(cmd, cwd=ROOT).returncode
        if check and rc:
            raise ReleaseError(f"failed ({rc}): {' '.join(str(c) for c in cmd)}")
        return rc

    def need_console(self) -> str:
        if not self.a.host:
            if self.dry:
                return "<PS5_IP>"
            raise ReleaseError("--host PS5_IP is needed for the console stages")
        if not self.a.yes_console and not self.dry:
            raise ReleaseError("refusing to touch the console without --yes-console (ask the user first)")
        return self.a.host

    # preflight
    def preflight(self) -> None:
        self.say(
            f"preflight: ps5-{self.version} ({release_kind(self.version)}), game versions {', '.join(self.versions)}"
        )
        if not self.dry:
            dirty = subprocess.run(["git", "status", "--porcelain"], cwd=ROOT, capture_output=True, text=True).stdout
            if dirty.strip():
                raise ReleaseError("git tree not clean:\n" + dirty)
        uv = ["uv", "run"]
        self.run(uv + ["tools/git/cfg_rows.py"])
        self.run(uv + ["tools/docs/check.py"])
        self.run(uv + ["ruff", "check", "tools", "sm86"])
        self.run(uv + ["ruff", "format", "--check", "tools/ps5/release_verify.py", "tests/ps5/test_release_verify.py"])
        self.run(uv + ["pytest", "tests/ps5" if self.a.pytest == "ps5" else "tests", "-q"])
        problems = validate_baselines(load_baselines())
        rt_json = GAME_WORK / "inventory-objects/runtime-build.json"
        self.say(f"checks {PGO_PROFILE.relative_to(ROOT)}, {rt_json.relative_to(ROOT)} (pgo+lto) and the dumps")
        if self.dry:
            for gv, path in self.dumps.items():
                self.say(f"  dump {gv}: {path}")
            return
        if not PGO_PROFILE.is_file():
            problems.append(f"no {PGO_PROFILE} (runtime PGO profile, docs/ps5/ps5.md)")
        try:
            rb = json.loads(rt_json.read_text(encoding="utf-8"))
            if rb.get("pgo") != "use" or rb.get("lto") != "thin":
                problems.append(
                    f"{rt_json} says pgo={rb.get('pgo')} lto={rb.get('lto')}: rebuild with build_game.py --inventory"
                )
        except OSError, ValueError:
            problems.append(f"no {rt_json}: run build_game.py --inventory")
        problems += [p for gv, path in self.dumps.items() if (p := check_dump(path, gv))]
        if problems:
            raise ReleaseError("preflight failed:\n  " + "\n  ".join(problems))
        self.state.data["preflight"] = {"commit": git_head(), "at": time.strftime("%Y-%m-%dT%H:%M:%S")}
        self.state.save()
        self.say("preflight passed")

    # console helpers
    def ftp(self) -> ftplib.FTP:
        from send_ps5 import default_ftp_ports, ftp_server  # noqa: PLC0415

        found = ftp_server(self.a.host, default_ftp_ports())
        if not found:
            raise ReleaseError(f"no FTP server answers at {self.a.host}")
        return found[0]

    def ctl(self, command: str) -> str:
        import bench  # noqa: PLC0415

        if not self.dry and not bench.ctl(self.a.host, "ping").startswith("ok"):
            bench.send_payload(self.a.host)
        self.say(f"titlectl {command}")
        return "ok (dry run)" if self.dry else bench.ctl(self.a.host, f"{command} {TITLE_ID}")

    # backup
    def backup(self) -> Path:
        self.need_console()
        stamp = time.strftime("%Y%m%d-%H%M%S")
        backup = BACKUP_OUT / f"{self.version}-{stamp}"
        self.say(f"backup: {TITLE_DIR}/{{{','.join(BACKUP_ITEMS)}}} -> {backup.relative_to(ROOT)} with {MANIFEST}")
        if self.dry:
            return backup
        from send_ps5 import _ftp_listing  # noqa: PLC0415

        ftp = self.ftp()
        try:
            listing = _ftp_listing(ftp, TITLE_DIR)
            wanted = {r: s for r, (s, _) in listing.items() if r == "mkw.ini" or r.split("/")[0] in BACKUP_ITEMS[:3]}
            for rel in sorted(wanted):
                local = backup / "files" / rel
                local.parent.mkdir(parents=True, exist_ok=True)
                with local.open("wb") as f:
                    ftp.retrbinary(f"RETR {TITLE_DIR}/{rel}", f.write)
        finally:
            ftp.quit()
        backup.mkdir(parents=True, exist_ok=True)
        write_manifest(backup, wanted)
        require_backup(backup)
        self.state.data["backup"] = str(backup)
        self.state.save()
        self.say(f"backup verified: {len(wanted)} files")
        return backup

    def backup_dir(self) -> Path | None:
        b = self.state.data.get("backup")
        return Path(b) if b else None

    # clean
    def clean(self) -> None:
        self.need_console()
        folder = assert_title_dir(TITLE_DIR)
        if not self.dry:
            require_backup(self.backup_dir())
        self.ctl("kill")
        self.say(f"clean: files under {folder} one by one, keeping {', '.join(PROTECTED)}")
        if self.dry:
            return
        from send_ps5 import _ftp_listing  # noqa: PLC0415

        ftp = self.ftp()
        try:
            remove, keep = plan_clean(sorted(_ftp_listing(ftp, folder)))
            fatal, left = [], []
            for rel in remove:
                try:
                    ftp.delete(f"{folder}/{rel}")
                except ftplib.error_perm as e:
                    (left if rel.startswith(GAME_OWNED) else fatal).append(f"{rel} ({e})")
            dirs = sorted({posixpath.dirname(r) for r in remove if "/" in r}, key=lambda d: -d.count("/"))
            for d in dirs:
                if not d.startswith(GAME_OWNED[:3]):
                    try:
                        ftp.rmd(f"{folder}/{d}")
                    except ftplib.error_perm:
                        pass
            after = sorted(_ftp_listing(ftp, folder))
        finally:
            ftp.quit()
        self.say(f"clean: removed {len(remove) - len(fatal) - len(left)} files, kept {len(keep)} protected")
        if left:
            self.say(f"clean: {len(left)} files in game-owned folders stay: {', '.join(left[:5])}")
        stray = [r for r in after if r not in keep and not r.startswith(GAME_OWNED)]
        if fatal or stray:
            raise ReleaseError(f"clean incomplete: {', '.join((fatal + stray)[:10])}")

    # build + deploy
    def build(self, gv: str) -> Path:
        work = WORK_OUT / self.version / gv
        cmd = [
            sys.executable,
            str(HERE / "prepare_ps5.py"),
            "--source",
            str(self.dumps[gv]),
            "--work",
            str(work),
            "--bundle",
            str(GAME_WORK),
            "--log",
            str(BENCH_OUT / self.version / gv / "prepare.log"),
        ]
        self.run(cmd)
        return work / "stage" / TITLE_ID

    def deploy(self, stage: Path, ini: str) -> None:
        self.need_console()
        self.say(f"deploy: {stage.relative_to(ROOT)} -> {TITLE_DIR} over FTP (full send), then mkw.ini")
        if self.dry:
            return
        import bench  # noqa: PLC0415
        from send_ps5 import default_ftp_ports, send_directory_ftp  # noqa: PLC0415

        sent, skipped, size = send_directory_ftp(self.a.host, stage, ftp_ports=default_ftp_ports())
        self.say(f"deploy: sent {sent} files ({size / 2**20:.0f} MiB), skipped {skipped}")
        ftp = self.ftp()
        try:
            bench.ftp_put(ftp, f"{TITLE_DIR}/mkw.ini", ini.encode())
        finally:
            ftp.quit()

    # bench
    def bench_one(self, gv: str, baselines: dict) -> dict:
        out = BENCH_OUT / self.version / gv
        self.say(f"bench {gv}: clean, build, deploy, cold boot ({' '.join(COLD_SETS)}), KO ({' '.join(KO_SETS)})")
        table = seq_table(gv)
        if table is None and not self.dry:
            raise ReleaseError(
                f"bench {gv}: no build/seq_nodes-{short(gv)}.tsv (uv run tools/analisis/bin/seq_nodes.py)"
            )
        self.clean()
        stage = self.build(gv)
        if table is not None and not self.dry and not (stage / table.name).is_file():  # built before the table
            shutil.copy2(table, stage / table.name)
        self.deploy(stage, BENCH_INI)
        if self.dry:
            return {}
        import bench  # noqa: PLC0415

        out.mkdir(parents=True, exist_ok=True)
        cold = bench.run_once(self.a.host, f"rel{self.version}-{short(gv)}-cold", "ko", COLD_SETS, KO_TIMEOUT, KO_STALL)
        cold_ok = cold.get("ended") == "result"
        ko = bench.run_once(self.a.host, f"rel{self.version}-{short(gv)}-ko", "ko", KO_SETS, KO_TIMEOUT, KO_STALL)
        logs = {}
        for name, run in (("cold", cold), ("ko", ko)):
            src = Path(run["log"])
            if src.is_file():
                dst = out / f"{gv}-{name}-mkw.log"
                dst.write_bytes(src.read_bytes())
                logs[name] = str(dst)
        text = Path(logs["ko"]).read_text(errors="replace") if "ko" in logs else ""
        metrics = parse_bench_log(text, ko.get("ended"))
        metrics["cold_boot_ok"] = cold_ok
        gate = evaluate_gate(metrics, baselines.get("versions", {}).get(gv))
        result = {"metrics": metrics, "gate": gate, "logs": logs, "commit": git_head()}
        (out / "result.json").write_text(json.dumps(result, indent=1) + "\n", encoding="utf-8")
        self.state.results[gv] = result
        self.state.data["deployed"] = gv
        self.state.save()
        self.say(f"bench {gv}: {gate['status']} " + "; ".join(gate["failures"]))
        return result

    def bench(self) -> bool:
        self.need_console()
        baselines = load_baselines()
        for gv in self.versions:
            if gv in self.state.results and not self.a.rebench:
                self.say(f"bench {gv}: done before ({self.state.results[gv]['gate']['status']}), --rebench to redo")
                continue
            self.bench_one(gv, baselines)
        ok = all(gate_ok(self.state.results.get(gv, {}).get("gate", {})) for gv in self.versions)
        return ok or self.dry

    # restore
    def restore(self) -> None:
        self.need_console()
        gv = self.a.daily_driver
        backup = self.backup_dir()
        if not self.dry:
            require_backup(backup)
        deployed = self.versions[-1] if self.dry else self.state.data.get("deployed")
        if deployed != gv:
            self.say(f"restore: {gv} is not what the console holds: clean, build and deploy it")
            self.clean()
            self.deploy(self.build(gv), BENCH_INI)
        self.say(f"restore: upload {', '.join(BACKUP_ITEMS)} from the backup and read each back against its SHA-256")
        if self.dry:
            return
        import bench  # noqa: PLC0415

        manifest = json.loads((backup / MANIFEST).read_text(encoding="utf-8"))["files"]
        ftp = self.ftp()
        bad = []
        try:
            self.ctl("kill")
            for rel, want in sorted(manifest.items()):
                # A file the clean could not remove (in a folder the title's uid owns) is still there and FTP may not
                # write it either: one that matches the backup is left as it is. The clean does remove what sits
                # directly in profile/ (account.uid, trophies.json): the bench then plays a fresh account, and this
                # puts the player's back (ps5-0.5.0: the first restore stopped on backups/.last-restore, 550).
                try:
                    if hashlib.sha256(bench.ftp_get(ftp, f"{TITLE_DIR}/{rel}")).hexdigest() == want["sha256"]:
                        continue
                except ftplib.error_perm:
                    pass
                parts = rel.split("/")[:-1]
                for i in range(1, len(parts) + 1):
                    try:
                        ftp.mkd(f"{TITLE_DIR}/{'/'.join(parts[:i])}")
                    except ftplib.error_perm:
                        pass
                try:
                    bench.ftp_put(ftp, f"{TITLE_DIR}/{rel}", (backup / "files" / rel).read_bytes())
                    ok = hashlib.sha256(bench.ftp_get(ftp, f"{TITLE_DIR}/{rel}")).hexdigest() == want["sha256"]
                except ftplib.error_perm:
                    ok = False
                if not ok:
                    bad.append(rel)
            if "mkw.ini" not in manifest:  # the console had none: leave the release defaults, not the bench keys
                bench.ftp_put(ftp, f"{TITLE_DIR}/mkw.ini", b"")
        finally:
            ftp.quit()
        # The save's own rotation (save-backup/ keeps the newest three) and its commit scratch (save-tx/) change while
        # the bench plays: reported, not fatal. Everything else, the committed save above all, must match.
        churn = [r for r in bad if r.startswith(("profile/save-backup/", "profile/save-tx/"))]
        bad = [r for r in bad if r not in churn]
        if churn:
            self.say(f"restore: {len(churn)} files of the save's rotation and scratch differ: {', '.join(churn[:5])}")
        if bad:
            raise ReleaseError(f"restore: SHA-256 differs after upload: {', '.join(bad[:10])}")
        self.state.data["restore"] = {"daily_driver": gv, "files": len(manifest)}
        self.state.save()
        self.say(f"restore: {gv} on the console, {len(manifest)} files verified")

    # package
    def rescore(self) -> None:
        """The gate again from each benched version's saved logs, with the current parser and the user's --accept
        (ps5-0.5.0: the speed check moved to racing only after the benches ran; 1.8.0's largest block accepted)."""
        accepted: dict[str, dict[str, str]] = {}
        for item in self.a.accept:
            gv, _, metric = item.partition(":")
            if metric not in GATE_METRICS:
                raise ReleaseError(
                    f"--accept {item}: only a baseline check can be accepted ({', '.join(GATE_METRICS)})"
                )
            if not self.a.accept_reason:
                raise ReleaseError("--accept needs --accept-reason")
            accepted.setdefault(gv, {})[metric] = self.a.accept_reason
        baselines = load_baselines()
        for gv in self.versions:
            r = self.state.results.get(gv)
            if not r or "ko" not in r.get("logs", {}):
                self.say(f"rescore {gv}: no bench result")
                continue
            metrics = parse_bench_log(Path(r["logs"]["ko"]).read_text(errors="replace"), None)
            metrics["cold_boot_ok"] = r["metrics"].get("cold_boot_ok")
            metrics["crashes"] = max(metrics["crashes"], r["metrics"].get("crashes") or 0)
            gate = accept_checks(evaluate_gate(metrics, baselines.get("versions", {}).get(gv)), accepted.get(gv, {}))
            r.update(metrics=metrics, gate=gate, accepted=accepted.get(gv, {}))
            (BENCH_OUT / self.version / gv / "result.json").write_text(json.dumps(r, indent=1) + "\n", encoding="utf-8")
            self.say(f"rescore {gv}: {gate['status']} " + "; ".join(gate["failures"]))
        self.state.save()

    def package(self) -> Path:
        results = {gv: self.state.results[gv] for gv in self.versions if gv in self.state.results}
        if not self.dry and (
            len(results) != len(self.versions) or not all(gate_ok(r["gate"]) for r in results.values())
        ):
            raise ReleaseError("refusing to package: not every game version passed the gate (bench stage)")
        self.run(
            [
                sys.executable,
                str(HERE / "release_ps5.py"),
                "--version",
                self.version,
                "--target",
                "all",
                "--with-toolchain",
                "--include-radv",
            ]
        )
        summary = RELEASE_OUT / f"RELEASE_SUMMARY_{self.version}.md"
        if self.dry:
            self.say(f"package: verify SHA256SUMS, contentVersion, no-game check; write {summary.relative_to(ROOT)}")
            return summary
        from release_ps5 import content_version  # noqa: PLC0415

        cv = content_version(self.version)
        sums_text = (RELEASE_OUT / "SHA256SUMS").read_text(encoding="utf-8")
        artifacts = []
        for line in sums_text.splitlines():
            digest, name = line.split(maxsplit=1)
            path = RELEASE_OUT / name
            if not path.is_file() or sha256_file(path) != digest:
                raise ReleaseError(f"SHA256SUMS: {name} missing or different")
            artifacts.append(path)
        zips = [a for a in artifacts if a.name == f"mkw-pit-stop-{self.version}-ps5-placeholder-{TITLE_ID}.zip"]
        if not zips:
            raise ReleaseError("no placeholder zip in SHA256SUMS")
        with zipfile.ZipFile(zips[0]) as z:
            param = json.loads(z.read(f"{TITLE_ID}/sce_sys/param.json"))
            if param.get("contentVersion") != cv:
                raise ReleaseError(f"placeholder contentVersion {param.get('contentVersion')} is not {cv}")
            check = WORK_OUT / self.version / "placeholder-check"
            z.extractall(check)
        self.run(
            [
                sys.executable,
                str(HERE / "release_ps5.py"),
                "--check-dir",
                str(check / TITLE_ID),
                "--allow-placeholder-eboot",
            ]
        )
        out = write_summary(
            self.version,
            git_head(),
            results,
            load_baselines(),
            artifacts,
            sums_text,
            cv,
            self.state.data.get("restore"),
            summary,
        )
        self.say(f"package: {out.relative_to(ROOT)}. STOP: ask the user before tagging, releasing or ProsperoStore")
        return out

    def update_baselines(self) -> None:
        data = baselines_with(load_baselines(), self.version, self.state.results, datetime.date.today().isoformat())
        BASELINES.write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
        self.say(f"wrote {BASELINES.relative_to(ROOT)} for {', '.join(self.state.results)}")


def git_head() -> str:
    out = subprocess.run(["git", "rev-parse", "HEAD"], cwd=ROOT, capture_output=True, text=True)
    return out.stdout.strip() or "unknown"


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument(
        "--version", required=True, help="release version X.Y.Z (Z == 0: every game version; Z > 0: newest)"
    )
    ap.add_argument("--host", help="PS5 IP address")
    ap.add_argument("--versions", help=f"game versions to bench instead of the SemVer default ({','.join(SUPPORTED)})")
    for gv in SUPPORTED:
        ap.add_argument(f"--dump-{short(gv)}", type=Path, metavar="PATH", help=f"Mario Kart World {gv} dump")
    ap.add_argument("--daily-driver", default=LATEST, choices=SUPPORTED, help="game version left on the console")
    ap.add_argument(
        "--stage",
        choices=STAGES + ("all", "rescore"),
        default="all",
        help="rescore (offline): the gate again from each version's saved logs, with --accept",
    )
    ap.add_argument("--dry-run", action="store_true", help="print the plan and commands, touch nothing")
    ap.add_argument(
        "--yes-console", action="store_true", help="the user agreed to the console being backed up and cleaned"
    )
    ap.add_argument("--rebench", action="store_true", help="bench game versions again that already have a result")
    ap.add_argument(
        "--accept",
        action="append",
        default=[],
        metavar="GV:METRIC",
        help="with --stage rescore: pass this baseline check (one of GATE_METRICS) as the user decided; needs --accept-reason",
    )
    ap.add_argument("--accept-reason", help="why the user accepted it (recorded in the result and the summary)")
    ap.add_argument("--pytest", choices=("ps5", "all"), default="ps5", help="tests/ps5 (default) or every test")
    ap.add_argument(
        "--update-baselines",
        action="store_true",
        help="only after the user approved the release: write this run's numbers as the new baselines",
    )
    return ap.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        r = Runner(args)
        if args.update_baselines:
            r.update_baselines()
            return 0
        stages = STAGES if args.stage == "all" else (args.stage,)
        r.say(
            f"ps5-{args.version}: {release_kind(args.version)} release, game versions {', '.join(r.versions)}, "
            f"stages {', '.join(stages)}{' (dry run)' if args.dry_run else ''}"
        )
        bench_ok = True
        for stage in stages:
            if stage == "package" and not bench_ok:
                raise ReleaseError("the gate failed: the console was restored, nothing was packaged (see the logs)")
            if stage == "bench":
                bench_ok = r.bench()
                if not bench_ok and "restore" not in stages:
                    raise ReleaseError("the gate failed: run --stage restore to put the console back")
            elif stage == "backup":
                r.backup()
            else:
                getattr(r, stage)()
        return 0
    except ReleaseError as e:
        print(f"release_verify: STOP: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
