#!/usr/bin/env python3
# Copyright 2026 the azahar-rf-plus-cocoon contributors
# Licensed under GPLv3 or any later version.

"""Prints the version of the next release, and nothing else.

The number is tied to the upstream version that the merged tree carries (cocoon/upstream-version.txt):

  * a new upstream version wins: upstream 1.0.4 after 1.0.3 gives 1.0.4;
  * a second build of the same upstream version gets the next letter: 1.0.3, 1.0.3a, 1.0.3b.

The letters keep the order with the in-app updater, which parses X.Y.Z plus one optional letter.
Every tag in this repository is read, so an old tag is never reused.
"""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
PATTERN = re.compile(r"(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)([a-z]?)")


def parse(text: str) -> tuple[int, int, int, str]:
    match = PATTERN.fullmatch(text.strip())
    if not match:
        raise SystemExit(f"cocoon-version: {text!r} is not a version")
    return int(match.group(1)), int(match.group(2)), int(match.group(3)), match.group(4)


def tags() -> list[str]:
    out = subprocess.run(
        ["git", "tag", "-l", "gp-v*"], cwd=ROOT, capture_output=True, text=True, check=True
    )
    found = []
    for line in out.stdout.split():
        name = line.removeprefix("gp-v")
        if PATTERN.fullmatch(name):
            found.append(name)
    return found


def main() -> None:
    base_text = (ROOT / "cocoon/upstream-version.txt").read_text(encoding="utf-8").strip()
    base = parse(base_text)

    known = sorted(tags(), key=parse)
    if not known:
        print(base_text)
        return

    newest_text = known[-1]
    newest = parse(newest_text)
    if base[:3] > newest[:3]:
        print(base_text)
        return
    if base[:3] == newest[:3]:
        letter = newest[3]
        nxt = "a" if not letter else chr(ord(letter) + 1)
        if nxt > "z":
            raise SystemExit(
                f"cocoon-version: no letter left after {newest_text}; bump the version by hand"
            )
        print(f"{base_text}{nxt}")
        return

    letter = newest[3]
    nxt = "a" if not letter else chr(ord(letter) + 1)
    if nxt > "z":
        raise SystemExit(f"cocoon-version: no letter left after {newest_text}")
    print(f"{newest_text}{nxt}")


if __name__ == "__main__":
    main()
