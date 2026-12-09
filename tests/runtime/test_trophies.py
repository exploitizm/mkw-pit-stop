"""The trophy engine (runtime/trophies), built on the host from its own folder alone and run by
tests/runtime/t_trophies.c under ASan+UBSan and under TSan, plus mutated copies that must fail.

Why: trophies are meant to be reused by other ports, so the folder must build with nothing of this game (only
-I runtime/trophies), and their calls sit on the game's threads, so idempotency, the clamp and the Platinum must hold
under racing threads without a lock. What it checks is listed at the top of t_trophies.c (instant and progressive
unlocks, the auto-Platinum, the save's round trip, unknown ids kept, corrupt files moved aside, the debounce, the
spacing, 8 racing threads, the PS5 request's 3120 bytes and text with a stubbed libkernel call, the sceNotificationSend
toast with a stubbed libSceNotification: system user, payload, icon forms, the kernel's toast after a refusal, logged
once and never retried, the overlay only when both refuse, the badges). Here too: every sceNotificationSend payload
parses as JSON and a title full of quotes, backslashes and control characters comes back exactly; the badges decode as
PNG (zlib, CRC); the size check of the PS5 request stops the build when the layout changes. Negative controls, each a
copy with one thing broken, must fail: idempotency, the auto-Platinum, the progress clamp, keeping unknown ids, the
refusal latch, the kernel fallback, the JSON escaping, the request's size. The trophy companion payload
(tools/ps5/trophy_companion.c), built for the host with its sceNotificationSend recorded, runs on a loopback port: the
harness built as a title is (no PS5_TROPHY_RICH) sends every toast through it, a refusal falls back and latches, the
probe's five forms pass, and with nothing listening the kernel's toast is used without latching (a companion started
later gets the next one; a copy that latches on absence must fail); its protocol answers ping, refuses junk and an
oversized line, and ends on exit.

Run: uv run --with pytest pytest tests/runtime/test_trophies.py
"""

import json
import shutil
import socket
import struct
import subprocess
import sys
import zlib
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
TROPHIES = ROOT / "runtime/trophies"
HARNESS = ROOT / "tests/runtime/t_trophies.c"
COMPANION = ROOT / "tools/ps5/trophy_companion.c"
SOURCES = ["trophy_engine.c", "trophy_store.c", "trophy_icons.c", "ps5_trophy_notify.c"]

# (name, file, [(text in the file, its broken replacement)])
BROKEN = [
    ("noidempotency", "trophy_engine.c", [
        ("if (atomic_load_explicit(&E.unlocked[i], memory_order_relaxed)) return;   // the fast path: already unlocked",
         ""),
        ("if (atomic_exchange_explicit(&E.unlocked[i], 1, memory_order_acq_rel)) return;   // another caller won",
         "atomic_store_explicit(&E.unlocked[i], 1, memory_order_release);"),
    ]),
    ("noplatinum", "trophy_engine.c", [
        ("atomic_fetch_sub_explicit(&E.locked_left, 1, memory_order_acq_rel) == 1) unlock_platinums();",
         "atomic_fetch_sub_explicit(&E.locked_left, 1, memory_order_acq_rel) == 0) unlock_platinums();"),
    ]),
    ("noclamp", "trophy_engine.c", [
        ("next = old >= d->target || delta >= d->target - old ? d->target : old + delta;", "next = old + delta;"),
    ]),
    ("nokeep", "trophy_engine.c", [
        ("if (E.kept && e->raw && !dup) E.kept[E.n_kept++] = *e, e->raw = NULL;", "(void)dup;"),
    ]),
    ("nolatch", "ps5_trophy_notify.c", [
        ("if (how == RICH_ANSWERED) rich_off = 1;", "(void)rich_off;"),
    ]),
    ("nofallback", "ps5_trophy_notify.c", [
        ("if (how == RICH_ANSWERED && rc == 0) return 0;", "if (how == RICH_ANSWERED) return rc;"),
    ]),
]  # fmt: skip
# the JSON escaping: the harness may pass, but the payloads must not parse (test_trophies_negative_control_escape)
ESCAPE_BREAK = ("ps5_trophy_notify.c", """if (ch == '"' || ch == '\\\\') e[0]""", """if (0) e[0]""")
SIZE_BREAK = ("ps5_trophy_notify.h", "    char unk[1024];\n", "    char unk[1020];\n")


def _cc():
    for c in ("clang", "cc", "gcc"):
        if shutil.which(c):
            return c
    return None


def _copy(tmp_path, edits=()):
    """The folder copied alone (nothing else on the include path), with edits applied: (file, good, bad)."""
    src = tmp_path / "trophies"
    shutil.copytree(TROPHIES, src)
    for file, good, bad in edits:
        p = src / file
        text = p.read_text(encoding="utf-8")
        assert text.count(good) == 1, f"{file}: the source changed, update the control: {good!r}"
        p.write_text(text.replace(good, bad), encoding="utf-8")
    return src


def _build(tmp_path, cc, src, sanitize, extra=("-DPS5_TROPHY_RICH",)):
    exe = tmp_path / f"t_trophies_{sanitize.split(',')[0]}{'_'.join(('', *extra)).replace('-', '')}"
    cmd = [cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wshadow",
           f"-fsanitize={sanitize}", "-fno-sanitize-recover=all", *extra, "-I", str(src), str(HARNESS),
           *(str(src / f) for f in SOURCES), "-o", str(exe), "-lpthread"]  # fmt: skip
    return exe, subprocess.run(cmd, capture_output=True, text=True)


def _run(exe, tmp_path):
    data = tmp_path / "data"
    data.mkdir(exist_ok=True)
    return subprocess.run([str(exe), str(data)], capture_output=True, text=True, timeout=600), data


pytestmark = pytest.mark.skipif(sys.platform == "win32", reason="POSIX and sanitizers")


def _need_cc():
    cc = _cc()
    if not cc:
        pytest.skip("no C compiler")
    return cc


def _png_ok(path):
    """A badge: signature, IHDR 8-bit RGBA, every chunk's CRC, the IDAT inflating to the rows."""
    b = path.read_bytes()
    assert b[:8] == b"\x89PNG\r\n\x1a\n"
    pos, idat, size = 8, b"", None
    while pos < len(b):
        (n,) = struct.unpack(">I", b[pos : pos + 4])
        kind, data = b[pos + 4 : pos + 8], b[pos + 8 : pos + 8 + n]
        (crc,) = struct.unpack(">I", b[pos + 8 + n : pos + 12 + n])
        assert zlib.crc32(kind + data) == crc, kind
        if kind == b"IHDR":
            w, h, depth, colour = struct.unpack(">IIBB", data[:10])
            assert depth == 8 and colour == 6
            size = (w, h)
        elif kind == b"IDAT":
            idat += data
        pos += 12 + n
    raw = zlib.decompress(idat)
    w, h = size
    assert len(raw) == h * (w * 4 + 1)
    centre = (h // 2) * (w * 4 + 1) + 1 + (w // 2) * 4
    assert raw[centre + 3] == 255, "the centre is opaque"
    assert raw[1 + 3] == 0, "the corner is transparent"


@pytest.mark.parametrize("sanitize", ["address,undefined", "thread"])
def test_trophies(tmp_path, sanitize):
    cc = _need_cc()
    src = _copy(tmp_path)
    exe, r = _build(tmp_path, cc, src, sanitize)
    assert r.returncode == 0, r.stderr
    r, data = _run(exe, tmp_path)
    assert r.returncode == 0 and r.stdout.strip().endswith("ok"), r.stdout + r.stderr
    for grade in ("bronze", "silver", "gold", "platinum"):
        _png_ok(data / "icons/sub" / f"{grade}.png")
    _payloads_ok(data)


def test_trophies_without_libscenotification(tmp_path):
    """Built as a PS5 title is (no PS5_TROPHY_RICH, no sceNotificationSend): the kernel's toast, logged once."""
    cc = _need_cc()
    src = _copy(tmp_path)
    exe, r = _build(tmp_path, cc, src, "address,undefined", ("-DT_NO_RICH",))
    assert r.returncode == 0, r.stderr
    r, data = _run(exe, tmp_path)
    assert r.returncode == 0 and r.stdout.strip().endswith("ok"), r.stdout + r.stderr
    assert not list(data.glob("rich-*.json"))


def _free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def _line(port, text):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
        s.sendall(text)
        return s.makefile("rb").readline().decode().strip()


def _companion_run(tmp_path, cc, src):
    """The harness as a title (no PS5_TROPHY_RICH) against nothing, then against the host-built companion."""
    exe, r = _build(tmp_path, cc, src, "address,undefined", ("-DT_NO_RICH",))
    assert r.returncode == 0, r.stderr
    data = tmp_path / "data"
    data.mkdir(exist_ok=True)
    port = _free_port()
    absent = subprocess.run([str(exe), str(data), str(port), "absent"], capture_output=True, text=True, timeout=120)
    comp = tmp_path / "companion"
    r = subprocess.run([cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-DCOMPANION_HOST_TEST", str(COMPANION), "-o",
                        str(comp)], capture_output=True, text=True)  # fmt: skip
    assert r.returncode == 0, r.stderr
    port, records = _free_port(), tmp_path / "records.txt"
    proc = subprocess.Popen([str(comp), str(port), str(records)], stdout=subprocess.PIPE, text=True)
    try:
        assert proc.stdout.readline().strip() == "listening"
        run = subprocess.run([str(exe), str(data), str(port), str(records)], capture_output=True, text=True,
                             timeout=120)  # fmt: skip
        protocol = [_line(port, b"ping\n"), _line(port, b"nonsense\n"), _line(port, b"toast " + b"x" * 20000 + b"\n")]
        assert _line(port, b"exit\n") == "ok bye"
        proc.wait(timeout=10)
    finally:
        proc.kill()
    return absent, run, protocol, records


def test_trophies_companion(tmp_path):
    cc = _need_cc()
    absent, run, protocol, records = _companion_run(tmp_path, cc, _copy(tmp_path))
    assert absent.returncode == 0 and absent.stdout.strip().endswith("ok"), absent.stdout + absent.stderr
    assert run.returncode == 0 and run.stdout.strip().endswith("ok"), run.stdout + run.stderr
    assert protocol[0] == "ok trophy-companion 1" and protocol[1].startswith("err") and protocol[2].startswith("err")
    lines = records.read_text(encoding="utf-8").splitlines()
    assert len(lines) >= 8, lines
    for line in lines:
        user, logged, payload = line.split(" ", 2)
        assert (user, logged) == ("254", "1")
        assert json.loads(payload)["rawData"]["viewData"]["message"]["body"]
    trophy = [json.loads(x.split(" ", 2)[2]) for x in lines if "InteractiveToastTrophy" in x]
    assert trophy and trophy[0]["rawData"]["channelType"] == "Trophies"
    assert trophy[0]["rawData"]["viewData"]["message"]["body"].startswith("\uf8e1")


def test_trophies_companion_negative_control_latch(tmp_path):
    """A copy that gives up on the companion for good when it is absent once must fail the absent run."""
    cc = _need_cc()
    src = _copy(tmp_path, [("ps5_trophy_notify.c", "if (how == RICH_ANSWERED) rich_off = 1;", "rich_off = 1;")])
    absent, _, _, _ = _companion_run(tmp_path, cc, src)
    assert absent.returncode != 0 and "FAILED" in absent.stdout, absent.stdout + absent.stderr


def _payloads_ok(data):
    """Every sceNotificationSend payload parses; the second (t_trophies.c's odd title) comes back exactly."""
    files = sorted(data.glob("rich-*.json"), key=lambda f: int(f.stem.split("-")[1]))
    assert len(files) >= 10, [f.name for f in files]
    docs = [json.loads(f.read_text(encoding="utf-8")) for f in files]
    for d in docs:
        raw = d["rawData"]
        assert raw["viewTemplateType"] in ("InteractiveToastTemplateB", "InteractiveToastTrophy")
        assert raw["viewData"]["message"]["body"]
        assert d["localNotificationId"]
        if raw["viewTemplateType"] == "InteractiveToastTemplateB":
            assert raw["platformViews"]["previewDisabled"]["viewData"]["message"]["body"]
    odd = docs[1]["rawData"]["viewData"]
    assert odd["message"]["body"] == 'Say "hi" \\ now\ttab', odd
    assert odd["subMessage"]["body"] == "Silver Trophy \u00b7 line\nbreak", odd
    assert "icon" not in docs[1]["rawData"]["viewData"] or docs[1]["rawData"]["viewData"]["icon"]["type"] == "Url"


def test_trophies_standalone_objects(tmp_path):
    """Each file of the folder compiles with only the folder on the include path and strict warnings, as C11."""
    cc = _need_cc()
    src = _copy(tmp_path)
    for f in SOURCES:
        for rich in ([], ["-DPS5_TROPHY_RICH"]):
            cmd = [cc, "-std=c11", "-Wall", "-Wextra", "-Wpedantic", "-Werror", *rich, "-I", str(src),
                   "-c", str(src / f), "-o", str(tmp_path / (f + ".o"))]  # fmt: skip
            r = subprocess.run(cmd, capture_output=True, text=True)
            assert r.returncode == 0, f + " " + " ".join(rich) + ": " + r.stderr


@pytest.mark.parametrize("name,file,edits", BROKEN, ids=[b[0] for b in BROKEN])
def test_trophies_negative_control(tmp_path, name, file, edits):
    cc = _need_cc()
    src = _copy(tmp_path, [(file, good, bad) for good, bad in edits])
    exe, r = _build(tmp_path, cc, src, "address,undefined")
    assert r.returncode == 0, r.stderr
    r, _ = _run(exe, tmp_path)
    assert r.returncode != 0 and "FAILED" in r.stdout, f"{name} passed: " + r.stdout + r.stderr


def test_trophies_negative_control_escape(tmp_path):
    cc = _need_cc()
    src = _copy(tmp_path, [ESCAPE_BREAK])
    exe, r = _build(tmp_path, cc, src, "address,undefined")
    assert r.returncode == 0, r.stderr
    _, data = _run(exe, tmp_path)
    with pytest.raises((json.JSONDecodeError, AssertionError, KeyError)):
        _payloads_ok(data)


def test_trophies_negative_control_request_size(tmp_path):
    cc = _need_cc()
    src = _copy(tmp_path, [SIZE_BREAK])
    _, r = _build(tmp_path, cc, src, "address,undefined")
    assert r.returncode != 0 and "3120" in r.stderr, "a request of another size built"


# ---- Mario Kart World's triggers (runtime/core/boot/mkw_trophies.c) on the real engine: t_mkw_trophies.c, one
# scenario per process. T-049 (09/12/2026, 1.9.0): a Knockout Tour bench unlocked Grand Prix Rookie (the rally's
# EdEmblem_SV01_00 movie taken for a cup's) and Open Road (the title's world scene after the rally taken for free roam).

ADAPTER = ROOT / "runtime/core/boot/mkw_trophies.c"
ADAPTER_HARNESS = ROOT / "tests/runtime/t_mkw_trophies.c"
SCENARIOS = ["ko", "ko_twice", "gp", "ko_then_gp", "gp_then_ko", "rally_emblem_by_name", "free_roam",
             "free_roam_left", "free_roam_short", "off"]  # fmt: skip
# the game's headers the adapter includes, cut to what it calls (the harness defines them)
STUBS = {
    "cfg.h": "#pragma once\nconst char *cfg_get(const char *name);\nconst char *cfg_value(const char *name);\n",
    "host.h": "#pragma once\n#include <stdint.h>\nvoid rt_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));\n"
    "typedef struct { const char *exefs, *romfs, *profile; } RtConfig;\nconst RtConfig *rt_config(void);\n"
    "int ov_split_players(void);\n",
    "menu.h": "#pragma once\nvoid menu_notice(const char *text, int seconds);\n",
    "platform/platform.h": "#pragma once\n#include <stddef.h>\n#include <stdint.h>\ntypedef void (*PlatThreadFn)(void *arg);\n"
    "int plat_thread_spawn(PlatThreadFn fn, void *arg, const char *name, size_t stack);\n"
    "uint64_t plat_now_ns(void);\nvoid plat_sleep_ms(uint32_t ms);\n",
}
# (name, [(text in mkw_trophies.c, its broken replacement)], the scenario that must then fail)
ADAPTER_BROKEN = [
    ("emblem_always_cup", [("            if (!rally_end) {", "            if ((void)rally_end, 1) {")], "ko"),
    ("emblem_mode_only", [("(rally[0] && strlen(rally)", "(0 && rally[0] && strlen(rally)")], "rally_emblem_by_name"),
    ("free_roam_at_once", [("#define FREE_ROAM_NS (10ull * 1000000000ull)", "#define FREE_ROAM_NS 0ull")], "ko"),
    ("free_roam_on_leave_only", [("    free_roam_check(0);   // free roam's time", "    (void)0;   // free roam's time")],
     "free_roam"),
]  # fmt: skip


def _adapter_build(tmp_path, cc, edits=()):
    stub = tmp_path / "stub"
    for rel, text in STUBS.items():
        (stub / rel).parent.mkdir(parents=True, exist_ok=True)
        (stub / rel).write_text(text, encoding="utf-8")
    boot = tmp_path / "boot"
    boot.mkdir(exist_ok=True)
    src = ADAPTER.read_text(encoding="utf-8")
    for good, bad in edits:
        assert src.count(good) == 1, f"mkw_trophies.c changed, update the control: {good!r}"
        src = src.replace(good, bad)
    (boot / "mkw_trophies.c").write_text(src, encoding="utf-8")
    shutil.copy(ADAPTER.with_suffix(".h"), boot / "mkw_trophies.h")
    exe = tmp_path / "t_mkw_trophies"
    cmd = [cc, "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wshadow", "-fsanitize=address,undefined",
           "-fno-sanitize-recover=all", "-I", str(boot), "-I", str(stub), "-I", str(TROPHIES), str(ADAPTER_HARNESS),
           str(boot / "mkw_trophies.c"), *(str(TROPHIES / f) for f in SOURCES[:3]), "-o", str(exe), "-lpthread"]  # fmt: skip
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return exe


def _adapter_run(exe, tmp_path, scenario):
    profile = tmp_path / f"profile-{scenario}"
    profile.mkdir()
    return subprocess.run([str(exe), str(profile), scenario], capture_output=True, text=True, timeout=120)


def test_mkw_trophies_triggers(tmp_path):
    exe = _adapter_build(tmp_path, _need_cc())
    for scenario in SCENARIOS:
        r = _adapter_run(exe, tmp_path, scenario)
        assert r.returncode == 0 and r.stdout.strip().endswith("ok"), scenario + ": " + r.stdout + r.stderr


@pytest.mark.parametrize("name,edits,scenario", ADAPTER_BROKEN, ids=[b[0] for b in ADAPTER_BROKEN])
def test_mkw_trophies_negative_control(tmp_path, name, edits, scenario):
    """Each copy breaks one rule; some scenario must fail (the named one when given)."""
    exe = _adapter_build(tmp_path, _need_cc(), edits)
    runs = {s: _adapter_run(exe, tmp_path, s) for s in ([scenario] if scenario else SCENARIOS)}
    failed = [s for s, r in runs.items() if r.returncode != 0 and "FAILED" in r.stdout]
    assert failed, f"{name} passed every scenario"
