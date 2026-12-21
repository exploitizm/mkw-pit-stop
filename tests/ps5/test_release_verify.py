"""tools/ps5/release_verify.py offline: the gate, the version matrix, the console-safety checks, the backup manifest,
the bench log parser, the baselines file, the summary and dry runs. Nothing here touches a console or builds a game.

Run: uv run pytest tests/ps5/test_release_verify.py
"""

import json
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/ps5"))

import release_verify as rv  # noqa: E402

BASE = {
    "release": "ps5-0.4.0",
    "date": "2026-12-07",
    "avg_fps": 60.0,
    "low_1pct_fps": 45.0,
    "low_01pct_fps": 30.0,
    "free_min_mib": 500.0,
    "largest_min_mib": 300.0,
    "oom_reliefs": 0,
    "crashes": 0,
}


def good(**over) -> dict:
    m = {
        "avg_fps": 60.0,
        "low_1pct_fps": 45.0,
        "low_01pct_fps": 30.0,
        "free_min_mib": 500.0,
        "largest_min_mib": 300.0,
        "crashes": 0,
        "fatals": 0,
        "oom_reliefs": 0,
        "frames_over_500ms": 0,
        "game_speed_min": 1.0,
    }
    m.update(over)
    return m


# ---- the gate
@pytest.mark.parametrize("metric", rv.GATE_METRICS)
def test_gate_within_two_percent_passes(metric):
    gate = rv.evaluate_gate(good(**{metric: BASE[metric] * 0.981}), BASE)
    assert gate["status"] == "PASS", gate["failures"]


@pytest.mark.parametrize("metric", rv.GATE_METRICS)
def test_gate_above_baseline_passes(metric):
    assert rv.evaluate_gate(good(**{metric: BASE[metric] * 1.03}), BASE)["status"] == "PASS"


@pytest.mark.parametrize("metric", rv.GATE_METRICS)
def test_gate_beyond_two_percent_fails(metric):
    gate = rv.evaluate_gate(good(**{metric: BASE[metric] * 0.979}), BASE)
    assert gate["status"] == "FAIL"
    assert any(f.startswith(metric) for f in gate["failures"])
    check = next(c for c in gate["checks"] if c["metric"] == metric)
    assert check["delta_pct"] == pytest.approx(-2.1, abs=0.01)


def test_gate_exactly_two_percent_passes():
    assert rv.evaluate_gate(good(avg_fps=58.8), BASE)["status"] == "PASS"


def test_gate_null_baseline_is_new_baseline():
    gate = rv.evaluate_gate(good(avg_fps=10.0), None)
    assert gate["status"] == "NEW_BASELINE"
    assert rv.gate_ok(gate)


@pytest.mark.parametrize(
    "over", [{"crashes": 1}, {"oom_reliefs": 2}, {"frames_over_500ms": 1}, {"fatals": 1}, {"game_speed_min": 0.97}]
)
@pytest.mark.parametrize("baseline", [None, BASE])
def test_gate_hard_limits_fail_with_or_without_baseline(over, baseline):
    gate = rv.evaluate_gate(good(**over), baseline)
    assert gate["status"] == "FAIL"
    assert not rv.gate_ok(gate)


def test_gate_missing_measurement_fails():
    m = good()
    del m["game_speed_min"]
    assert rv.evaluate_gate(m, None)["status"] == "FAIL"
    m = good()
    del m["low_1pct_fps"]
    assert rv.evaluate_gate(m, BASE)["status"] == "FAIL"


def test_gate_cold_boot_failure_fails():
    assert rv.evaluate_gate(good(cold_boot_ok=False), BASE)["status"] == "FAIL"
    assert rv.evaluate_gate(good(cold_boot_ok=True), BASE)["status"] == "PASS"


# ---- the version matrix
@pytest.mark.parametrize("version", ["0.5.0", "1.0.0", "2.3.0"])
def test_major_minor_bench_every_version(version):
    assert rv.select_versions(version) == ["1.0.0", "1.8.0", "1.9.0"]
    assert rv.release_kind(version) in ("major", "minor")


@pytest.mark.parametrize("version", ["0.5.1", "1.0.7"])
def test_patch_benches_newest_only(version):
    assert rv.select_versions(version) == ["1.9.0"]
    assert rv.release_kind(version) == "patch"


def test_versions_override():
    assert rv.select_versions("0.5.1", "1.9.0,1.0.0") == ["1.0.0", "1.9.0"]
    assert rv.select_versions("0.5.0", "1.8.0") == ["1.8.0"]
    with pytest.raises(rv.ReleaseError):
        rv.select_versions("0.5.0", "1.7.0")
    with pytest.raises(rv.ReleaseError):
        rv.select_versions("0.5.0", ",")


@pytest.mark.parametrize("bad", ["0.5", "v0.5.0", "0.5.0-rc1", "a.b.c"])
def test_bad_release_version(bad):
    with pytest.raises(rv.ReleaseError):
        rv.select_versions(bad)


def test_dumps_resolve_flag_env_default(monkeypatch, tmp_path):
    monkeypatch.setenv("MKW_DUMP_180", str(tmp_path / "env180"))
    monkeypatch.delenv("MKW_DUMP_100", raising=False)
    got = rv.resolve_dumps(["1.0.0", "1.8.0", "1.9.0"], {"1.9.0": tmp_path / "flag190"})
    assert got["1.9.0"] == tmp_path / "flag190"
    assert got["1.8.0"] == tmp_path / "env180"
    assert got["1.0.0"] == rv.ROOT / "build/game100"


def test_check_dump_missing(tmp_path):
    assert "no dump" in rv.check_dump(tmp_path / "nothing", "1.9.0")


# ---- console safety
def test_clean_only_the_title_folder():
    assert rv.assert_title_dir("/data/homebrew/PPSA99193") == "/data/homebrew/PPSA99193"


@pytest.mark.parametrize(
    "path",
    [
        "/data/homebrew",
        "/data/homebrew/",
        "/data/homebrew/PPSA99193/",
        "/data/homebrew/PPSA99193/..",
        "/data/homebrew/PPSA99193/../PPSA99194",
        "/data/homebrew/PPSA99194",
        "/data/homebrew//PPSA99193",
        "/data/homebrew/PPSA99193/profile",
        "/",
        "",
    ],
)
def test_clean_refuses_other_paths(path):
    with pytest.raises(rv.ReleaseError):
        rv.assert_title_dir(path)


def test_plan_clean_keeps_protected_and_goes_deepest_first():
    files = [
        "eboot.bin",
        "spirv.nup",
        "pipeline-1.bin",
        "profile/account.sav",
        "mods/a/b.bin",
        "updates/917504/exefs/main",
        "game/romfs/x",
        "sce_sys/param.json",
        "pitstop-game-dirs.txt",
    ]
    remove, keep = rv.plan_clean(files)
    assert set(keep) == {"updates/917504/exefs/main", "game/romfs/x", "sce_sys/param.json", "pitstop-game-dirs.txt"}
    assert remove[0] == "mods/a/b.bin"
    assert "eboot.bin" in remove and "profile/account.sav" in remove


@pytest.mark.parametrize("bad", ["../other/file", "/data/homebrew/x", "a/../../b", ".."])
def test_plan_clean_refuses_escaping_paths(bad):
    with pytest.raises(rv.ReleaseError):
        rv.plan_clean(["eboot.bin", bad])


# ---- backup
def make_backup(tmp_path: Path) -> Path:
    b = tmp_path / "bk"
    (b / "files/profile").mkdir(parents=True)
    (b / "files/profile/account.sav").write_bytes(b"save")
    (b / "files/mkw.ini").write_bytes(b"FPS = 60\n")
    rv.write_manifest(b, {"profile/account.sav": 4, "mkw.ini": 9})
    return b


def test_backup_manifest_verifies(tmp_path):
    b = make_backup(tmp_path)
    assert rv.verify_backup(b) == []
    rv.require_backup(b)
    data = json.loads((b / rv.MANIFEST).read_text())
    assert set(data["files"]) == {"profile/account.sav", "mkw.ini"}


def test_backup_size_differs_from_console(tmp_path):
    b = tmp_path / "bk"
    (b / "files").mkdir(parents=True)
    (b / "files/mkw.ini").write_bytes(b"x")
    with pytest.raises(rv.ReleaseError):
        rv.write_manifest(b, {"mkw.ini": 2})


def test_clean_refused_without_manifest(tmp_path):
    with pytest.raises(rv.ReleaseError):
        rv.require_backup(tmp_path)
    with pytest.raises(rv.ReleaseError):
        rv.require_backup(None)


def test_clean_refused_on_hash_mismatch(tmp_path):
    b = make_backup(tmp_path)
    (b / "files/profile/account.sav").write_bytes(b"SAVE")  # same size, other bytes
    assert rv.verify_backup(b) == ["profile/account.sav: SHA-256 mismatch"]
    with pytest.raises(rv.ReleaseError):
        rv.require_backup(b)


def test_clean_refused_on_missing_file(tmp_path):
    b = make_backup(tmp_path)
    (b / "files/mkw.ini").unlink()
    with pytest.raises(rv.ReleaseError):
        rv.require_backup(b)


def test_clean_stage_refuses_without_backup(tmp_path, monkeypatch):
    monkeypatch.setattr(rv, "BENCH_OUT", tmp_path)
    args = rv.parse_args(["--version", "0.5.0", "--host", "192.0.2.1", "--yes-console"])
    r = rv.Runner(args)
    r.state = rv.State("0.5.0", tmp_path)
    with pytest.raises(rv.ReleaseError, match="verified backup"):
        r.clean()


def test_console_stages_need_yes_console(tmp_path, monkeypatch):
    monkeypatch.setattr(rv, "BENCH_OUT", tmp_path)
    r = rv.Runner(rv.parse_args(["--version", "0.5.0", "--host", "192.0.2.1"]))
    with pytest.raises(rv.ReleaseError, match="--yes-console"):
        r.backup()
    assert rv.main(["--version", "0.5.0", "--host", "192.0.2.1", "--stage", "bench"]) == 1


# ---- the bench log
LOG = """\
[0.1] game: speed 0.50x over 5.0 s (300 frames, 0 interval changes, MKW_FPS 60)
[0.9] race: in a race at the start of IsSequenceFlag
[1.0] bench: window starts (the Knockout Tour's first rally)
[6.0] game: speed 1.00x over 5.0 s (300 frames, 0 interval changes, MKW_FPS 60)
[11.0] game: speed 0.99x over 5.0 s (300 frames, 0 interval changes, MKW_FPS 60)
[11.5] race: out of the race at the start of ChatUIReady
[16.0] game: speed 0.91x over 5.0 s (268 frames, 10 interval changes, MKW_FPS 60)
[16.5] race: in a race at the start of IsSequenceFlag
[21.0] game: speed 0.98x over 5.0 s (300 frames, 0 interval changes, MKW_FPS 60)
[12.0] perf: slow frame 1234: 114.5 ms; blocked x
[300.0] bench: frames over 33.3 ms 94, over 50 ms 29
[300.0] bench: result mode=ko avg_ms=16.75 fps=59.7 low1=44.9 low01=29.5 worst_ms=114.5 frames=17000 secs=290.0 \
finished=1 legs=12 best_place=1 last_place=3 dropouts_prevented=0
[300.1] bench: memresult samples=290 secs=290 gov_hard=12 gov_soft=3 gov_freed=100 relieves=0 stg_deferred=0 \
astc_deferred=0 astc_deferred_frames=0 free_start=900 free_end=700 free_min=467 free_trend=-1.0 largest_start=500 \
largest_end=300 largest_min=272 largest_trend=-0.5
"""


def test_parse_bench_log():
    m = rv.parse_bench_log(LOG, "result")
    assert m["avg_fps"] == 59.7 and m["low_1pct_fps"] == 44.9 and m["low_01pct_fps"] == 29.5
    assert m["worst_frame_ms"] == 114.5
    assert (m["frames_over_33ms"], m["frames_over_50ms"], m["frames_over_500ms"]) == (94, 29, 0)
    assert m["free_min_mib"] == 467 and m["largest_min_mib"] == 272 and m["oom_reliefs"] == 0
    # the 0.50x before the bench window is the menus, the 0.91x between races a rally's opening (MKW_DYN_FPS: 2 steps)
    assert m["game_speed_min"] == 0.98
    assert m["crashes"] == 0 and m["fatals"] == 0
    assert rv.evaluate_gate(m, None)["status"] == "NEW_BASELINE"


def test_parse_bench_log_crash_and_long_frame():
    m = rv.parse_bench_log(LOG.split("[300.0] bench: frames")[0] + "[20] FATAL: memory\n", "exited without a result")
    assert m["crashes"] == 1 and m["fatals"] == 1 and m.get("avg_fps") is None
    assert rv.evaluate_gate(m, None)["status"] == "FAIL"
    m = rv.parse_bench_log(LOG.replace("worst_ms=114.5", "worst_ms=612.0"), "hung: x")
    assert m["frames_over_500ms"] == 1 and m["crashes"] == 1


# ---- baselines
def sample_baselines() -> dict:
    """The file as it was before the first release run, 1.8.0 alone measured: the repository's own changes with every
    release (--update-baselines), so tests that need given numbers cannot read it."""
    return {
        "schema": 1,
        "note": "test",
        "versions": {
            "1.0.0": None,
            "1.8.0": {
                "release": "pre-release-T-022",
                "date": "2026-12-07",
                "avg_fps": 59.7,
                "low_1pct_fps": 44.9,
                "low_01pct_fps": 29.5,
                "frames_over_33ms": 94,
                "frames_over_50ms": 29,
                "worst_frame_ms": 114.5,
                "free_min_mib": 467,
                "largest_min_mib": 272,
                "oom_reliefs": 0,
                "crashes": 0,
            },
            "1.9.0": None,
        },
    }


def test_repo_baselines_valid():
    assert rv.validate_baselines(rv.load_baselines()) == []
    assert rv.validate_baselines(sample_baselines()) == []


@pytest.mark.parametrize(
    "mutate",
    [
        lambda d: d.update(schema=2),
        lambda d: d["versions"].pop("1.9.0"),
        lambda d: d["versions"].update({"1.7.0": None}),
        lambda d: d["versions"]["1.8.0"].pop("avg_fps"),
        lambda d: d["versions"]["1.8.0"].update(avg_fps="fast"),
        lambda d: d["versions"]["1.8.0"].update(dump="/home/someone/game"),
        lambda d: d["versions"].update({"1.0.0": [1]}),
    ],
)
def test_baselines_schema_rejects(mutate):
    data = sample_baselines()
    mutate(data)
    assert rv.validate_baselines(data)


def test_baselines_with_results():
    data = sample_baselines()
    res = {"1.9.0": {"metrics": rv.parse_bench_log(LOG, "result")}}
    res["1.9.0"]["gate"] = rv.evaluate_gate(res["1.9.0"]["metrics"], None)
    out = rv.baselines_with(data, "0.5.0", res, "2026-12-09")
    assert out["versions"]["1.9.0"]["release"] == "ps5-0.5.0"
    assert out["versions"]["1.9.0"]["avg_fps"] == 59.7
    assert data["versions"]["1.9.0"] is None  # the original is not changed
    res["1.9.0"]["gate"] = {"status": "FAIL"}
    with pytest.raises(rv.ReleaseError):
        rv.baselines_with(data, "0.5.0", res, "2026-12-09")


# ---- the summary
def test_summary(tmp_path):
    base = sample_baselines()
    m180 = rv.parse_bench_log(LOG.replace("fps=59.7", "fps=60.3"), "result")
    m190 = rv.parse_bench_log(LOG, "result")
    results = {
        "1.8.0": {"metrics": m180, "gate": rv.evaluate_gate(m180, base["versions"]["1.8.0"])},
        "1.9.0": {"metrics": m190, "gate": rv.evaluate_gate(m190, None)},
    }
    z = tmp_path / "mkw-pit-stop-0.5.0-ps5-placeholder-PPSA99193.zip"
    z.write_bytes(b"zip")
    sums = f"{'a' * 64}  {z.name}\n"
    out = rv.write_summary("0.5.0", "abc123", results, base, [z], sums, "01.005.000", None, tmp_path / "S.md")
    text = out.read_text()
    assert "ps5-0.5.0 (minor)" in text
    assert "| 1.8.0 | PASS | 60.3 (+1.0%)" in text
    assert "| 1.9.0 | NEW_BASELINE |" in text
    assert "01.005.000" in text and "a" * 64 in text
    assert "STOP" in text and "gh release create" in text


# ---- dry runs
@pytest.mark.parametrize(
    ("version", "versions", "kind"),
    [("0.5.0", "1.0.0, 1.8.0, 1.9.0", "minor"), ("0.5.1", "1.9.0", "patch")],
)
def test_dry_run(version, versions, kind, capsys, tmp_path, monkeypatch):
    monkeypatch.setattr(rv, "BENCH_OUT", tmp_path)
    assert rv.main(["--version", version, "--dry-run", "--host", "192.0.2.1"]) == 0
    out = capsys.readouterr().out
    assert f"ps5-{version}: {kind} release, game versions {versions}" in out
    assert "prepare_ps5.py" in out and "release_ps5.py" in out and "--with-toolchain" in out
    assert "/data/homebrew/PPSA99193" in out
    assert "gh release" not in out and "git push" not in out and "git tag" not in out
    for gv in versions.split(", "):
        assert f"bench {gv}:" in out
    assert not list(tmp_path.iterdir())  # a dry run writes no state


def test_dry_run_without_host(capsys, tmp_path, monkeypatch):
    monkeypatch.setattr(rv, "BENCH_OUT", tmp_path)
    assert rv.main(["--version", "0.5.0", "--dry-run"]) == 0
    assert "bench 1.9.0:" in capsys.readouterr().out


def test_real_run_without_host_stops_at_console(tmp_path, monkeypatch):
    monkeypatch.setattr(rv, "BENCH_OUT", tmp_path)
    assert rv.main(["--version", "0.5.0", "--stage", "backup", "--yes-console"]) == 1


def test_no_publish_commands_in_script():
    src = (ROOT / "tools/ps5/release_verify.py").read_text()
    code = [line for line in src.splitlines() if "subprocess" in line or "self.run(" in line]
    assert not any("gh" in line.split() or "tag" in line for line in code)


def test_accept_checks_baseline_only():
    base = {"avg_fps": 59.7, "low_1pct_fps": 44.9, "low_01pct_fps": 29.5, "free_min_mib": 467, "largest_min_mib": 272}
    m = dict(base, largest_min_mib=249, crashes=0, fatals=0, oom_reliefs=0, frames_over_500ms=0, game_speed_min=0.99)
    m["cold_boot_ok"] = True
    gate = rv.evaluate_gate(m, base)
    assert gate["status"] == "FAIL"
    ok = rv.accept_checks(gate, {"largest_min_mib": "variance"})
    assert ok["status"] == "ACCEPTED" and rv.gate_ok(ok) and not ok["failures"]
    assert any("accepted by the user: variance" in c["note"] for c in ok["checks"])
    crash = rv.evaluate_gate(dict(m, crashes=1), base)
    assert rv.accept_checks(crash, {"largest_min_mib": "variance"})["status"] == "FAIL"  # the crash still fails
