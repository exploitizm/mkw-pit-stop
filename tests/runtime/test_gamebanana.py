"""Pit Stop's GameBanana browser core (runtime/gamebanana): the JSON reader, GameBanana's answers, the zip checks and
mod layouts (romfs/ at any depth, atmosphere/contents, bare RomFS folders, code-only and mixed mods), zip-slip and
link refusals, the installer's manifest, the MKW_MODS list, and the worker end to end over a mock HTTP back end.

Why: the browser runs on the PS5 with no Python; its C must refuse a hostile archive before writing anything, and
write manifests the overlay loader (runtime/sdk/fs/romfs.c) accepts. Built with t_gamebanana.c, which stubs the
platform layer on POSIX, under AddressSanitizer and UndefinedBehaviorSanitizer.

Usage: uv run pytest tests/runtime/test_gamebanana.py
"""

import hashlib
import json
import os
import shutil
import subprocess
import zipfile
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
SOURCES = ["gb_json.c", "gb_api.c", "gb_hash.c", "gb_zip.c", "gb_modlist.c", "gb_install.c", "gb_http.c", "gb_worker.c"]


@pytest.fixture(scope="module")
def exe(tmp_path_factory) -> Path:
    if os.name == "nt":
        pytest.skip("the stubs use POSIX")
    cc = shutil.which("clang") or shutil.which("cc") or shutil.which("gcc")
    if not cc:
        pytest.skip("no C compiler")
    out = tmp_path_factory.mktemp("gb") / "t_gamebanana"
    san = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"]
    cmd = [cc, "-std=gnu11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", *san,
           f"-I{ROOT / 'runtime'}", f"-I{ROOT / 'runtime/gamebanana'}", f"-I{ROOT / 'runtime/core/base'}",
           f"-I{ROOT / 'runtime/platform'}", str(ROOT / "tests/runtime/t_gamebanana.c"),
           *(str(ROOT / "runtime/gamebanana" / s) for s in SOURCES), str(ROOT / "runtime/core/base/sha256.c"),
           "-lpthread", "-o", str(out)]  # fmt: skip
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode and "sanitize" in r.stderr:
        pytest.skip("this compiler has no sanitizers")
    assert r.returncode == 0, r.stderr
    return out


def run(exe: Path, *args, ok=True) -> str:
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1", UBSAN_OPTIONS="print_stacktrace=1")
    r = subprocess.run([str(exe), *map(str, args)], capture_output=True, text=True, env=env, timeout=120)
    if ok:
        assert r.returncode == 0, r.stdout + r.stderr
    return r.stdout


def test_json(exe):
    assert "json ok" in run(exe, "json")


def test_modlist(exe):
    assert "modlist ok" in run(exe, "modlist")


# ---- GameBanana's answers, shaped as the live apiv11 gave them on 08/12/2026 (fields only, made-up values)
def record(i: int, **extra) -> dict:
    r = {"_idRow": 1000 + i, "_sModelName": "Mod", "_sName": f"Mod {i} \u00e9", "_aSubmitter": {"_sName": f"author{i}"},
         "_aRootCategory": {"_sName": "Skins"}, "_nLikeCount": 10 * i, "_nViewCount": 100, "_tsDateAdded": 1700000000,
         "_sVersion": "1.0", "_sInitialVisibility": "show", "_bHasContentRatings": False,
         "_aPreviewMedia": {"_aImages": [{"_sBaseUrl": "https://images.gamebanana.com/img/ss/mods", "_sFile": "a.jpg",
                                           "_sFile220": "220-90_a.jpg"}]}}  # fmt: skip
    r.update(extra)
    return r


def listing(n: int, total: int, per: int = 20) -> dict:
    recs = [record(i) for i in range(n)] + [{"_idRow": 5, "_sModelName": "Tool", "_sName": "not a mod"}]
    return {"_aMetadata": {"_nRecordCount": total, "_bIsComplete": False, "_nPerpage": per}, "_aRecords": recs}


def profile(files: list[dict], game: int = 22152) -> dict:
    return {"_idRow": 4242, "_sName": "Test Mod", "_aGame": {"_idRow": game, "_sName": "Mario Kart World"},
            "_aSubmitter": {"_sName": "tester"}, "_aCategory": {"_sName": "Karts"}, "_sVersion": "2.1",
            "_tsDateModified": 1700000500, "_nDownloadCount": 77, "_nLikeCount": 5, "_sInitialVisibility": "show",
            "_sText": "<p>Line one &amp; more</p><br>Line <b>two</b>",
            "_sLicense": '<a href="https://creativecommons.org/licenses/by-sa/4.0/">CC</a>',
            "_aContentRatings": {"st": "Suggestive Themes"}, "_aFiles": files}  # fmt: skip


def gb_file(fid: int, name: str, data: bytes = b"", scan: str = "clean") -> dict:
    return {"_idRow": fid, "_sFile": name, "_nFilesize": len(data), "_sDownloadUrl": f"https://gamebanana.com/dl/{fid}",
            "_sMd5Checksum": hashlib.md5(data).hexdigest().upper(), "_sAvResult": scan,
            "_sDescription": "the <i>main</i> file"}  # fmt: skip


def test_api_list(exe, tmp_path):
    p = tmp_path / "list.json"
    p.write_text(json.dumps(listing(3, 41)), encoding="utf-8")
    out = run(exe, "api", "list", p)
    assert "ok=1 n=3 page=2 pages=3 total=41" in out
    assert "row 1001|Mod 1 \u00e9|author1|Skins|10|https://images.gamebanana.com/img/ss/mods/220-90_a.jpg|0|show" in out
    assert "not a mod" not in out
    # the search answers with its own page size
    p.write_text(json.dumps(listing(2, 31, per=15)), encoding="utf-8")
    assert "pages=3" in run(exe, "api", "list", p)


@pytest.mark.parametrize("text", ["", "{", '{"_aRecords": 3}', '{"_aRecords": [', "[]", '{"_aRecords":[1,"x",null]}'])
def test_api_list_damaged(exe, tmp_path, text):
    p = tmp_path / "list.json"
    p.write_text(text, encoding="utf-8")
    out = run(exe, "api", "list", p)
    assert ("ok=0" in out) or ("ok=1 n=0" in out)


def test_api_profile(exe, tmp_path):
    p = tmp_path / "profile.json"
    files = [gb_file(1, "a.zip", b"x"), gb_file(2, "b.rar"), gb_file(3, "c.7z", scan="suspicious")]
    p.write_text(json.dumps(profile(files)), encoding="utf-8")
    out = run(exe, "api", "profile", p)
    assert "ok=1 id=4242 name=Test Mod author=tester version=2.1 license=CC BY-SA 4.0 ratings=Suggestive Themes" in out
    assert "text=Line one & more\nLine two" in out
    md5 = hashlib.md5(b"x").hexdigest()
    assert f"file 1|a.zip|1|{md5}|clean|0|https://gamebanana.com/dl/1" in out
    assert "file 2|b.rar|0||clean|1|" not in out  # the md5 of an empty file is still given
    assert "|1|https://gamebanana.com/dl/2" in out and "|2|https://gamebanana.com/dl/3" in out
    # another game's mod is refused; a huge description is cut, not overflowed
    p.write_text(json.dumps(profile(files, game=1)), encoding="utf-8")
    assert "ok=0" in run(exe, "api", "profile", p) and "not a Mario Kart World mod" in run(exe, "api", "profile", p)
    big = profile(files)
    big["_sText"] = "\u00e9" * 300000
    big["_sName"] = "n" * 5000
    p.write_text(json.dumps(big), encoding="utf-8")
    assert "ok=1" in run(exe, "api", "profile", p)


# ---- archives
def make_zip(path: Path, entries: dict, deflate=True) -> Path:
    with zipfile.ZipFile(path, "w", zipfile.ZIP_DEFLATED if deflate else zipfile.ZIP_STORED) as z:
        for name, data in entries.items():
            if isinstance(data, zipfile.ZipInfo):
                z.writestr(data, b"x")
            else:
                z.writestr(zipfile.ZipInfo(name), data if isinstance(data, bytes) else data.encode())
    return path


@pytest.mark.parametrize(
    "entries, roots, compat",
    [
        ({"romfs/System/Resource/a.bin": "1", "romfs/UI/b.txt": "2"}, ["|bare=0|romfs=2"], 0),
        ({"My Mod/romfs/UI/b.txt": "2", "My Mod/readme.txt": "r"}, ["root My Mod|bare=0|romfs=1"], 0),
        (
            {"atmosphere/contents/0100A1A0B12C8000/romfs/UI/x": "1"},
            ["root atmosphere/contents/0100A1A0B12C8000|bare=0|romfs=1"],
            0,
        ),
        ({"Course/c.bin": "1", "UI/u.bin": "2"}, ["root |bare=1|romfs=2"], 0),
        ({"Pack/System/s.bin": "1"}, ["root Pack|bare=1|romfs=1"], 0),
        ({"Mod/exefs/0123.ips": "p", "Mod/exefs/0123.pchtxt": "p"}, ["root Mod|bare=0|romfs=0|exefs=2"], 2),
        ({"Mod/romfs/UI/x": "1", "Mod/exefs/0123.ips": "p"}, ["root Mod|bare=0|romfs=1|exefs=1"], 1),
        ({"Mod/plugin/x.so": "1"}, ["root Mod|bare=0|romfs=0|exefs=0|plugin=1"], 3),
        ({"A/romfs/UI/x": "1", "B/romfs/UI/x": "2"}, ["root A|", "root B|"], 0),
        ({"romfs/UI/x": "1", "__MACOSX/romfs/._x": "m", ".git/romfs/y": "g"}, ["root |bare=0|romfs=1"], 0),
    ],
)
def test_zip_layouts(exe, tmp_path, entries, roots, compat):
    out = run(exe, "zip", make_zip(tmp_path / "m.zip", entries))
    assert "open=0" in out
    for r in roots:
        assert r in out, out
    assert f"roots={len(roots)}" in out
    assert f"compat={compat}" in out


def test_zip_code_only_loose(exe, tmp_path):
    out = run(exe, "zip", make_zip(tmp_path / "m.zip", {"0123ABCD.ips": "p", "readme.txt": "r"}))
    assert "roots=0 loose_code=1" in out and "compat=2" in out


def symlink_entry(name: str) -> zipfile.ZipInfo:
    i = zipfile.ZipInfo(name)
    i.create_system = 3
    i.external_attr = 0o120777 << 16
    return i


@pytest.mark.parametrize(
    "name",
    [
        "../../etc/passwd",
        "romfs/../../x",
        "/data/mkw/eboot.bin",
        "..\\..\\x",
        "romfs\\..\\..\\x",
        "C:/x",
        "a/./b",
        "romfs/UI/\x01x",
        "a:b",
    ],
)
def test_zip_slip_refused(exe, tmp_path, name):
    out = run(exe, "zip", make_zip(tmp_path / "evil.zip", {"romfs/UI/ok": "1", name: "bad"}))
    assert "open=3" in out, out  # GB_ZIP_ERR_UNSAFE


def test_zip_symlink_refused(exe, tmp_path):
    out = run(exe, "zip", make_zip(tmp_path / "link.zip", {"romfs/UI/ok": "1", "l": symlink_entry("romfs/UI/l")}))
    assert "open=3" in out and "symbolic link" in out


def test_zip_not_a_zip(exe, tmp_path):
    p = tmp_path / "x.zip"
    p.write_bytes(b"Rar!\x1a\x07\x00" + b"\0" * 64)
    assert "open=2" in run(exe, "zip", p)
    p.write_bytes(b"")
    assert "open=2" in run(exe, "zip", p)


def test_zip_encrypted_refused(exe, tmp_path):
    p = make_zip(tmp_path / "e.zip", {"romfs/UI/x": "1"}, deflate=False)
    b = bytearray(p.read_bytes())
    cd = b.rfind(b"PK\x01\x02")
    b[cd + 8] |= 1  # the central directory's encrypted flag
    p.write_bytes(bytes(b))
    assert "open=5" in run(exe, "zip", p)


def test_zip_truncated(exe, tmp_path):
    p = make_zip(tmp_path / "t.zip", {"romfs/UI/x": "1" * 5000})
    p.write_bytes(p.read_bytes()[:-30])
    assert "open=2" in run(exe, "zip", p)


# ---- install
def read_manifest(folder: Path) -> list[list[str]]:
    return [ln.split("\t") for ln in (folder / "romfs/manifest.tsv").read_text().splitlines()]


@pytest.mark.parametrize("deflate", [True, False])
def test_install(exe, tmp_path, deflate):
    data = os.urandom(70000) + b"z" * 300000
    entries = {"Fancy/romfs/System/Resource/a.bin": data, "Fancy/romfs/UI/new.txt": "added",
               "Fancy/romfs/manifest.tsv": "stale", "Fancy/exefs/0123.ips": "PATCH"}  # fmt: skip
    mods = tmp_path / "mods"
    mods.mkdir()
    out = run(exe, "install", make_zip(tmp_path / "m.zip", entries, deflate), mods, -1)
    assert "rc=0 compat=1 folder=gb_1234_Fancy_Kart_Deluxe files=2" in out, out
    folder = mods / "gb_1234_Fancy_Kart_Deluxe"
    rows = {r[0]: r for r in read_manifest(folder)}
    assert set(rows) == {"System/Resource/a.bin", "UI/new.txt"}
    assert rows["System/Resource/a.bin"][1:] == [str(len(data)), hashlib.sha256(data).hexdigest(), "a" * 64]
    assert rows["UI/new.txt"][3] == "-"  # not in the game's RomFS: added
    assert (folder / "romfs/System/Resource/a.bin").read_bytes() == data
    assert not (folder / "exefs").exists()  # only the RomFS part is installed
    meta = json.loads((folder / "gb_meta.json").read_text())
    assert meta["id"] == 1234 and meta["file_id"] == 99 and meta["compat"] == "mixed"
    mod = json.loads((folder / "mod.json").read_text())
    assert mod["has_romfs"] and mod["romfs_files"] == 2 and mod["name"] == folder.name
    assert "installed gb_1234_Fancy_Kart_Deluxe|Fancy Kart: Deluxe!|1234|1|1" in out
    assert not (mods / ".gb-staging").exists()  # removed once empty
    # installed again: swapped in place, the old copy gone
    out = run(exe, "install", make_zip(tmp_path / "m2.zip", {"romfs/UI/new.txt": "v2"}), mods, -1)
    assert "rc=0" in out and (folder / "romfs/UI/new.txt").read_text() == "v2"
    assert not (folder / "romfs/System").exists()
    assert not (mods / ".gb-trash").exists()


def test_install_refusals(exe, tmp_path):
    mods = tmp_path / "mods"
    mods.mkdir()
    out = run(exe, "install", make_zip(tmp_path / "c.zip", {"M/exefs/0123.ips": "p"}), mods, -1)
    assert "rc=21 compat=2" in out  # GB_INST_INCOMPATIBLE, code only
    out = run(exe, "install", make_zip(tmp_path / "v.zip", {"A/romfs/UI/x": "1", "B/exefs/1.ips": "2"}), mods, -1)
    assert "rc=20" in out and "variant A|0" in out and "variant B|2" in out
    out = run(exe, "install", tmp_path / "v.zip", mods, 0)
    assert "rc=0" in out
    out = run(exe, "install", make_zip(tmp_path / "case.zip", {"romfs/UI/a.txt": "1", "romfs/ui/A.TXT": "2"}), mods, -1)
    assert "rc=3" in out and "letter case" in out
    out = run(exe, "install", make_zip(tmp_path / "s.zip", {"romfs/UI/a": "1", "../evil": "x"}), mods, -1)
    assert "rc=3" in out
    assert not (tmp_path / "evil").exists()
    assert sorted(p.name for p in mods.iterdir() if not p.name.startswith(".")) == ["gb_1234_Fancy_Kart_Deluxe"]


def test_e2e(exe, tmp_path):
    fixtures, game = tmp_path / "fix", tmp_path / "game"
    fixtures.mkdir()
    (game / "mods").mkdir(parents=True)
    z = make_zip(tmp_path / "mod.zip", {"Test Mod/romfs/UI/x.bin": os.urandom(50000)})
    data = z.read_bytes()
    (fixtures / "mod.zip").write_bytes(data)
    (fixtures / "list.json").write_text(json.dumps(listing(5, 5)), encoding="utf-8")
    (fixtures / "search.json").write_text(json.dumps(listing(1, 1, per=15)), encoding="utf-8")
    (fixtures / "profile.json").write_text(json.dumps(profile([gb_file(77, "mod.zip", data)])), encoding="utf-8")
    out = run(exe, "e2e", fixtures, game)
    assert "install state=2 rc=0 folder=gb_4242_Test_Mod" in out, out
    assert "MODS=Manual,gb_4242_Test_Mod" in out
    assert "md5 refused" in out and "e2e ok" in out
    assert not (game / "mods/gb_4242_Test_Mod").exists()  # removed at the end
    assert not list((game / "mods/.downloads").glob("*.zip"))
