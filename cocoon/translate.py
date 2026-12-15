#!/usr/bin/env python3
# Copyright 2026 the azahar-rf-plus-cocoon contributors
# Licensed under GPLv3 or any later version.

"""Translates a release notes file from Chinese to English with DeepL.

Usage: translate.py <input.md> <output.md>

The key is read from DEEPL_API_KEY. A key that ends with ":fx" is a DeepL API Free key and uses
the free endpoint; any other key uses the paid endpoint. Exit codes:

  0  the output file is written
  3  DEEPL_API_KEY is not set, or it is the placeholder from the setup instructions
  4  DeepL refused the request or the network failed

Fenced code blocks, inline code, link targets and checksum-looking text are copied as they are.
"""

from __future__ import annotations

import json
import os
import re
import sys
import urllib.error
import urllib.request
from pathlib import Path

MAX_CHARS_PER_REQUEST = 25000
MAX_TEXTS_PER_REQUEST = 40


def endpoint(key: str) -> str:
    if key.endswith(":fx"):
        return "https://api-free.deepl.com/v2/translate"
    return "https://api.deepl.com/v2/translate"


def keep_untouched(segment: str) -> bool:
    stripped = segment.strip()
    if not stripped:
        return True
    if stripped.startswith("```") or stripped.startswith("    "):
        return True
    if re.fullmatch(r"[0-9a-fA-F]{32,}", stripped):
        return True
    return False


def split_blocks(text: str) -> list[str]:
    """Splits on fenced code blocks and blank lines, keeping every separator."""
    parts: list[str] = []
    fence = re.compile(r"^```.*?^```[^\n]*\n?", re.MULTILINE | re.DOTALL)
    pos = 0
    for match in fence.finditer(text):
        parts.extend(re.split(r"(\n{2,})", text[pos:match.start()]))
        parts.append(match.group(0))
        pos = match.end()
    parts.extend(re.split(r"(\n{2,})", text[pos:]))
    return parts


def translate_batch(key: str, texts: list[str]) -> list[str]:
    payload = {
        "text": texts,
        "source_lang": "ZH",
        "target_lang": "EN-US",
        "preserve_formatting": True,
    }
    request = urllib.request.Request(
        endpoint(key),
        data=json.dumps(payload).encode("utf-8"),
        headers={
            "Authorization": f"DeepL-Auth-Key {key}",
            "Content-Type": "application/json",
        },
    )
    with urllib.request.urlopen(request, timeout=120) as response:
        data = json.load(response)
    out = [item["text"] for item in data.get("translations", [])]
    if len(out) != len(texts):
        raise RuntimeError(f"DeepL returned {len(out)} texts for {len(texts)} inputs")
    return out


def main() -> int:
    if len(sys.argv) != 3:
        print(__doc__, file=sys.stderr)
        return 2
    source = Path(sys.argv[1])
    target = Path(sys.argv[2])
    key = os.environ.get("DEEPL_API_KEY", "").strip()
    if not key or key.startswith("REPLACE"):
        print("translate: DEEPL_API_KEY is not set", file=sys.stderr)
        return 3

    parts = split_blocks(source.read_text(encoding="utf-8"))
    result: list[str] = list(parts)
    pending: list[int] = []

    def flush() -> None:
        nonlocal pending
        if not pending:
            return
        english = translate_batch(key, [parts[i] for i in pending])
        for i, text in zip(pending, english):
            result[i] = text
        pending = []

    size = 0
    for i, part in enumerate(parts):
        if keep_untouched(part):
            continue
        if size + len(part) > MAX_CHARS_PER_REQUEST or len(pending) >= MAX_TEXTS_PER_REQUEST:
            flush()
            size = 0
        pending.append(i)
        size += len(part)
    flush()

    target.write_text("".join(result), encoding="utf-8")
    print(f"translate: wrote {target}")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except urllib.error.HTTPError as error:
        body = error.read().decode("utf-8", "replace")[:500]
        print(f"translate: DeepL answered {error.code}: {body}", file=sys.stderr)
        raise SystemExit(4)
    except (urllib.error.URLError, OSError, RuntimeError) as error:
        print(f"translate: {error}", file=sys.stderr)
        raise SystemExit(4)
