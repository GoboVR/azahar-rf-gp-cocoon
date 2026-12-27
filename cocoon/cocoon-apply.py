#!/usr/bin/env python3
# Copyright 2026 the azahar-rf-gp-cocoon contributors
# Licensed under GPLv3 or any later version. See LICENSE.txt.

"""Applies the Cocoon changes on top of Azahar-RF-GP.

Run it from the root of the repository, after every merge of the upstream commits and before
the build. It does one thing per file, it is safe to run twice, and it stops with an error when
a line it needs has changed upstream. A failed patch must stop the build: a silently wrong APK is
worse than no APK.

It makes these changes:

  1. build.gradle.kts   applicationId of the vanilla flavor -> org.azahar_emu.azahar.
                        That is the package of Azahar, so Cocoon lists this build as
                        "Azahar (New)" and can start games with it.
  2. build.gradle.kts   versionName -> "$COCOON_VERSION-gp-cocoon", taken from the environment.
                        The in-app updater reads the number before "-gp-" and compares it with
                        the tags of this repository, so the workflow sets it at build time.
                        Upstream 1.1.3 builds versionName from the `gpVersion` variable instead
                        of a quoted literal; both forms are handled.
  3. GpReleases.kt      the release repository -> this repository. The app then looks for its
                        own updates here, not at Azahar-RF-GP, whose APK has another package
                        name and another signature and would fail to install.
  4. tools/rf-plus/tests/GpReleasesTest.kt   the same repository change, so the test still
                        matches the code.
  5. README.md   copied from cocoon/README.md, which upstream never touches, so it cannot
                        conflict during a merge. The upstream workflows are removed: their jobs
                        belong to the upstream repository. .github/workflows/cocoon-sync.yml stays.
  6. cocoon/upstream-version.txt   the version number that GP's build.gradle.kts carries, so the
                        release workflow knows which upstream version this tree is.
  7. build.gradle.kts   -DENABLE_TESTS=OFF in the Android CMake arguments. The Android test
                        executable links the core without the Android frontend, so symbols
                        like AndroidSession and UiHd::DrawGlyphs are undefined there. The
                        fork only needs the APK, not the tests.
"""

from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
COCOON = ROOT / "cocoon"

UPSTREAM_OWNER = "BaruaBee"
UPSTREAM_REPO = "Azahar-RF-GP"
OUR_REPO = "GoboVR/azahar-rf-gp-cocoon"
# The repository had this name before 2026-12-15. A tree that was patched then still carries it,
# so replace it too and the script stays idempotent across the rename.
LEGACY_REPOS = ("GoboVR/azahar-rf-plus-cocoon",)
COCOON_PACKAGE = "org.azahar_emu.azahar"

GRADLE = ROOT / "src/android/app/build.gradle.kts"
RELEASES = ROOT / "src/android/app/src/main/java/org/citra/citra_emu/features/updatechecker/GpReleases.kt"
RELEASES_TEST = ROOT / "tools/rf-plus/tests/GpReleasesTest.kt"

changed: list[str] = []


def fail(message: str) -> None:
    print(f"cocoon-apply: ERROR: {message}", file=sys.stderr)
    raise SystemExit(1)


def write(path: Path, text: str) -> None:
    if not path.exists():
        fail(f"{path.relative_to(ROOT)} is missing")
    old = path.read_text(encoding="utf-8")
    if old == text:
        return
    path.write_text(text, encoding="utf-8")
    changed.append(str(path.relative_to(ROOT)))


def patch_gradle() -> None:
    text = GRADLE.read_text(encoding="utf-8")
    original = text

    # 1. The package name. Cocoon matches emulators by package name only.
    flavor = re.search(
        r'register\("vanilla"\)\s*\{\s*\n(?:.*\n)*?\s*applicationId = .*\n', text
    )
    if not flavor:
        fail("build.gradle.kts: the vanilla flavor block was not found")

    block = flavor.group(0)
    if f'applicationId = "{COCOON_PACKAGE}"' not in block:
        block_new = re.sub(
            r"\n(\s*)applicationId = .*\n",
            (
                "\n\\1// Cocoon starts a game by package name. This is Azahar's own id, which Cocoon\n"
                "\\1// lists as \"Azahar (New)\". Azahar must be uninstalled before this build is\n"
                "\\1// installed, because the two APKs have different signing keys.\n"
                f'\\1applicationId = "{COCOON_PACKAGE}"\n'
            ),
            block,
            count=1,
        )
        text = text.replace(block, block_new, 1)

    # 2. The version name. GP writes "1.0.3-gp-<upstream sha>"; the updater compares the part
    #    before "-gp-" with the release tags of this repository. Up to 1.1.2, versionName was a
    #    quoted literal; from 1.1.3 it is built from the gpVersion variable instead.
    version_line = re.search(r'^(\s*)versionName = "(.+)"\s*$', text, re.MULTILINE)
    if version_line:
        value = version_line.group(2)
        if "COCOON_VERSION" in value:
            # Already patched by an earlier run: the upstream number is the fallback inside it.
            fallback = re.search(r'\?: "(\d+\.\d+\.\d+[a-z]?)"', value)
            if not fallback:
                fail("build.gradle.kts: the patched versionName line is not in the expected form")
            upstream_version = fallback.group(1)
        else:
            upstream_version = value.split("-gp-")[0].strip()
    else:
        version_line = re.search(
            r'^(\s*)versionName = gpVersion(?:\s*\+.*)?\s*$', text, re.MULTILINE
        )
        if not version_line:
            fail("build.gradle.kts: the versionName line was not found")
        gp_version = re.search(r'^\s*val gpVersion = "(.+)"\s*$', text, re.MULTILINE)
        if not gp_version:
            fail("build.gradle.kts: the gpVersion line was not found")
        value = gp_version.group(1)
        upstream_version = value.split("-gp-")[0].strip()
    if not re.fullmatch(r"\d+\.\d+\.\d+[a-z]?", upstream_version):
        fail(
            "build.gradle.kts: the upstream versionName "
            f"{value!r} is not in the X.Y.Z form the updater parses"
        )

    expression = (
        f'versionName = "${{System.getenv("COCOON_VERSION") ?: '
        f'"{upstream_version}"}}-gp-cocoon"'
    )
    if expression not in text:
        wanted = (
            f'{version_line.group(1)}// Set by the cocoon release workflow. Without it, a local build gets\n'
            f"{version_line.group(1)}// the upstream version above.\n"
            f"{version_line.group(1)}{expression}"
        )
        text = text.replace(version_line.group(0), wanted, 1)

    if text != original:
        write(GRADLE, text)

    (COCOON / "upstream-version.txt").write_text(upstream_version + "\n", encoding="utf-8")


def patch_android_tests() -> None:
    text = GRADLE.read_text(encoding="utf-8")
    if '"-DENABLE_TESTS=OFF"' in text:
        return
    match = re.search(r'(\n([ \t]*)"-DENABLE_OPENGL=OFF",?[ \t]*\n)([ \t]*\))', text)
    if not match:
        fail("build.gradle.kts: the Android CMake arguments block (ENABLE_OPENGL=OFF) was not found")
    indent = match.group(2)
    block = (
        f'\n{indent}"-DENABLE_OPENGL=OFF",\n'
        f'{indent}// Cocoon: the Android test executable does not link the Android frontend code,\n'
        f'{indent}// so the core symbols it needs are undefined. Build only the app.\n'
        f'{indent}"-DENABLE_TESTS=OFF"\n'
        f'{match.group(3)}'
    )
    write(GRADLE, text[:match.start()] + block + text[match.end():])


def patch_repository(path: Path) -> None:
    if not path.exists():
        print(f"cocoon-apply: note: {path.relative_to(ROOT)} is gone upstream, skipping")
        return
    text = path.read_text(encoding="utf-8")
    new = text.replace(f"{UPSTREAM_OWNER}/{UPSTREAM_REPO}", OUR_REPO)
    for legacy in LEGACY_REPOS:
        new = new.replace(legacy, OUR_REPO)
    if new != text:
        write(path, new)


def copy_overlay() -> None:
    readme = COCOON / "README.md"
    if not readme.exists():
        fail("cocoon/README.md is missing")
    target = ROOT / "README.md"
    if not target.exists() or target.read_text(encoding="utf-8") != readme.read_text(encoding="utf-8"):
        shutil.copyfile(readme, target)
        changed.append("README.md")

    # The upstream workflows belong to the upstream repository: remove them, keep our own.
    workflows = ROOT / ".github/workflows"
    if not workflows.is_dir():
        fail(".github/workflows is missing")
    for path in sorted(workflows.iterdir()):
        if path.name == "cocoon-sync.yml":
            continue
        if path.is_dir():
            shutil.rmtree(path)
        else:
            path.unlink()
        changed.append(f".github/workflows/{path.name} (removed)")


def report() -> None:
    if not changed:
        print("cocoon-apply: nothing to change, the tree already has the cocoon changes")
        return
    print("cocoon-apply: changed " + ", ".join(sorted(set(changed))))
    if (ROOT / ".git").exists():
        subprocess.run(["git", "status", "--short"], cwd=ROOT, check=False)


def main() -> None:
    patch_gradle()
    patch_android_tests()
    patch_repository(RELEASES)
    patch_repository(RELEASES_TEST)
    copy_overlay()
    report()


if __name__ == "__main__":
    main()
