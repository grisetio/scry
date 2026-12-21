#!/usr/bin/env python3
from __future__ import annotations

import argparse
from bisect import bisect_right
from dataclasses import dataclass
import io
import os
from pathlib import Path
import re
import subprocess
import sys
import tokenize
from typing import Callable


@dataclass(frozen=True)
class CommentSpan:
    start: int
    end: int
    line: int
    col: int
    text: str


@dataclass(frozen=True)
class CommentHit:
    path: str
    line: int
    col: int
    preview: str


SKIP_DIRS = frozenset(
    {
        ".git",
        ".work",
        ".direnv",
        ".agents",
        "__pycache__",
        "node_modules",
        "target",
        ".venv",
        "fixtures",
    }
)

EXEMPT_BASENAMES = frozenset(
    {
        ".gitignore",
        ".gitattributes",
        ".terraform.lock.hcl",
        "LICENSE",
        "COPYING",
    }
)

EXEMPT_BASENAME_PREFIXES = ("LICENSE.", "COPYING.")

EXEMPT_EXTENSIONS = frozenset(
    {
        ".md",
        ".txt",
        ".html",
        ".htm",
        ".json",
        ".lock",
        ".sum",
        ".mod",
        ".patch",
        ".diff",
        ".pem",
        ".pub",
        ".crt",
        ".key",
        ".png",
        ".jpg",
        ".jpeg",
        ".gif",
        ".svg",
        ".ico",
        ".webp",
        ".pdf",
        ".woff",
        ".woff2",
        ".ttf",
        ".otf",
        ".bin",
        ".tar",
        ".gz",
        ".zip",
        ".apk",
    }
)

EXACT_NAME_LANG = {
    "Justfile": "just",
    "justfile": "just",
    ".justfile": "just",
    "Makefile": "make",
    "makefile": "make",
    "GNUmakefile": "make",
}

EXT_LANG = {
    ".py": "python",
    ".nix": "nix",
    ".sh": "shell",
    ".rs": "rust",
    ".c": "c",
    ".h": "c",
    ".m": "c",
    ".mm": "c",
    ".swift": "c",
    ".lua": "lua",
    ".js": "js",
    ".mjs": "js",
    ".tf": "hcl",
    ".hcl": "hcl",
    ".el": "elisp",
    ".kbd": "kanata",
    ".yaml": "yaml",
    ".yml": "yaml",
    ".winget": "yaml",
    ".toml": "toml",
}

SHEBANG_PATTERNS: tuple[tuple[re.Pattern[str], str], ...] = (
    (re.compile(r"^#!\s*/\S*(?:env\s+(?:-\S+\s+)*)?(?:ba|z|da|a|k)?sh\b"), "shell"),
    (re.compile(r"^#!\s*/\S*(?:env\s+(?:-\S+\s+)*)?python[0-9.]*\b"), "python"),
    (re.compile(r"^#!\s*/\S*(?:env\s+(?:-\S+\s+)*)?(?:node|bun|deno)\b"), "js"),
    (re.compile(r"^#!\s*/\S*(?:env\s+(?:-\S+\s+)*)?lua[0-9.]*\b"), "lua"),
)

SOPS_ENC_RE = re.compile(r"ENC\[AES256_GCM,")
SOPS_KEY_RE = re.compile(r"^sops:\s*$", re.MULTILINE)


class LineIndex:
    def __init__(self, text: str) -> None:
        starts = [0]
        idx = text.find("\n")
        while idx != -1:
            starts.append(idx + 1)
            idx = text.find("\n", idx + 1)
        self._starts = starts

    def pos(self, offset: int) -> tuple[int, int]:
        line_idx = bisect_right(self._starts, offset) - 1
        return line_idx + 1, offset - self._starts[line_idx] + 1


def make_span(text: str, lines: LineIndex, start: int, end: int) -> CommentSpan:
    line, col = lines.pos(start)
    return CommentSpan(start=start, end=end, line=line, col=col, text=text[start:end])


def preview_comment(raw: str) -> str:
    first_line = raw.splitlines()[0] if raw else ""
    compact = first_line.strip()
    if len(compact) > 80:
        return compact[:77] + "..."
    return compact


def is_sops_encrypted_path(rel_parts: tuple[str, ...]) -> bool:
    if not rel_parts:
        return False
    name = rel_parts[-1].lower()
    if not (name.endswith(".yaml") or name.endswith(".yml")):
        return False
    return "secrets" in rel_parts[:-1]


def is_sops_encrypted_content(text: str) -> bool:
    return bool(SOPS_KEY_RE.search(text) and SOPS_ENC_RE.search(text))


def is_exempt_path(rel_path: Path) -> bool:
    parts = rel_path.parts
    if is_sops_encrypted_path(parts):
        return True
    if any(part in SKIP_DIRS for part in parts[:-1]):
        return True
    name = rel_path.name
    if name in EXEMPT_BASENAMES:
        return True
    if any(name.startswith(prefix) for prefix in EXEMPT_BASENAME_PREFIXES):
        return True
    if name == "result" or name.startswith("result-"):
        return True
    ext = rel_path.suffix.lower()
    if ext in EXEMPT_EXTENSIONS:
        return True
    return False


def detect_shebang_lang(first_line: str) -> str | None:
    if not first_line.startswith("#!"):
        return None
    for pattern, lang in SHEBANG_PATTERNS:
        if pattern.match(first_line):
            return lang
    return None


def classify_file(path: Path, rel_path: Path) -> str | None:
    if is_exempt_path(rel_path):
        return None
    name = rel_path.name
    if name in EXACT_NAME_LANG:
        return EXACT_NAME_LANG[name]
    ext = rel_path.suffix.lower()
    if ext in EXT_LANG:
        return EXT_LANG[ext]
    if ext == "":
        try:
            with path.open("rb") as fh:
                head = fh.readline(256)
        except OSError:
            return None
        if b"\x00" in head:
            return None
        try:
            first_line = head.decode("utf-8", errors="strict")
        except UnicodeDecodeError:
            return None
        return detect_shebang_lang(first_line)
    return None


def scan_python(text: str, allow_shebang: bool = True) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    line_starts = lines._starts
    try:
        tokens = tokenize.generate_tokens(io.StringIO(text).readline)
        for tok in tokens:
            if tok.type != tokenize.COMMENT:
                continue
            start_line, start_col = tok.start
            if allow_shebang and start_line == 1 and start_col == 0 and tok.string.startswith("#!"):
                continue
            start_off = line_starts[start_line - 1] + start_col
            end_line, end_col = tok.end
            end_off = line_starts[end_line - 1] + end_col
            spans.append(
                CommentSpan(
                    start=start_off,
                    end=end_off,
                    line=start_line,
                    col=start_col + 1,
                    text=tok.string,
                )
            )
    except tokenize.TokenError:
        pass
    return spans


def scan_nix(text: str) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0
    stack: list[str] = ["code"]

    while i < n:
        mode = stack[-1]
        if mode in ("code", "brace", "interp_dq", "interp_indented"):
            ch = text[i]
            if ch == "#":
                start = i
                nl = text.find("\n", i)
                i = n if nl == -1 else nl
                spans.append(make_span(text, lines, start, i))
            elif ch == "/" and i + 1 < n and text[i + 1] == "*":
                start = i
                end = text.find("*/", i + 2)
                i = n if end == -1 else end + 2
                spans.append(make_span(text, lines, start, i))
            elif ch == '"':
                stack.append("dq")
                i += 1
            elif ch == "'" and i + 1 < n and text[i + 1] == "'":
                stack.append("indented")
                i += 2
            elif ch == "{":
                stack.append("brace")
                i += 1
            elif ch == "}":
                if len(stack) > 1:
                    popped = stack.pop()
                    if popped == "interp_dq":
                        stack.append("dq")
                    elif popped == "interp_indented":
                        stack.append("indented")
                i += 1
            else:
                i += 1
        elif mode == "dq":
            ch = text[i]
            if ch == "\\":
                i = min(n, i + 2)
            elif text.startswith("$$", i):
                i += 2
            elif ch == "$" and i + 1 < n and text[i + 1] == "{":
                stack.pop()
                stack.append("interp_dq")
                i += 2
            elif ch == '"':
                stack.pop()
                i += 1
            else:
                i += 1
        elif mode == "indented":
            if text.startswith("''$", i) or text.startswith("'''", i):
                i += 3
            elif text.startswith("''\\", i):
                i = min(n, i + 4)
            elif text.startswith("''", i):
                stack.pop()
                i += 2
            elif text.startswith("$$", i):
                i += 2
            elif text.startswith("${", i):
                stack.pop()
                stack.append("interp_indented")
                i += 2
            else:
                i += 1

    return spans


SHELL_WORD_BREAK_CHARS = frozenset(" \t\r\n;|&()")


def _parse_heredoc_delim(text: str, pos: int) -> tuple[str, int] | None:
    n = len(text)
    i = pos
    while i < n and text[i] in " \t":
        i += 1
    if i >= n or text[i] in "\r\n;|&()<>":
        return None
    delim_chars: list[str] = []
    while i < n and text[i] not in " \t\r\n;|&()<>":
        ch = text[i]
        if ch == "'":
            i += 1
            while i < n and text[i] != "'":
                delim_chars.append(text[i])
                i += 1
            if i < n:
                i += 1
        elif ch == '"':
            i += 1
            while i < n and text[i] != '"':
                if text[i] == "\\" and i + 1 < n:
                    i += 1
                delim_chars.append(text[i])
                i += 1
            if i < n:
                i += 1
        elif ch == "\\" and i + 1 < n:
            i += 1
            delim_chars.append(text[i])
            i += 1
        else:
            delim_chars.append(ch)
            i += 1
    delim = "".join(delim_chars)
    if not delim:
        return None
    return delim, i


def _consume_heredocs(
    text: str, pos: int, pending: list[tuple[str, bool]]
) -> int:
    n = len(text)
    i = pos
    for delim, strip_tabs in pending:
        while i < n:
            nl = text.find("\n", i)
            line_end = n if nl == -1 else nl
            line = text[i:line_end]
            if line.endswith("\r"):
                line = line[:-1]
            candidate = line.lstrip("\t") if strip_tabs else line
            i = n if nl == -1 else nl + 1
            if candidate == delim:
                break
    pending.clear()
    return i


def _skip_shell_arith(text: str, pos: int) -> int:
    n = len(text)
    i = pos
    depth = 1
    while i < n and depth > 0:
        if text[i] == "\\" and i + 1 < n:
            i += 2
        elif text.startswith("((", i):
            depth += 1
            i += 2
        elif text.startswith("))", i):
            depth -= 1
            i += 2
        elif text[i] == "(":
            depth += 1
            i += 1
        elif text[i] == ")":
            depth -= 1
            i += 1
        elif text[i] == "'":
            end = text.find("'", i + 1)
            i = n if end == -1 else end + 1
        elif text[i] == '"':
            i += 1
            while i < n and text[i] != '"':
                if text[i] == "\\" and i + 1 < n:
                    i += 2
                else:
                    i += 1
            if i < n:
                i += 1
        else:
            i += 1
    return i


def _skip_shell_param_expansion(
    text: str, pos: int, lines: LineIndex, spans: list[CommentSpan]
) -> int:
    n = len(text)
    i = pos
    depth = 1
    while i < n and depth > 0:
        ch = text[i]
        if ch == "\\" and i + 1 < n:
            i += 2
        elif ch == "'":
            end = text.find("'", i + 1)
            i = n if end == -1 else end + 1
        elif ch == '"':
            i = _scan_shell_dq(text, i + 1, lines, spans)
        elif text.startswith("${", i):
            depth += 1
            i += 2
        elif text.startswith("$((", i):
            i = _skip_shell_arith(text, i + 3)
        elif text.startswith("$(", i):
            i = _scan_shell_region(text, i + 2, lines, spans, stop_char=")")
        elif ch == "{":
            depth += 1
            i += 1
        elif ch == "}":
            depth -= 1
            i += 1
        else:
            i += 1
    return i


def _scan_shell_dq(
    text: str, pos: int, lines: LineIndex, spans: list[CommentSpan]
) -> int:
    n = len(text)
    i = pos
    while i < n:
        ch = text[i]
        if ch == "\\" and i + 1 < n:
            i += 2
        elif ch == '"':
            return i + 1
        elif text.startswith("$((", i):
            i = _skip_shell_arith(text, i + 3)
        elif text.startswith("${", i):
            i = _skip_shell_param_expansion(text, i + 2, lines, spans)
        elif text.startswith("$(", i):
            i = _scan_shell_region(text, i + 2, lines, spans, stop_char=")")
        elif ch == "`":
            i = _scan_shell_backtick(text, i + 1, lines, spans, inside_dq=True)
        else:
            i += 1
    return n


def _scan_shell_backtick(
    text: str,
    pos: int,
    lines: LineIndex,
    spans: list[CommentSpan],
    inside_dq: bool,
) -> int:
    n = len(text)
    i = pos
    buf: list[str] = []
    offsets: list[int] = []
    while i < n:
        ch = text[i]
        if ch == "\\" and i + 1 < n:
            nxt = text[i + 1]
            if nxt in ("$", "`", "\\") or (inside_dq and nxt == '"'):
                buf.append(nxt)
                offsets.append(i + 1)
                i += 2
                continue
        if ch == "`":
            i += 1
            break
        buf.append(ch)
        offsets.append(i)
        i += 1
    inner = "".join(buf)
    if inner:
        inner_spans = scan_shell(inner, allow_shebang=False)
        for sp in inner_spans:
            orig_start = offsets[sp.start]
            orig_end = offsets[sp.end - 1] + 1 if sp.end > sp.start else orig_start
            spans.append(make_span(text, lines, orig_start, orig_end))
    return i


def _scan_shell_region(
    text: str,
    pos: int,
    lines: LineIndex,
    spans: list[CommentSpan],
    stop_char: str | None,
) -> int:
    n = len(text)
    i = pos
    word_start = True
    paren_depth = 0
    in_double_bracket = False
    pending_heredocs: list[tuple[str, bool]] = []

    while i < n:
        ch = text[i]
        if stop_char == ")" and ch == ")" and paren_depth == 0:
            return i + 1

        if ch == "\n":
            i += 1
            word_start = True
            if pending_heredocs:
                i = _consume_heredocs(text, i, pending_heredocs)
            continue

        if ch == "\\" and i + 1 < n:
            if text[i + 1] == "\n":
                i += 2
            else:
                i += 2
                word_start = False
            continue

        if ch == "#" and word_start and not in_double_bracket:
            start = i
            nl = text.find("\n", i)
            i = n if nl == -1 else nl
            spans.append(make_span(text, lines, start, i))
            continue

        if ch == "'":
            end = text.find("'", i + 1)
            i = n if end == -1 else end + 1
            word_start = False
            continue

        if text.startswith("$'", i):
            i += 2
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    i += 2
                elif text[i] == "'":
                    i += 1
                    break
                else:
                    i += 1
            word_start = False
            continue

        if text.startswith('$"', i):
            i = _scan_shell_dq(text, i + 2, lines, spans)
            word_start = False
            continue

        if ch == '"':
            i = _scan_shell_dq(text, i + 1, lines, spans)
            word_start = False
            continue

        if text.startswith("$((", i):
            i = _skip_shell_arith(text, i + 3)
            word_start = False
            continue

        if text.startswith("${", i):
            i = _skip_shell_param_expansion(text, i + 2, lines, spans)
            word_start = False
            continue

        if text.startswith("$(", i):
            i = _scan_shell_region(text, i + 2, lines, spans, stop_char=")")
            word_start = False
            continue

        if text.startswith("$#", i):
            i += 2
            word_start = False
            continue

        if ch == "`":
            i = _scan_shell_backtick(text, i + 1, lines, spans, inside_dq=False)
            word_start = False
            continue

        if word_start and text.startswith("((", i) and not in_double_bracket:
            i = _skip_shell_arith(text, i + 2)
            word_start = False
            continue

        if (
            word_start
            and text.startswith("[[", i)
            and (i + 2 == n or text[i + 2] in " \t\r\n")
        ):
            in_double_bracket = True
            i += 2
            word_start = False
            continue

        if (
            in_double_bracket
            and word_start
            and text.startswith("]]", i)
            and (i + 2 == n or text[i + 2] in SHELL_WORD_BREAK_CHARS)
        ):
            in_double_bracket = False
            i += 2
            word_start = False
            continue

        if not in_double_bracket and text.startswith("<<<", i):
            i += 3
            word_start = True
            continue

        if not in_double_bracket and text.startswith("<<", i):
            strip_tabs = i + 2 < n and text[i + 2] == "-"
            delim_pos = i + 3 if strip_tabs else i + 2
            parsed = _parse_heredoc_delim(text, delim_pos)
            if parsed is not None:
                delim, next_i = parsed
                pending_heredocs.append((delim, strip_tabs))
                i = next_i
                word_start = False
                continue
            i += 2
            word_start = True
            continue

        if ch == "(":
            paren_depth += 1
            word_start = True
            i += 1
            continue

        if ch == ")":
            if paren_depth > 0:
                paren_depth -= 1
            word_start = True
            i += 1
            continue

        if ch in SHELL_WORD_BREAK_CHARS:
            word_start = True
            i += 1
            continue

        word_start = False
        i += 1

    return n


def scan_shell(text: str, allow_shebang: bool = True) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    start = 0
    if allow_shebang and text.startswith("#!"):
        nl = text.find("\n")
        start = len(text) if nl == -1 else nl + 1
    _scan_shell_region(text, start, lines, spans, stop_char=None)
    return spans


def _is_ident_char(ch: str) -> bool:
    return ch.isalnum() or ch == "_"


def scan_rust(text: str) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0

    while i < n:
        ch = text[i]
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            start = i
            nl = text.find("\n", i)
            i = n if nl == -1 else nl
            spans.append(make_span(text, lines, start, i))
            continue

        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            start = i
            i += 2
            depth = 1
            while i < n and depth > 0:
                if text.startswith("/*", i):
                    depth += 1
                    i += 2
                elif text.startswith("*/", i):
                    depth -= 1
                    i += 2
                else:
                    i += 1
            spans.append(make_span(text, lines, start, i))
            continue

        if ch in ("r", "b", "c") and (i == 0 or not _is_ident_char(text[i - 1])):
            raw_prefix_end = -1
            if ch == "r":
                raw_prefix_end = i + 1
            elif i + 1 < n and text[i + 1] == "r":
                raw_prefix_end = i + 2

            if raw_prefix_end != -1:
                j = raw_prefix_end
                while j < n and text[j] == "#":
                    j += 1
                if j < n and text[j] == '"':
                    hashes = j - raw_prefix_end
                    closer = '"' + ("#" * hashes)
                    end = text.find(closer, j + 1)
                    i = n if end == -1 else end + len(closer)
                    continue

            if ch in ("b", "c") and i + 1 < n and text[i + 1] == '"':
                i += 2
                while i < n:
                    if text[i] == "\\":
                        i = min(n, i + 2)
                    elif text[i] == '"':
                        i += 1
                        break
                    else:
                        i += 1
                continue

            if ch == "b" and i + 1 < n and text[i + 1] == "'":
                i += 2
                while i < n:
                    if text[i] == "\\":
                        i = min(n, i + 2)
                    elif text[i] == "'":
                        i += 1
                        break
                    else:
                        i += 1
                continue

        if ch == '"':
            i += 1
            while i < n:
                if text[i] == "\\":
                    i = min(n, i + 2)
                elif text[i] == '"':
                    i += 1
                    break
                else:
                    i += 1
            continue

        if ch == "'":
            if i + 1 < n and text[i + 1] == "\\":
                i += 2
                while i < n and text[i] != "'" and text[i] != "\n":
                    if text[i] == "\\":
                        i = min(n, i + 2)
                    else:
                        i += 1
                if i < n and text[i] == "'":
                    i += 1
                continue
            if i + 2 < n and text[i + 1] != "'" and text[i + 1] != "\n" and text[i + 2] == "'":
                i += 3
                continue
            i += 1
            while i < n and _is_ident_char(text[i]):
                i += 1
            continue

        i += 1

    return spans


def scan_c(text: str) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0

    while i < n:
        ch = text[i]
        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            start = i
            i += 2
            while i < n:
                if text[i] == "\\" and i + 1 < n and text[i + 1] == "\n":
                    i += 2
                elif (
                    text[i] == "\\"
                    and i + 2 < n
                    and text[i + 1] == "\r"
                    and text[i + 2] == "\n"
                ):
                    i += 3
                elif text[i] == "\n":
                    break
                else:
                    i += 1
            spans.append(make_span(text, lines, start, i))
            continue

        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            start = i
            end = text.find("*/", i + 2)
            i = n if end == -1 else end + 2
            spans.append(make_span(text, lines, start, i))
            continue

        if ch == "R" and i + 1 < n and text[i + 1] == '"':
            if i == 0 or not _is_ident_char(text[i - 1]) or (
                i >= 1 and text[i - 1] in "uUL" and (i == 1 or not _is_ident_char(text[i - 2]))
            ):
                open_paren = text.find("(", i + 2)
                nl = text.find("\n", i + 2)
                if open_paren != -1 and (nl == -1 or open_paren < nl):
                    delim = text[i + 2 : open_paren]
                    if all(c not in " \t()\\\r\n" for c in delim):
                        closer = ")" + delim + '"'
                        end = text.find(closer, open_paren + 1)
                        i = n if end == -1 else end + len(closer)
                        continue

        if ch == '"':
            i += 1
            while i < n:
                if text[i] == "\\":
                    i = min(n, i + 2)
                elif text[i] == '"':
                    i += 1
                    break
                else:
                    i += 1
            continue

        if ch == "'":
            i += 1
            while i < n:
                if text[i] == "\\":
                    i = min(n, i + 2)
                elif text[i] == "'":
                    i += 1
                    break
                else:
                    i += 1
            continue

        i += 1

    return spans


def _match_lua_long_bracket(text: str, pos: int) -> tuple[int, int] | None:
    n = len(text)
    if pos >= n or text[pos] != "[":
        return None
    j = pos + 1
    while j < n and text[j] == "=":
        j += 1
    if j < n and text[j] == "[":
        return j - (pos + 1), j + 1
    return None


def scan_lua(text: str, allow_shebang: bool = True) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0

    if allow_shebang and text.startswith("#!"):
        nl = text.find("\n")
        i = n if nl == -1 else nl + 1

    while i < n:
        ch = text[i]
        if ch == "-" and i + 1 < n and text[i + 1] == "-":
            start = i
            lb = _match_lua_long_bracket(text, i + 2)
            if lb is not None:
                eq_count, body_start = lb
                closer = "]" + ("=" * eq_count) + "]"
                end = text.find(closer, body_start)
                i = n if end == -1 else end + len(closer)
            else:
                nl = text.find("\n", i + 2)
                i = n if nl == -1 else nl
            spans.append(make_span(text, lines, start, i))
            continue

        if ch == "[":
            lb = _match_lua_long_bracket(text, i)
            if lb is not None:
                eq_count, body_start = lb
                closer = "]" + ("=" * eq_count) + "]"
                end = text.find(closer, body_start)
                i = n if end == -1 else end + len(closer)
                continue

        if ch in ('"', "'"):
            quote = ch
            i += 1
            while i < n:
                if text[i] == "\\":
                    i = min(n, i + 2)
                elif text[i] == quote:
                    i += 1
                    break
                else:
                    i += 1
            continue

        i += 1

    return spans


JS_REGEX_PREFIX_KEYWORDS = frozenset(
    {
        "return",
        "case",
        "throw",
        "else",
        "do",
        "in",
        "instanceof",
        "typeof",
        "void",
        "delete",
        "new",
        "await",
        "yield",
        "of",
    }
)

JS_COND_KEYWORDS = frozenset({"if", "while", "for", "with"})


def scan_js(text: str, allow_shebang: bool = True) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0

    if allow_shebang and text.startswith("#!"):
        nl = text.find("\n")
        i = n if nl == -1 else nl + 1

    stack: list[str] = ["code"]
    paren_stack: list[bool] = []
    regex_allowed = True
    prev_ident = ""

    while i < n:
        mode = stack[-1]
        if mode == "template":
            ch = text[i]
            if ch == "\\":
                i = min(n, i + 2)
            elif text.startswith("${", i):
                stack.pop()
                stack.append("interp_template")
                regex_allowed = True
                prev_ident = ""
                i += 2
            elif ch == "`":
                stack.pop()
                regex_allowed = False
                prev_ident = ""
                i += 1
            else:
                i += 1
            continue

        ch = text[i]
        if ch in " \t\r\n":
            i += 1
            continue

        if ch == "/" and i + 1 < n and text[i + 1] == "/":
            start = i
            nl = text.find("\n", i + 2)
            i = n if nl == -1 else nl
            spans.append(make_span(text, lines, start, i))
            continue

        if ch == "/" and i + 1 < n and text[i + 1] == "*":
            start = i
            end = text.find("*/", i + 2)
            i = n if end == -1 else end + 2
            spans.append(make_span(text, lines, start, i))
            continue

        if ch == "/" and regex_allowed:
            j = i + 1
            in_class = False
            closed = False
            while j < n:
                c = text[j]
                if c == "\\" and j + 1 < n and text[j + 1] != "\n":
                    j += 2
                elif c == "\n":
                    break
                elif c == "[":
                    in_class = True
                    j += 1
                elif c == "]" and in_class:
                    in_class = False
                    j += 1
                elif c == "/" and not in_class:
                    j += 1
                    while j < n and text[j].isalpha():
                        j += 1
                    closed = True
                    break
                else:
                    j += 1
            if closed:
                i = j
                regex_allowed = False
                prev_ident = ""
                continue
            i += 1
            regex_allowed = True
            prev_ident = ""
            continue

        if ch in ('"', "'"):
            quote = ch
            i += 1
            while i < n:
                if text[i] == "\\":
                    i = min(n, i + 2)
                elif text[i] == quote:
                    i += 1
                    break
                else:
                    i += 1
            regex_allowed = False
            prev_ident = ""
            continue

        if ch == "`":
            stack.append("template")
            prev_ident = ""
            i += 1
            continue

        if ch == "{":
            stack.append("brace")
            regex_allowed = True
            prev_ident = ""
            i += 1
            continue

        if ch == "}":
            if len(stack) > 1:
                popped = stack.pop()
                if popped == "interp_template":
                    stack.append("template")
                    i += 1
                    continue
            regex_allowed = True
            prev_ident = ""
            i += 1
            continue

        if ch == "(":
            paren_stack.append(prev_ident in JS_COND_KEYWORDS)
            regex_allowed = True
            prev_ident = ""
            i += 1
            continue

        if ch == ")":
            is_cond = paren_stack.pop() if paren_stack else False
            regex_allowed = is_cond
            prev_ident = ""
            i += 1
            continue

        if ch == "]":
            regex_allowed = False
            prev_ident = ""
            i += 1
            continue

        if ch.isalpha() or ch in ("_", "$"):
            j = i + 1
            while j < n and (text[j].isalnum() or text[j] in ("_", "$")):
                j += 1
            word = text[i:j]
            regex_allowed = word in JS_REGEX_PREFIX_KEYWORDS
            prev_ident = word
            i = j
            continue

        if ch.isdigit():
            j = i + 1
            while j < n and (text[j].isalnum() or text[j] in (".", "_")):
                j += 1
            regex_allowed = False
            prev_ident = ""
            i = j
            continue

        if text.startswith("++", i) or text.startswith("--", i):
            regex_allowed = False
            prev_ident = ""
            i += 2
            continue

        regex_allowed = True
        prev_ident = ""
        i += 1

    return spans


HCL_HEREDOC_RE = re.compile(r"<<(-?)([A-Za-z_][A-Za-z0-9_-]*)[ \t]*\r?\n")


def scan_hcl(text: str) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0
    stack: list[str] = ["code"]

    while i < n:
        mode = stack[-1]
        if mode == "dq":
            ch = text[i]
            if ch == "\\":
                i = min(n, i + 2)
            elif text.startswith("$${", i) or text.startswith("%%{", i):
                i += 3
            elif text.startswith("${", i) or text.startswith("%{", i):
                stack.pop()
                stack.append("interp_dq")
                i += 2
            elif ch == '"':
                stack.pop()
                i += 1
            else:
                i += 1
            continue

        ch = text[i]
        if ch == "#":
            start = i
            nl = text.find("\n", i)
            i = n if nl == -1 else nl
            spans.append(make_span(text, lines, start, i))
        elif ch == "/" and i + 1 < n and text[i + 1] == "/":
            start = i
            nl = text.find("\n", i + 2)
            i = n if nl == -1 else nl
            spans.append(make_span(text, lines, start, i))
        elif ch == "/" and i + 1 < n and text[i + 1] == "*":
            start = i
            end = text.find("*/", i + 2)
            i = n if end == -1 else end + 2
            spans.append(make_span(text, lines, start, i))
        elif ch == '"':
            stack.append("dq")
            i += 1
        elif ch == "<" and i + 1 < n and text[i + 1] == "<":
            m = HCL_HEREDOC_RE.match(text, i)
            if m is not None:
                indented = bool(m.group(1))
                delim = m.group(2)
                i = m.end()
                while i < n:
                    nl = text.find("\n", i)
                    line_end = n if nl == -1 else nl
                    line = text[i:line_end]
                    if line.endswith("\r"):
                        line = line[:-1]
                    candidate = line.lstrip(" \t") if indented else line
                    i = n if nl == -1 else nl + 1
                    if candidate == delim:
                        break
            else:
                i += 1
        elif ch == "{":
            stack.append("brace")
            i += 1
        elif ch == "}":
            if len(stack) > 1:
                popped = stack.pop()
                if popped == "interp_dq":
                    stack.append("dq")
            i += 1
        else:
            i += 1

    return spans


ELISP_TOKEN_DELIMS = frozenset(" \t\r\n()[]'`,@.\"")


def scan_elisp(text: str) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0

    while i < n:
        ch = text[i]
        if ch == ";":
            start = i
            nl = text.find("\n", i)
            i = n if nl == -1 else nl
            spans.append(make_span(text, lines, start, i))
            continue

        if ch == '"':
            i += 1
            while i < n:
                if text[i] == "\\":
                    i = min(n, i + 2)
                elif text[i] == '"':
                    i += 1
                    break
                else:
                    i += 1
            continue

        if ch == "?" and (i == 0 or text[i - 1] in ELISP_TOKEN_DELIMS):
            i += 1
            while i + 2 < n and text[i] == "\\" and text[i + 1] in "CMHAsS" and text[i + 2] == "-":
                i += 3
            if i < n and text[i] == "\\":
                if i + 2 < n and text[i + 1] == "N" and text[i + 2] == "{":
                    end = text.find("}", i + 3)
                    i = n if end == -1 else end + 1
                else:
                    i = min(n, i + 2)
            elif i < n:
                i += 1
            continue

        i += 1

    return spans


def scan_kanata(text: str) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0

    while i < n:
        ch = text[i]
        if ch == ";" and i + 1 < n and text[i + 1] == ";":
            start = i
            nl = text.find("\n", i + 2)
            i = n if nl == -1 else nl
            spans.append(make_span(text, lines, start, i))
            continue

        if ch == "#" and i + 1 < n and text[i + 1] == "|":
            start = i
            i += 2
            depth = 1
            while i < n and depth > 0:
                if text.startswith("#|", i):
                    depth += 1
                    i += 2
                elif text.startswith("|#", i):
                    depth -= 1
                    i += 2
                else:
                    i += 1
            spans.append(make_span(text, lines, start, i))
            continue

        if ch == '"':
            i += 1
            while i < n:
                if text[i] == "\\":
                    i = min(n, i + 2)
                elif text[i] == '"':
                    i += 1
                    break
                else:
                    i += 1
            continue

        i += 1

    return spans


YAML_BLOCK_HEADER_RE = re.compile(
    r"[ \t]*(?:[+-]?[1-9]?|[1-9]?[+-]?)[ \t]*(#[^\n]*)?(?:\r?\n|$)"
)


def _yaml_line_indent(text: str, line_start: int) -> int:
    n = len(text)
    i = line_start
    while i < n and text[i] == " ":
        i += 1
    return i - line_start


def _yaml_can_start_quoted_scalar(
    text: str, line_start: int, pos: int, flow_depth: int
) -> bool:
    j = pos - 1
    while j >= line_start and text[j] in " \t":
        j -= 1
    if j < line_start:
        return True
    prev = text[j]
    had_ws = j < pos - 1
    if prev in "[{,":
        return True
    if prev == ":" and (had_ws or flow_depth > 0):
        return True
    if prev in "-?" and had_ws and text[line_start:j].strip(" \t-?") == "":
        return True
    if had_ws:
        k = j
        while k > line_start and text[k - 1] not in " \t[{,:":
            k -= 1
        if text[k] in "&!":
            return True
    return False


def scan_yaml(text: str) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0
    flow_depth = 0
    line_start = 0

    while i < n:
        ch = text[i]
        if ch == "\n":
            i += 1
            line_start = i
            continue

        if ch == "#":
            if i == 0 or text[i - 1] in " \t\r\n":
                start = i
                nl = text.find("\n", i)
                i = n if nl == -1 else nl
                spans.append(make_span(text, lines, start, i))
                continue
            i += 1
            continue

        if ch == '"' and _yaml_can_start_quoted_scalar(text, line_start, i, flow_depth):
            i += 1
            while i < n:
                if text[i] == "\\":
                    i = min(n, i + 2)
                elif text[i] == '"':
                    i += 1
                    break
                else:
                    if text[i] == "\n":
                        line_start = i + 1
                    i += 1
            continue

        if ch == "'" and _yaml_can_start_quoted_scalar(text, line_start, i, flow_depth):
            i += 1
            while i < n:
                if text[i] == "'":
                    if i + 1 < n and text[i + 1] == "'":
                        i += 2
                    else:
                        i += 1
                        break
                else:
                    if text[i] == "\n":
                        line_start = i + 1
                    i += 1
            continue

        if ch in "[{":
            flow_depth += 1
            i += 1
            continue

        if ch in "]}":
            if flow_depth > 0:
                flow_depth -= 1
            i += 1
            continue

        if (
            flow_depth == 0
            and ch in "|>"
            and (i == 0 or text[i - 1] in " \t\n:-?")
        ):
            m = YAML_BLOCK_HEADER_RE.match(text, i + 1)
            if m is not None:
                indicator_part = text[i + 1 : m.end()]
                explicit_indent = 0
                for c in indicator_part:
                    if c in "123456789":
                        explicit_indent = int(c)
                        break
                    if c in "#\r\n":
                        break
                if m.group(1) is not None:
                    c_start = m.start(1)
                    c_end = m.end(1)
                    spans.append(make_span(text, lines, c_start, c_end))
                parent_indent = _yaml_line_indent(text, line_start)
                content_indent = (
                    parent_indent + explicit_indent if explicit_indent else None
                )
                i = m.end()
                line_start = i
                while i < n:
                    nl = text.find("\n", i)
                    line_end = n if nl == -1 else nl
                    raw_line = text[i:line_end]
                    stripped = raw_line.rstrip("\r")
                    if stripped.strip(" \t") == "":
                        i = n if nl == -1 else nl + 1
                        line_start = i
                        continue
                    cur_indent = _yaml_line_indent(text, i)
                    if content_indent is None:
                        if cur_indent > parent_indent:
                            content_indent = cur_indent
                        else:
                            break
                    if cur_indent >= content_indent:
                        i = n if nl == -1 else nl + 1
                        line_start = i
                    else:
                        break
                continue

        i += 1

    return spans


def scan_toml(text: str) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0

    while i < n:
        ch = text[i]
        if ch == "#":
            start = i
            nl = text.find("\n", i)
            i = n if nl == -1 else nl
            spans.append(make_span(text, lines, start, i))
            continue

        if text.startswith('"""', i):
            i += 3
            while i < n:
                if text[i] == "\\":
                    i = min(n, i + 2)
                elif text.startswith('"""', i):
                    i += 3
                    while i < n and text[i] == '"':
                        i += 1
                    break
                else:
                    i += 1
            continue

        if text.startswith("'''", i):
            i += 3
            end = text.find("'''", i)
            if end == -1:
                i = n
            else:
                i = end + 3
                while i < n and text[i] == "'":
                    i += 1
            continue

        if ch == '"':
            i += 1
            while i < n:
                if text[i] == "\\":
                    i = min(n, i + 2)
                elif text[i] == '"':
                    i += 1
                    break
                else:
                    i += 1
            continue

        if ch == "'":
            end = text.find("'", i + 1)
            i = n if end == -1 else end + 1
            continue

        i += 1

    return spans


def scan_make(text: str) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    n = len(text)
    i = 0

    while i < n:
        line_start = i
        nl = text.find("\n", i)
        line_end = n if nl == -1 else nl

        if line_start < line_end and text[line_start] == "\t":
            body_start = line_start + 1
            while body_start < line_end and text[body_start] in " \t@-+":
                body_start += 1
            recipe_end = line_end
            while recipe_end > line_start and text[recipe_end - 1] == "\\":
                if recipe_end == n:
                    break
                next_nl = text.find("\n", recipe_end + 1)
                recipe_end = n if next_nl == -1 else next_nl
            recipe_text = text[body_start:recipe_end]
            for sp in scan_shell(recipe_text, allow_shebang=False):
                spans.append(
                    make_span(text, lines, body_start + sp.start, body_start + sp.end)
                )
            i = n if recipe_end == n else recipe_end + 1
            continue

        j = line_start
        while j < line_end:
            if text[j] == "\\" and j + 1 < line_end:
                j += 2
                continue
            if text[j] == "#":
                c_start = j
                c_end = line_end
                while c_end > c_start and text[c_end - 1] == "\\":
                    if c_end == n:
                        break
                    next_nl = text.find("\n", c_end + 1)
                    c_end = n if next_nl == -1 else next_nl
                spans.append(make_span(text, lines, c_start, c_end))
                line_end = c_end
                break
            j += 1

        i = n if line_end == n else line_end + 1

    return spans


JUST_RECIPE_NAME_RE = re.compile(r"^@?[A-Za-z_][A-Za-z0-9_-]*(?=[ \t:])")
JUST_NON_RECIPE_PREFIXES = (
    "set ",
    "alias ",
    "export ",
    "import ",
    "import?",
    "mod ",
    "mod?",
)


def _is_just_recipe_header(line: str) -> bool:
    if not line or line[0] in " \t#[":
        return False
    if any(line.startswith(p) for p in JUST_NON_RECIPE_PREFIXES):
        return False
    if JUST_RECIPE_NAME_RE.match(line) is None:
        return False
    i = 0
    n = len(line)
    paren_depth = 0
    while i < n:
        ch = line[i]
        if ch == "#":
            return False
        if ch == "'":
            end = line.find("'", i + 1)
            i = n if end == -1 else end + 1
            continue
        if ch == '"':
            i += 1
            while i < n:
                if line[i] == "\\":
                    i += 2
                elif line[i] == '"':
                    i += 1
                    break
                else:
                    i += 1
            continue
        if ch == "(":
            paren_depth += 1
            i += 1
            continue
        if ch == ")":
            if paren_depth > 0:
                paren_depth -= 1
            i += 1
            continue
        if ch == ":" and paren_depth == 0:
            if i + 1 < n and line[i + 1] == "=":
                return False
            return True
        i += 1
    return False


def _scan_just_line_code(
    text: str, start: int, end: int, lines: LineIndex, spans: list[CommentSpan]
) -> None:
    i = start
    while i < end:
        ch = text[i]
        if ch == "#":
            spans.append(make_span(text, lines, i, end))
            return
        if text.startswith('"""', i):
            i += 3
            while i < end:
                if text[i] == "\\":
                    i = min(end, i + 2)
                elif text.startswith('"""', i):
                    i += 3
                    break
                else:
                    i += 1
            continue
        if text.startswith("'''", i):
            close = text.find("'''", i + 3, end)
            i = end if close == -1 else close + 3
            continue
        if ch == '"':
            i += 1
            while i < end:
                if text[i] == "\\":
                    i = min(end, i + 2)
                elif text[i] == '"':
                    i += 1
                    break
                else:
                    i += 1
            continue
        if ch == "'":
            close = text.find("'", i + 1, end)
            i = end if close == -1 else close + 1
            continue
        i += 1


def _mask_just_interpolations(line: str) -> str:
    n = len(line)
    out = list(line)
    i = 0
    while i < n:
        if line.startswith("{{{{", i):
            i += 4
            continue
        if line.startswith("{{", i):
            j = i + 2
            depth = 1
            while j < n and depth > 0:
                if line[j] == '"':
                    j += 1
                    while j < n:
                        if line[j] == "\\":
                            j += 2
                        elif line[j] == '"':
                            j += 1
                            break
                        else:
                            j += 1
                elif line[j] == "'":
                    close = line.find("'", j + 1)
                    j = n if close == -1 else close + 1
                elif line.startswith("{{", j):
                    depth += 1
                    j += 2
                elif line.startswith("}}", j):
                    depth -= 1
                    j += 2
                else:
                    j += 1
            for k in range(i, min(j, n)):
                if out[k] != "\n":
                    out[k] = "X"
            i = j
            continue
        i += 1
    return "".join(out)


def scan_just(text: str) -> list[CommentSpan]:
    lines = LineIndex(text)
    spans: list[CommentSpan] = []
    raw_lines = text.splitlines(keepends=True)
    offsets: list[int] = []
    pos = 0
    for ln in raw_lines:
        offsets.append(pos)
        pos += len(ln)

    idx = 0
    total = len(raw_lines)
    in_triple_quote: str | None = None

    while idx < total:
        line_off = offsets[idx]
        raw = raw_lines[idx]
        body = raw.rstrip("\r\n")
        line_end = line_off + len(body)

        if in_triple_quote is not None:
            j = line_off
            while j < line_end:
                if in_triple_quote == '"""' and text[j] == "\\":
                    j = min(line_end, j + 2)
                elif text.startswith(in_triple_quote, j):
                    in_triple_quote = None
                    _scan_just_line_code(text, j + 3, line_end, lines, spans)
                    break
                else:
                    j += 1
            idx += 1
            continue

        if _is_just_recipe_header(body):
            _scan_just_line_code(text, line_off, line_end, lines, spans)
            idx += 1
            recipe_indices: list[int] = []
            while idx < total:
                r = raw_lines[idx]
                rb = r.rstrip("\r\n")
                if rb.strip(" \t") == "":
                    recipe_indices.append(idx)
                    idx += 1
                elif rb[0] in " \t":
                    recipe_indices.append(idx)
                    idx += 1
                else:
                    break

            non_empty = [
                k for k in recipe_indices if raw_lines[k].strip(" \t\r\n") != ""
            ]
            if not non_empty:
                continue

            first_idx = non_empty[0]
            first_stripped = raw_lines[first_idx].lstrip(" \t")
            if first_stripped.startswith("#!"):
                lang = detect_shebang_lang(first_stripped) or "shell"
                scanner = SCANNERS.get(lang, scan_shell)
                indent_len = len(raw_lines[first_idx]) - len(first_stripped)
                chunks: list[str] = []
                chunk_map: list[int] = []
                for k in recipe_indices:
                    if k <= first_idx:
                        continue
                    r_line = raw_lines[k]
                    r_off = offsets[k]
                    strip_n = min(indent_len, len(r_line) - len(r_line.lstrip(" \t")))
                    sliced = r_line[strip_n:]
                    masked = _mask_just_interpolations(sliced)
                    chunks.append(masked)
                    for c_idx in range(len(sliced)):
                        chunk_map.append(r_off + strip_n + c_idx)
                joined = "".join(chunks)
                if joined:
                    if lang in ("shell", "python", "lua", "js"):
                        body_spans = scanner(joined, allow_shebang=False)
                    else:
                        body_spans = scanner(joined)
                    for sp in body_spans:
                        orig_start = chunk_map[sp.start]
                        orig_end = (
                            chunk_map[sp.end - 1] + 1
                            if sp.end > sp.start
                            else orig_start
                        )
                        spans.append(make_span(text, lines, orig_start, orig_end))
            else:
                k_pos = 0
                while k_pos < len(recipe_indices):
                    k = recipe_indices[k_pos]
                    r_line = raw_lines[k]
                    r_body = r_line.rstrip("\r\n")
                    if r_body.strip(" \t") == "":
                        k_pos += 1
                        continue
                    r_off = offsets[k]
                    lead = len(r_body) - len(r_body.lstrip(" \t"))
                    cmd_start = r_off + lead
                    while cmd_start < r_off + len(r_body) and text[cmd_start] in "@-":
                        cmd_start += 1
                    cmd_end = r_off + len(r_body)
                    while (
                        cmd_end > cmd_start
                        and text[cmd_end - 1] == "\\"
                        and k_pos + 1 < len(recipe_indices)
                    ):
                        k_pos += 1
                        next_k = recipe_indices[k_pos]
                        cmd_end = offsets[next_k] + len(raw_lines[next_k].rstrip("\r\n"))
                    segment = text[cmd_start:cmd_end]
                    masked = _mask_just_interpolations(segment)
                    for sp in scan_shell(masked, allow_shebang=False):
                        spans.append(
                            make_span(
                                text, lines, cmd_start + sp.start, cmd_start + sp.end
                            )
                        )
                    k_pos += 1
            continue

        j = line_off
        while j < line_end:
            ch = text[j]
            if ch == "#":
                spans.append(make_span(text, lines, j, line_end))
                break
            if text.startswith('"""', j):
                j += 3
                closed = False
                while j < line_end:
                    if text[j] == "\\":
                        j = min(line_end, j + 2)
                    elif text.startswith('"""', j):
                        j += 3
                        closed = True
                        break
                    else:
                        j += 1
                if not closed:
                    in_triple_quote = '"""'
                continue
            if text.startswith("'''", j):
                close = text.find("'''", j + 3, line_end)
                if close == -1:
                    in_triple_quote = "'''"
                    break
                j = close + 3
                continue
            if ch == '"':
                j += 1
                while j < line_end:
                    if text[j] == "\\":
                        j = min(line_end, j + 2)
                    elif text[j] == '"':
                        j += 1
                        break
                    else:
                        j += 1
                continue
            if ch == "'":
                close = text.find("'", j + 1, line_end)
                j = line_end if close == -1 else close + 1
                continue
            j += 1
        idx += 1

    return spans


SCANNERS: dict[str, Callable[[str], list[CommentSpan]]] = {
    "python": scan_python,
    "nix": scan_nix,
    "shell": scan_shell,
    "rust": scan_rust,
    "c": scan_c,
    "lua": scan_lua,
    "js": scan_js,
    "hcl": scan_hcl,
    "elisp": scan_elisp,
    "kanata": scan_kanata,
    "yaml": scan_yaml,
    "toml": scan_toml,
    "make": scan_make,
    "just": scan_just,
}


def scan_text(lang: str, text: str) -> list[CommentSpan]:
    return SCANNERS[lang](text)


def iter_candidate_files(
    root: Path, explicit_paths: list[str], tracked_only: bool
) -> list[tuple[Path, Path]]:
    if explicit_paths:
        results: list[tuple[Path, Path]] = []
        for raw in explicit_paths:
            p = Path(raw)
            full = p if p.is_absolute() else (root / p)
            if full.is_dir():
                results.extend(iter_candidate_files(full, [], tracked_only=False))
            elif full.is_file():
                try:
                    rel = full.resolve().relative_to(root.resolve())
                except ValueError:
                    rel = Path(p.name)
                results.append((full, rel))
        return results

    if tracked_only:
        out = subprocess.check_output(
            ["git", "-C", str(root), "ls-files", "-z"],
        )
        pairs: list[tuple[Path, Path]] = []
        for raw_bytes in out.split(b"\x00"):
            if not raw_bytes:
                continue
            rel = Path(raw_bytes.decode("utf-8"))
            full = root / rel
            if full.is_file() and not full.is_symlink():
                pairs.append((full, rel))
        return sorted(pairs, key=lambda pair: pair[1].as_posix())

    pairs = []
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = sorted(
            d
            for d in dirnames
            if d not in SKIP_DIRS and d != "result" and not d.startswith("result-")
        )
        for fname in sorted(filenames):
            full = Path(dirpath) / fname
            if full.is_symlink():
                continue
            rel = full.relative_to(root)
            pairs.append((full, rel))
    return sorted(pairs, key=lambda pair: pair[1].as_posix())


def check_files(
    root: Path,
    explicit_paths: list[str],
    tracked_only: bool = False,
    verbose: bool = False,
) -> tuple[int, list[CommentHit]]:
    checked = 0
    hits: list[CommentHit] = []
    for full, rel in iter_candidate_files(root, explicit_paths, tracked_only):
        lang = classify_file(full, rel)
        if lang is None:
            continue
        text = full.read_text(encoding="utf-8")
        if lang == "yaml" and is_sops_encrypted_content(text):
            continue
        checked += 1
        if verbose:
            print(f"checked [{lang}] {rel.as_posix()}")
        for sp in scan_text(lang, text):
            hits.append(
                CommentHit(
                    path=rel.as_posix(),
                    line=sp.line,
                    col=sp.col,
                    preview=preview_comment(sp.text),
                )
            )
    return checked, hits


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Enforce zero comments across tracked code files."
    )
    parser.add_argument(
        "--root",
        default=".",
        help="Repository root directory to scan.",
    )
    parser.add_argument(
        "--tracked",
        action="store_true",
        help="Scan only files reported by git ls-files under --root.",
    )
    parser.add_argument(
        "--verbose",
        action="store_true",
        help="Print every checked file.",
    )
    parser.add_argument(
        "paths",
        nargs="*",
        help="Optional explicit files or directories to check.",
    )
    args = parser.parse_args(argv)

    root = Path(args.root).resolve()
    checked, hits = check_files(
        root=root,
        explicit_paths=args.paths,
        tracked_only=args.tracked,
        verbose=args.verbose,
    )
    if hits:
        for hit in hits:
            print(f"{hit.path}:{hit.line}: {hit.preview}")
        print(
            f"no-comments: checked {checked} files, {len(hits)} comments found",
            file=sys.stderr,
        )
        return 1
    print(f"no-comments: checked {checked} files, 0 comments found")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
