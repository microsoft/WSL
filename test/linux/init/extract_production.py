#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Extract the CreateLoginSession() definition verbatim from src/linux/init/config.cpp.

The regression test (LoginSessionTests.cpp) compiles the PRODUCTION implementation
text (not a hand-copied model) against its dependency shims:

    python3 extract_production.py src/linux/init/config.cpp \
        test/linux/init/production_CreateLoginSession.inc

The fragment is the whole definition, unchanged byte for byte: from the signature
line through the closing brace of the function-try-block's catch(...) handler.
"""
import sys
from pathlib import Path


def _skip_ws_comments(text: str, i: int) -> int:
    n = len(text)
    while i < n:
        if text[i].isspace():
            i += 1
        elif text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j + 1
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            if j < 0:
                raise SystemExit("unterminated comment while extracting CreateLoginSession")
            i = j + 2
        else:
            break
    return i


def _scan_balanced(text: str, i: int, open_ch: str, close_ch: str) -> int:
    """i points at open_ch; return index just after the matching close_ch.

    Skips // comments, /* */ comments, and string/char literals.
    """
    if text[i] != open_ch:
        raise SystemExit(f"expected {open_ch!r} at offset {i}")
    depth = 0
    n = len(text)
    while i < n:
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j + 1
            continue
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            if j < 0:
                raise SystemExit("unterminated comment while extracting CreateLoginSession")
            i = j + 2
            continue
        c = text[i]
        if c in "\"'":
            quote = c
            i += 1
            while i < n and text[i] != quote:
                i += 2 if text[i] == "\\" else 1
            i += 1
            continue
        if c == open_ch:
            depth += 1
        elif c == close_ch:
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    raise SystemExit(f"unbalanced {open_ch}{close_ch} while extracting CreateLoginSession")


def _upto_first_char(text: str, i: int, target: str) -> int:
    """Advance over whitespace/comments up to target; return index of target."""
    i = _skip_ws_comments(text, i)
    if i >= len(text) or text[i] != target:
        raise SystemExit(f"expected {target!r} while extracting CreateLoginSession")
    return i


def extract(config_path: Path) -> str:
    text = config_path.read_text(encoding="utf-8").replace("\r\n", "\n")
    marker = "bool CreateLoginSession("
    start = None
    pos = 0
    while True:
        pos = text.find(marker, pos)
        if pos < 0:
            break
        line_start = text.rfind("\n", 0, pos) + 1
        line_end = text.find("\n", pos)
        line = text[line_start : line_end if line_end >= 0 else len(text)]
        if pos == line_start and not line.rstrip().endswith(";"):
            start = pos
            break
        pos += 1
    if start is None:
        raise SystemExit(f"CreateLoginSession definition not found in {config_path}")

    # Body: a normal function body, or a function-try-block (try { } catch (...) { }).
    i = _skip_ws_comments(text, text.find("\n", start) + 1)
    if text.startswith("try", i) and not (i + 3 < len(text) and (text[i + 3].isalnum() or text[i + 3] == "_")):
        i = _skip_ws_comments(text, i + 3)
    i = _upto_first_char(text, i, "{")
    end = _scan_balanced(text, i, "{", "}")
    while True:
        j = _skip_ws_comments(text, end)
        if not text.startswith("catch", j):
            break
        k = _skip_ws_comments(text, j + len("catch"))
        k = _upto_first_char(text, k, "(")
        k = _scan_balanced(text, k, "(", ")")
        k = _upto_first_char(text, k, "{")
        end = _scan_balanced(text, k, "{", "}")

    frag = text[start:end]
    for needle in ("catch (...)", "forkpty(&LoginLeader", "LoginSessionsLock.lock()", "Config.BootInitTimeout"):
        if needle not in frag:
            raise SystemExit(f"extracted fragment does not look like CreateLoginSession (missing {needle!r})")
    return frag


def main():
    if len(sys.argv) < 2:
        raise SystemExit("usage: extract_production.py <config.cpp> [out.inc]")
    frag = extract(Path(sys.argv[1]))
    if len(sys.argv) > 2:
        Path(sys.argv[2]).write_text(frag, encoding="utf-8", newline="\n")
    else:
        sys.stdout.write(frag)


if __name__ == "__main__":
    main()
