"""Pit Stop's save backups (runtime/core/base/save_backup.c): a backup made, listed, checked and deleted, a restore
staged, cancelled and applied at the next start, against tools/prepare/saves.py's zips both ways, and every hostile or
damaged archive refused with the player's folder untouched. The restore's rollback is driven by failing each rename in
turn, and an interrupted start by exiting at each rename and starting again: the folder must always end as the old
save or the new one, never a mix.

Why: the PS5 has no PC to fix a broken save folder with; a restore that half happened, or a zip that writes outside
the folder, would lose the player's progress. Built with t_save_backup.c, which stubs the platform layer on POSIX,
under AddressSanitizer and UndefinedBehaviorSanitizer.

Usage: uv run pytest tests/runtime/test_save_backup.py
"""

import os
import shutil
import struct
import subprocess
import sys
import zipfile
import zlib
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
KEPT = ("players", "instance.lock")


@pytest.fixture(scope="module")
def exe(tmp_path_factory) -> Path:
    if os.name == "nt":
        pytest.skip("the stubs use POSIX")
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    if not cc:
        pytest.skip("no C compiler")
    out = tmp_path_factory.mktemp("sb") / "t_save_backup"
    san = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
    cmd = [cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", *san,
           f"-I{ROOT / 'runtime'}", f"-I{ROOT / 'runtime/core/base'}", f"-I{ROOT / 'runtime/platform'}",
           str(ROOT / "tests/runtime/t_save_backup.c"), str(ROOT / "runtime/core/base/save_backup.c"),
           "-o", str(out)]  # fmt: skip
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode and "sanitize" in r.stderr:
        pytest.skip("this compiler has no sanitizers")
    assert r.returncode == 0, r.stderr
    return out


def run(exe: Path, *args, env: dict | None = None, code: int | None = 0) -> str:
    e = dict(os.environ, ASAN_OPTIONS="detect_leaks=1", UBSAN_OPTIONS="print_stacktrace=1", **(env or {}))
    r = subprocess.run([str(exe), *map(str, args)], capture_output=True, text=True, env=e, timeout=120)
    assert "Sanitizer" not in r.stderr, r.stderr
    if code is not None:
        assert r.returncode == code, r.stdout + r.stderr
    return r.stdout


def tree(folder: Path, skip_kept: bool = True) -> dict[str, bytes]:
    """Every file under folder by its relative path, without what a restore leaves alone."""
    out = {}
    for p in sorted(folder.rglob("*")):
        rel = p.relative_to(folder).as_posix()
        if skip_kept and rel.split("/")[0] in KEPT:
            continue
        if p.is_file() and not p.is_symlink():
            out[rel] = p.read_bytes()
    return out


def make_profile(root: Path) -> Path:
    prof = root / "profile"
    (prof / "save/0100f2c0115b6000/slot0").mkdir(parents=True)
    (prof / "save/0100f2c0115b6000/slot0/data.bin").write_bytes(os.urandom(70000))
    (prof / "save/0100f2c0115b6000/settings.bin").write_bytes(b"\x00\x01\x02" * 100)
    (prof / "save-backup/20261201-000000").mkdir(parents=True)
    (prof / "save-backup/20261201-000000/data.bin").write_bytes(b"older")
    (prof / "nickname.txt").write_text("Kee\n")
    (prof / "empty.bin").write_bytes(b"")
    (prof / "players/1").mkdir(parents=True)
    (prof / "players/1/nickname.txt").write_text("Second\n")
    (prof / "instance.lock").write_text("held")
    (prof / "temp").mkdir()
    (prof / "temp/scratch").write_text("emptied at start")
    (prof / "save-tx/work").mkdir(parents=True)
    (prof / "save-tx/work/w.bin").write_text("working copy")
    return prof


def created(out: str) -> str:
    assert out.startswith("ok "), out
    return out.split()[1]


def backed_up(state: dict[str, bytes]) -> dict[str, bytes]:
    return {k: v for k, v in state.items() if not k.startswith(("temp/", "save-tx/work/"))}


def leftovers(prof: Path) -> list[str]:
    return [p.name for p in prof.parent.iterdir() if p.name.startswith(prof.name + ".")]


# ---- names
def test_entry_names(exe):
    bad = ["../evil", "/abs/path", "foo\\..\\bar", "C:drive", "a/../b", "a/./b", "a//b", "..", ".", "", "a/b/..",
           "x\x01y", "con|x", "q?"]  # fmt: skip
    good = ["save/0001/a.bin", "nickname.txt", "dir/", ".hidden", "a..b", "ümläut/テ.bin"]
    out = run(exe, "entry-safe", *bad, *good).splitlines()
    assert [line.split(" ", 1)[0] for line in out] == ["0"] * len(bad) + ["1"] * len(good), out


def test_backup_names(exe):
    bad = ["../important.zip", "sub/x.zip", ".hidden.zip", "x.txt", ".zip", "a\\b.zip", "c:x.zip", ".pending-restore"]
    good = ["Kee-20261208-101010.zip", "pre-restore-20261208-101010-1.zip", "X.ZIP"]
    out = run(exe, "name-ok", *bad, *good).splitlines()
    assert [line.split(" ", 1)[0] for line in out] == ["0"] * len(bad) + ["1"] * len(good), out


# ---- the round trip
def test_round_trip(exe, tmp_path):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    before = tree(prof)
    name = created(run(exe, "create", prof, bk, "Kee"))
    assert name.startswith("Kee-") and name.endswith(".zip")
    assert not list(bk.glob("*.part"))
    # Python reads it clean, with exactly the backed-up files
    with zipfile.ZipFile(bk / name) as z:
        assert z.testzip() is None
        assert {n: z.read(n) for n in z.namelist()} == backed_up(before)
    # the save changes after the backup: files edited, removed, added, a folder deleted
    (prof / "save/0100f2c0115b6000/slot0/data.bin").write_bytes(b"corrupted")
    (prof / "nickname.txt").unlink()
    (prof / "new.bin").write_bytes(b"new")
    shutil.rmtree(prof / "save-backup")
    changed = tree(prof)
    assert run(exe, "stage", bk, name) == "ok\n"
    assert run(exe, "pending", bk) == f"pending {name}|\n"
    assert run(exe, "apply", prof, bk) == "ok restored=1\n"
    assert tree(prof) == backed_up(before)
    assert (prof / "players/1/nickname.txt").read_text() == "Second\n"  # the other players left alone
    assert (prof / "instance.lock").read_text() == "held"
    assert run(exe, "pending", bk) == "none\n" and not leftovers(prof)
    assert run(exe, "result", bk).startswith(f"result ok {name}")
    # the pre-restore snapshot holds the save as it was just before
    pre = [p for p in bk.iterdir() if p.name.startswith("pre-restore-")]
    assert len(pre) == 1
    with zipfile.ZipFile(pre[0]) as z:
        assert z.testzip() is None
        assert {n: z.read(n) for n in z.namelist()} == backed_up(changed)
    # and it restores the same way: the restore is undone
    assert run(exe, "stage", bk, pre[0].name) == "ok\n"
    assert run(exe, "apply", prof, bk) == "ok restored=1\n"
    assert tree(prof) == backed_up(changed)


def test_other_player(exe, tmp_path):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    p1 = prof / "players/1"
    (p1 / "save").mkdir()
    (p1 / "save/s.bin").write_bytes(b"one")
    name = created(run(exe, "create", p1, bk, "Second"))
    (p1 / "save/s.bin").write_bytes(b"two")
    first = tree(prof, skip_kept=False)
    assert run(exe, "stage", bk, name, "1") == "ok\n"
    assert run(exe, "apply", prof, bk) == "ok restored=1\n"
    assert (p1 / "save/s.bin").read_bytes() == b"one"
    after = tree(prof, skip_kept=False)
    assert {k: v for k, v in after.items() if not k.startswith("players/")} == {
        k: v for k, v in first.items() if not k.startswith("players/")}  # fmt: skip
    assert not [p for p in (prof / "players").iterdir() if "." in p.name]


def test_names_collide_and_list(exe, tmp_path):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    names = [created(run(exe, "create", prof, bk, "Kee Ümläut!")) for _ in range(3)]
    assert len(set(names)) == 3
    assert names[0].startswith("Kee_Ümläut-")  # saves.py's cleaning keeps letters of any script
    assert names[1].endswith("-1.zip") or names[1] != names[0]
    (bk / "notes.txt").write_text("not a backup")
    (bk / "broken-20200101-000000.zip").write_bytes(b"PK not really")
    out = run(exe, "list", bk).splitlines()
    total = out[0].split()
    assert total[1] == "4"
    rows = [line.split("|") for line in out[1:]]
    assert rows[-1][0] == "broken-20200101-000000.zip" and rows[-1][5] == "0"  # oldest last, unreadable
    assert all(r[4] == "5" and r[5] == "1" for r in rows[:-1])  # 5 files: players/, temp/, the lock, work left out


def test_empty_profile_and_missing(exe, tmp_path):
    bk = tmp_path / "backups"
    (tmp_path / "p").mkdir()
    name = created(run(exe, "create", tmp_path / "p", bk, ""))
    assert name.startswith("player-")
    with zipfile.ZipFile(bk / name) as z:
        assert z.testzip() is None and z.namelist() == []
    assert run(exe, "create", tmp_path / "nope", bk, "x", code=1).startswith("err 8 ")


# ---- the PC's backups
def test_saves_py_zip_restores(exe, tmp_path):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    r = subprocess.run([sys.executable, str(ROOT / "tools/prepare/saves.py"), "backup", "--profile", str(prof),
                        "--dest", str(bk), "--name", "Kee"], capture_output=True, text=True)  # fmt: skip
    assert r.returncode == 0 and r.stdout.startswith("done "), r.stdout + r.stderr
    name = Path(r.stdout.split(" ", 1)[1].strip()).name
    with zipfile.ZipFile(bk / name) as z:
        assert any(i.compress_type == zipfile.ZIP_DEFLATED for i in z.infolist())
        inside = {n: z.read(n) for n in z.namelist()}
    assert "players/1/nickname.txt" in inside  # saves.py takes everything; restore leaves those alone
    before = tree(prof)
    (prof / "save/0100f2c0115b6000/settings.bin").write_bytes(b"bad")
    (prof / "extra").write_bytes(b"extra")
    assert run(exe, "verify", bk, name).startswith("ok ")
    assert run(exe, "stage", bk, name) == "ok\n"
    assert run(exe, "apply", prof, bk) == "ok restored=1\n"
    # saves.py took temp/ and save-tx/work too; a restore skips them (emptied and deleted at every start anyway)
    assert tree(prof) == backed_up(before)
    assert (prof / "players/1/nickname.txt").read_text() == "Second\n"


# ---- hostile and damaged archives: refused, the folder untouched
def zip_with(path: Path, entries: list[tuple], method=zipfile.ZIP_STORED):
    with zipfile.ZipFile(path, "w", method) as z:
        for e in entries:
            if isinstance(e, zipfile.ZipInfo):
                z.writestr(e, b"link-target")
            else:
                z.writestr(e[0], e[1])


def forge_pending(bk: Path, name: str, player: str = ""):
    (bk / ".pending-restore").write_text(f"{name}\n{player}\n")


@pytest.mark.parametrize("evil", ["../evil", "/abs/path", "foo\\..\\bar", "C:drive", "save/../../evil", "a/./b"])
def test_zip_slip(exe, tmp_path, evil):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    bk.mkdir()
    zip_with(bk / "evil.zip", [("save/ok.bin", b"fine"), (evil, b"pwned")])
    before = tree(prof, skip_kept=False)
    out = run(exe, "stage", bk, "evil.zip", code=1)
    assert out.startswith("err 3 "), out
    assert run(exe, "pending", bk) == "none\n"
    forge_pending(bk, "evil.zip")  # a .pending-restore written by hand still goes through the same checks
    assert run(exe, "apply", prof, bk, code=1).startswith("err 3 ")
    assert tree(prof, skip_kept=False) == before and not leftovers(prof)
    assert not (tmp_path / "evil").exists() and not Path("/abs/path").exists()
    assert run(exe, "pending", bk) == "none\n"
    assert run(exe, "result", bk).startswith("result failed evil.zip")
    assert not [p for p in bk.iterdir() if p.name.startswith("pre-restore")]  # refused before any work


def test_symlink_entry(exe, tmp_path):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    bk.mkdir()
    link = zipfile.ZipInfo("save/link")
    link.create_system = 3
    link.external_attr = 0o120777 << 16
    zip_with(bk / "link.zip", [("a", b"1"), link])
    assert run(exe, "stage", bk, "link.zip", code=1).startswith("err 3 ")
    before = tree(prof, skip_kept=False)
    forge_pending(bk, "link.zip")
    assert run(exe, "apply", prof, bk, code=1).startswith("err 3 ")
    assert tree(prof, skip_kept=False) == before and not (prof / "save/link").exists()


def test_case_duplicates(exe, tmp_path):
    bk = tmp_path / "backups"
    bk.mkdir()
    zip_with(bk / "dup.zip", [("Save/a.bin", b"1"), ("save/A.bin", b"2")])
    assert run(exe, "stage", bk, "dup.zip", code=1).startswith("err 3 ")


@pytest.mark.parametrize("method", [zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED])
def test_bad_crc(exe, tmp_path, method):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    bk.mkdir()
    zip_with(bk / "bad.zip", [("save/a.bin", b"A" * 5000 + os.urandom(3000))], method)
    with zipfile.ZipFile(bk / "bad.zip") as z:
        csize = z.getinfo("save/a.bin").compress_size
    data = bytearray((bk / "bad.zip").read_bytes())
    data[30 + len("save/a.bin") + csize // 2] ^= 0x55  # inside the entry's data
    (bk / "bad.zip").write_bytes(bytes(data))
    out = run(exe, "stage", bk, "bad.zip", code=1)
    assert out.startswith("err 2 "), out
    before = tree(prof, skip_kept=False)
    forge_pending(bk, "bad.zip")
    assert run(exe, "apply", prof, bk, code=1).startswith("err 2 ")
    assert tree(prof, skip_kept=False) == before and not leftovers(prof)


def test_truncated(exe, tmp_path):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    name = created(run(exe, "create", prof, bk, "Kee"))
    data = (bk / name).read_bytes()
    for cut in (10, len(data) // 2, len(data) - 1):
        (bk / "cut.zip").write_bytes(data[:cut])
        assert run(exe, "stage", bk, "cut.zip", code=1).startswith("err 2 "), cut


def test_encrypted_and_method(exe, tmp_path):
    bk = tmp_path / "backups"
    bk.mkdir()
    zip_with(bk / "enc.zip", [("a.bin", b"secret")])
    d = bytearray((bk / "enc.zip").read_bytes())
    d[6] |= 1  # local header flags
    cd = d.rfind(b"PK\x01\x02")
    d[cd + 8] |= 1  # central directory flags
    (bk / "enc.zip").write_bytes(bytes(d))
    assert run(exe, "stage", bk, "enc.zip", code=1).startswith("err 5 ")
    with zipfile.ZipFile(bk / "bz.zip", "w", zipfile.ZIP_BZIP2) as z:
        z.writestr("a.bin", b"x" * 100)
    assert run(exe, "stage", bk, "bz.zip", code=1).startswith("err 5 ")


def test_missing_staged_backup(exe, tmp_path):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    bk.mkdir()
    assert run(exe, "stage", bk, "gone-20260101-000000.zip", code=1).startswith("err 7 ")
    before = tree(prof, skip_kept=False)
    forge_pending(bk, "gone-20260101-000000.zip")
    assert run(exe, "apply", prof, bk, code=1).startswith("err 7 ")
    assert tree(prof, skip_kept=False) == before
    assert run(exe, "pending", bk) == "none\n"
    forge_pending(bk, "../../etc/passwd")  # an unsafe name in a forged marker
    assert run(exe, "apply", prof, bk, code=1).startswith("err 2 ")
    assert tree(prof, skip_kept=False) == before and run(exe, "pending", bk) == "none\n"


# ---- deleting, cancelling, the busy guard
def test_delete(exe, tmp_path):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    name = created(run(exe, "create", prof, bk, "Kee"))
    important = tmp_path / "important"
    important.write_text("keep")
    (bk / "sub").mkdir()
    (bk / "sub/x.zip").write_text("x")
    for evil in ("../important", "../important.zip", "sub/x.zip", ".pending-restore", "sub"):
        assert run(exe, "delete", bk, evil, code=1).startswith("err 6 "), evil
    assert important.read_text() == "keep" and (bk / "sub/x.zip").exists()
    assert run(exe, "delete", bk, "nope-20260101-000000.zip", code=1).startswith("err 7 ")
    assert run(exe, "stage", bk, name) == "ok\n"
    assert run(exe, "delete", bk, name, code=1).startswith("err 10 ")  # staged: cancel first
    assert run(exe, "cancel", bk) == "ok\n" and run(exe, "pending", bk) == "none\n"
    assert run(exe, "cancel", bk) == "ok\n"  # nothing staged is fine
    assert run(exe, "delete", bk, name) == "ok\n" and not (bk / name).exists()


def test_cancel_keeps_save(exe, tmp_path):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    name = created(run(exe, "create", prof, bk, "Kee"))
    (prof / "nickname.txt").write_text("changed")
    before = tree(prof, skip_kept=False)
    run(exe, "stage", bk, name)
    run(exe, "cancel", bk)
    assert run(exe, "apply", prof, bk) == "ok restored=0\n"
    assert tree(prof, skip_kept=False) == before
    assert not [p for p in bk.iterdir() if p.name.startswith("pre-restore")]


@pytest.mark.parametrize("after", ["0", "1"])
def test_busy(exe, tmp_path, after):
    """A save being written at the start (0) or during the copy (1, the check before the rename): no backup."""
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    out = run(exe, "create", prof, bk, "Kee", env={"SB_BUSY_AFTER": after}, code=1)
    assert out.startswith("err 9 "), out
    assert not list(bk.glob("*.zip")) and not list(bk.glob("*.part"))
    assert created(run(exe, "create", prof, bk, "Kee", env={"SB_BUSY_AFTER": "99"}))


# ---- failures and power loss in the middle of a restore
def setup_restore(exe, tmp_path):
    prof, bk = make_profile(tmp_path), tmp_path / "backups"
    name = created(run(exe, "create", prof, bk, "Kee"))
    new = backed_up(tree(prof))
    (prof / "save/0100f2c0115b6000/slot0/data.bin").write_bytes(b"later progress")
    (prof / "added.bin").write_bytes(b"added")
    old = tree(prof)
    run(exe, "stage", bk, name)
    return prof, bk, name, old, new


def test_rename_fails_each_step(exe, tmp_path):
    n = 1
    while True:
        prof, bk, name, old, new = setup_restore(exe, tmp_path / f"f{n}")
        out = run(exe, "apply", prof, bk, env={"SB_FAIL_RENAME": str(n)}, code=None)
        state = tree(prof)
        assert state in (old, new), (n, out)
        assert (prof / "players/1/nickname.txt").exists() and (prof / "instance.lock").exists()
        if out.startswith("ok restored=1"):
            assert state == new
            break
        assert state == old, (n, out)
        assert run(exe, "pending", bk) == "none\n" and not leftovers(prof), n
        assert run(exe, "result", bk).startswith(f"result failed {name}")
        n += 1
        assert n < 60
    assert n > 5  # the pre-restore rename, then the moves out and in


def test_power_loss_each_step(exe, tmp_path):
    n = 1
    while True:
        prof, bk, name, old, new = setup_restore(exe, tmp_path / f"c{n}")
        r = subprocess.run([str(exe), "apply", str(prof), str(bk)], capture_output=True, text=True,
                           env=dict(os.environ, SB_CRASH_RENAME=str(n)))  # fmt: skip
        if r.returncode == 0:
            assert tree(prof) == new
            break
        assert r.returncode == 3, r.stdout + r.stderr
        # the next start: finished or rolled back, never a mix, nothing left over
        out = run(exe, "apply", prof, bk, code=None)
        state = tree(prof)
        assert state in (old, new), (n, out)
        assert run(exe, "pending", bk) == "none\n" and not leftovers(prof), (n, out)
        assert (prof / "players/1/nickname.txt").exists() and (prof / "instance.lock").exists()
        n += 1
        assert n < 60
    assert n > 5


def test_deflate_bomb_size_lie(exe, tmp_path):
    """An entry whose deflate stream unpacks past its stated size is refused, not written."""
    bk = tmp_path / "backups"
    bk.mkdir()
    zip_with(bk / "lie.zip", [("a.bin", b"\0" * 100000)], zipfile.ZIP_DEFLATED)
    d = bytearray((bk / "lie.zip").read_bytes())
    cd = d.rfind(b"PK\x01\x02")
    struct.pack_into("<I", d, cd + 24, 1000)  # usize in the central directory
    struct.pack_into("<I", d, 22, 1000)  # and the local header
    struct.pack_into("<I", d, cd + 16, zlib.crc32(b"\0" * 1000))
    (bk / "lie.zip").write_bytes(bytes(d))
    assert run(exe, "stage", bk, "lie.zip", code=1).startswith("err 2 ")
