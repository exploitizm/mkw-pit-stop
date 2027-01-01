"""modules.o holds the patch-set table of the generated patches.h: it must be compiled again even when modules.c is the same."""

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "tools/ps5"), str(ROOT / "recomp"), str(ROOT)]
import prepare_ps5  # noqa: E402


def test_modules_object_is_compiled_every_time(tmp_path, monkeypatch):
    log = tmp_path / "log"
    cc = tmp_path / "cc.py"
    cc.write_text(
        "import sys\nfrom pathlib import Path\na = sys.argv\n"
        f"open({str(log)!r}, 'a').write(Path(a[a.index('-c') + 1]).name + '\\n')\n"
        "Path(a[a.index('-o') + 1]).write_text('o')\n"
    )
    src = tmp_path / "generated/main/main_0000.c"
    src.parent.mkdir(parents=True)
    src.write_text("")
    monkeypatch.setattr(prepare_ps5.build, "module_glue", lambda *a: "glue")
    monkeypatch.setattr(prepare_ps5, "read_checked", lambda *a: [("main", 0, 0)])
    layout = {"rt_game_id": "x", "cc_cmd": [sys.executable, str(cc)], "is_zig": False, "sdk_include": None}
    for _ in range(2):
        prepare_ps5.compile_ps5_game(layout, tmp_path, tmp_path, 1)
    assert sorted(log.read_text().split()) == ["main_0000.c", "modules.c", "modules.c"]
