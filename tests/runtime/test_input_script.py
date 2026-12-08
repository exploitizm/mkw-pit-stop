"""runtime/input/input_script.c's built-in phase scripts (MKW_QUICK_RACE), read from the source:

- tt presses A on MenuTimeAttackPre before MenuTimeAttackMain: 1.9.0 waits there for a course's layout (Mario Bros.
  Circuit / Mario Bros. Circuit 2) and without that press the run never left it (#1132: no ReadyRace in 240 s).

Usage: uv run pytest tests/runtime/test_input_script.py
"""

from __future__ import annotations

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "runtime/input/input_script.c"


def script(name: str) -> list[str]:
    """The press lines of `static const char *const NAME[] = {...};`, in order."""
    m = re.search(r"static const char \*const " + name + r"\[\] = \{(.*?)\};", SOURCE.read_text(), re.S)
    assert m, f"{name} not found in {SOURCE}"
    return re.findall(r'"([^"]*)"', m.group(1))


def test_tt_picks_the_course_layout_before_the_time_trial_menu():
    lines = script("quick_tt")
    phases = [line.split("+")[0] for line in lines]
    assert "MenuTimeAttackPre" in phases, lines
    pre = phases.index("MenuTimeAttackPre")
    assert lines[pre].split()[1] == "A"
    assert pre < phases.index("MenuTimeAttackMain")
