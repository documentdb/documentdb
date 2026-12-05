#!/usr/bin/env python3
# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""Check or normalize Microsoft notices in tracked OSS source headers."""

from __future__ import annotations

import argparse
import ast
from collections.abc import Iterator, Sequence
import io
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import tokenize
from typing import Literal


SourceLanguage = Literal["c", "rust", "sql", "shell", "python", "makefile"]
CommentStyle = Literal["block", "doc-block", "line", "///", "//!"]

COPYRIGHT = "Copyright (c) Microsoft Corporation."
LICENSE = "Licensed under the MIT License"
SUFFIX_LANGUAGES: dict[str, SourceLanguage] = {
    ".c": "c",
    ".h": "c",
    ".rs": "rust",
    ".sql": "sql",
    ".sh": "shell",
    ".bash": "shell",
    ".py": "python",
    ".pyi": "python",
    ".mk": "makefile",
}
LANGUAGES = sorted(set(SUFFIX_LANGUAGES.values()))
# Vendored forks keep their upstream headers; this file marks a fork's root.
FORK_MARKER = "FORK_METADATA.toml"
SHELL_SHEBANG = re.compile(rb"^#![^\r\n]*\b(?:bash|sh|dash|ksh|zsh)\b")
PYTHON_SHEBANG = re.compile(rb"^#![^\r\n]*\bpython(?:[23](?:\.\d+)?)?\b")
PYTHON_ENCODING = re.compile(r"^[ \t\f]*#.*?coding[:=][ \t]*[-\w.]+")
MICROSOFT_NOTICE = re.compile(
    r"^(?P<prefix>[ \t]*(?:\*[ \t]?)?)"
    r"(?P<notice>(?:Portions )?Copyright \(c\) Microsoft Corporation\.)"
    r"(?:[ \t]+All rights reserved\.)?[ \t]*$",
    re.MULTILINE,
)
MIT_LINES = re.compile(
    r"^[ \t]*(?:\*[ \t]?)?"
    r"(?:Licensed under the MIT License\.?|SPDX-License-Identifier: MIT|"
    r"This source code is licensed under the MIT license found in the|"
    r"LICENSE file in the root directory of this source tree\.)[ \t]*(?:\n|$)",
    re.MULTILINE,
)
STACKED_BLANK_LINES = re.compile(
    r"^([ \t]*\*?[ \t]*\n)(?:[ \t]*\*?[ \t]*\n)+", re.MULTILINE
)
COPYRIGHT_NOTICE = re.compile(
    r"^[ \t]*(?:\*[ \t]*)?(?:Portions[ \t]+)?Copyright\b",
    re.IGNORECASE | re.MULTILINE,
)
MICROSOFT_OWNER = re.compile(r"\bMicrosoft[ \t]+Corporation\b", re.IGNORECASE)


def copyright_notices(body: str) -> list[str]:
    return [line for line in io.StringIO(body) if COPYRIGHT_NOTICE.match(line)]


def validate_licenses(body: str) -> None:
    for declaration in re.findall(r"SPDX-License-Identifier:[ \t]*([^\n]*)", body):
        if declaration.strip() != "MIT":
            raise ValueError(
                "non-MIT SPDX identifier or expression; review the license manually"
            )
    for line in io.StringIO(body):
        content = re.sub(r"^[ \t]*(?:\*[ \t]?)?", "", line).strip()
        if content.lower().startswith("licensed under ") and content not in {
            LICENSE,
            LICENSE + ".",
        }:
            raise ValueError("unrecognized license declaration; review it manually")


def source_language(path: Path, first_line: bytes = b"") -> SourceLanguage | None:
    if path.suffix in SUFFIX_LANGUAGES:
        return SUFFIX_LANGUAGES[path.suffix]
    if path.name in {"Makefile", "makefile", "GNUmakefile"} or path.name.startswith(
        "Makefile."
    ):
        return "makefile"
    if not path.suffix:
        if SHELL_SHEBANG.match(first_line):
            return "shell"
        if PYTHON_SHEBANG.match(first_line):
            return "python"
    return None


def source_files(
    root: Path, languages: Sequence[SourceLanguage] | None = None
) -> list[Path]:
    selected = set(LANGUAGES if languages is None else languages)
    result = subprocess.run(
        ["git", "-C", str(root), "ls-files", "--stage", "-z", "--", "."],
        check=True,
        capture_output=True,
    )
    tracked = []
    for entry in result.stdout.split(b"\0"):
        if not entry:
            continue
        metadata, name = entry.split(b"\t", 1)
        mode, _, stage = metadata.split()
        path = Path(name.decode("utf-8"))
        if stage != b"0":
            raise ValueError(f"{path}: unresolved index conflict")
        tracked.append((path, mode))
    forks = {path.parent for path, _ in tracked if path.name == FORK_MARKER}
    paths = []
    for path, mode in tracked:
        if mode not in {b"100644", b"100755"} or forks.intersection(path.parents):
            continue
        source = root / path
        if not source.is_symlink() and not source.exists():
            continue  # Unstaged deletions have no working-tree content to check.
        language = source_language(path)
        if language is None and not path.suffix and source.is_file():
            with source.open("rb") as stream:
                language = source_language(path, stream.read(256))
        if language in selected:
            paths.append(path)
    if not paths:
        raise ValueError("no tracked OSS source files found for the selected languages")
    return sorted(set(paths))


def leading_comments(
    text: str, marker: str, start: int
) -> Iterator[tuple[int, int, CommentStyle]]:
    """Yield only comments before the first source statement or directive."""
    position = start
    while position < len(text):
        position += len(text[position:]) - len(text[position:].lstrip())
        if text.startswith("/*", position) and marker != "#":
            end = text.find("*/", position + 2)
            if end == -1:
                raise ValueError("unterminated leading block comment")
            if "/*" in text[position + 2 : end]:
                raise ValueError("nested leading block comment; review it manually")
            end += 2
            yield position, end, "block"
        elif text.startswith(marker, position):
            style = line_comment_style(text, position, marker)
            end = position
            while (
                text.startswith(marker, end)
                and line_comment_style(text, end, marker) == style
            ):
                newline = text.find("\n", end)
                end = len(text) if newline == -1 else newline + 1
            yield position, end, style
        else:
            break
        position = end


def line_comment_style(text: str, position: int, marker: str) -> CommentStyle:
    if marker == "//":
        if text.startswith("//!", position):
            return "//!"
        if text.startswith("///", position) and not text.startswith("////", position):
            return "///"
    return "line"


def comment_body(comment: str, style: CommentStyle, marker: str) -> str:
    if style not in {"block", "doc-block"}:
        prefix = marker if style == "line" else style
        lines = (line[len(prefix) :] for line in io.StringIO(comment))
        return "".join(line[1:] if line.startswith(" ") else line for line in lines)
    if style == "doc-block":
        return comment[3:-2]
    return comment[2:-2]


def normalize_comment(
    comment: str, style: CommentStyle, marker: str, c_source: bool
) -> str:
    body = comment_body(comment, style, marker)
    # A compact legacy notice can share its line with the MIT identifier.
    body = re.sub(
        r"(?<=Corporation\.)[ \t]+SPDX-License-Identifier: MIT[ \t]*$",
        "\nSPDX-License-Identifier: MIT",
        body,
    )
    if not MICROSOFT_NOTICE.search(body):
        if any(MICROSOFT_OWNER.search(line) for line in copyright_notices(body)):
            raise ValueError("unrecognized Microsoft notice; review it manually")
        return comment
    validate_licenses(body)
    if any(not MICROSOFT_OWNER.search(line) for line in copyright_notices(body)):
        lines = []
        microsoft_metadata = False
        for line in io.StringIO(body):
            if COPYRIGHT_NOTICE.match(line):
                microsoft_metadata = bool(MICROSOFT_OWNER.search(line))
            elif MIT_LINES.fullmatch(line):
                if microsoft_metadata:
                    continue
            elif line.strip(" \t*\n"):
                microsoft_metadata = False
            lines.append(line)
        body = "".join(lines)
    else:
        body = MIT_LINES.sub("", body)
    # A normalized header never stacks blank comment lines.
    body = STACKED_BLANK_LINES.sub(r"\1", body)
    license_text = LICENSE if c_source else LICENSE + "."

    def license_prefix(match: re.Match[str]) -> str:
        # A notice sharing the opening "/*" line has no "*" continuation prefix.
        opening = style in {"block", "doc-block"} and match.start() == 0
        return " * " if opening and "*" not in match["prefix"] else match["prefix"]

    body = MICROSOFT_NOTICE.sub(
        lambda match: (
            match["prefix"]
            + match["notice"]
            + "\n"
            + license_prefix(match)
            + license_text
        ),
        body,
    )
    if c_source and style == "block" and "\n" in comment:
        return "/*" + body + "*/"
    if style == "block":
        lines = [re.sub(r"^[ \t]*\* ?", "", line).strip() for line in io.StringIO(body)]
        while lines and (not lines[0] or set(lines[0]) == {"-"}):
            lines.pop(0)
        while lines and (not lines[-1] or set(lines[-1]) == {"-"}):
            lines.pop()
    else:
        lines = [
            line[:-1] if line.endswith("\n") else line for line in io.StringIO(body)
        ]
        while lines and not lines[0].strip():
            lines.pop(0)
    if c_source:
        return (
            "/*\n"
            + "".join(" *" + (" " + line if line else "") + "\n" for line in lines)
            + " */\n"
        )
    return "".join(marker + (" " + line if line else "") + "\n" for line in lines)


def python_docstring(text: str) -> str:
    expression: list[tuple[int, str]] = []
    for token in tokenize.generate_tokens(io.StringIO(text).readline):
        if not expression and token.type in {
            tokenize.COMMENT,
            tokenize.NL,
            tokenize.NEWLINE,
        }:
            continue
        if not expression and token.type != tokenize.STRING and token.string != "(":
            return ""
        if token.type in {tokenize.NEWLINE, tokenize.ENDMARKER} or token.string == ";":
            break
        expression.append((token.type, token.string))
    if expression:
        value = ast.parse(tokenize.untokenize(expression), mode="eval").body
        if isinstance(value, ast.Constant) and isinstance(value.value, str):
            return value.value
    return ""


def normalize(path: Path, data: bytes, add_missing: bool = False) -> tuple[bytes, bool]:
    bom = b"\xef\xbb\xbf" if data.startswith(b"\xef\xbb\xbf") else b""
    language = source_language(path, data[len(bom) :].split(b"\n", 1)[0])
    if language is None:
        raise ValueError("unsupported source language")
    encoding = "utf-8"
    encoding_lines = 0
    if language == "python":
        encoding, scanned_lines = tokenize.detect_encoding(io.BytesIO(data).readline)
        encoding_lines = len(scanned_lines)
        if encoding == "utf-8-sig":
            encoding = "utf-8"
    text = data[len(bom) :].decode(encoding)
    if text.encode(encoding) != data[len(bom) :]:
        raise ValueError("source encoding is not byte-preserving; review it manually")
    newline = "\r\n" if "\r\n" in text else "\n"
    without_crlf = text.replace("\r\n", "")
    if "\r" in without_crlf or (newline == "\r\n" and "\n" in without_crlf):
        raise ValueError("mixed line endings; review it manually")
    text = text.replace("\r\n", "\n")
    c_source = language == "c"
    marker = (
        "#"
        if language in {"shell", "python", "makefile"}
        else "--" if language == "sql" else "//"
    )
    preamble = []
    body_lines = []
    for index, line in enumerate(io.StringIO(text)):
        if (
            index == 0
            and language in {"shell", "python", "rust", "makefile"}
            and (
                line.startswith("#!")
                and not (language == "rust" and line.startswith("#!["))
            )
        ):
            preamble.append(line)
        elif (
            language == "python"
            and index < encoding_lines
            and PYTHON_ENCODING.match(line)
        ):
            preamble.append(line)
        else:
            body_lines.append(line)
    text = "".join(preamble + body_lines)
    start = sum(len(line) for line in preamble)
    comments = list(leading_comments(text, marker, start))
    has_notice = False
    has_microsoft = False
    document_notice = False
    header_bodies = []
    replacements = []
    for begin, end, style in comments:
        comment = text[begin:end]
        documentation = language == "rust" and (
            style in {"///", "//!"}
            or comment.startswith("/*!")
            or (comment.startswith("/**") and not comment.startswith("/***"))
        )
        body = comment_body(
            comment,
            "doc-block" if documentation and style == "block" else style,
            marker,
        )
        notices = copyright_notices(body)
        if not documentation or notices:
            header_bodies.append(body)
        if notices:
            has_notice = True
            if any(MICROSOFT_OWNER.search(line) for line in notices):
                if documentation:
                    document_notice = True
                else:
                    has_microsoft = True
                    replacement = normalize_comment(comment, style, marker, c_source)
                    if (
                        style == "block"
                        and text[end:].startswith("\n")
                        and replacement.endswith("\n")
                    ):
                        replacement = replacement[:-1]
                    replacements.append((begin, end, replacement))
    if language == "python":
        docstring = python_docstring(text[start:])
        notices = copyright_notices(docstring)
        if notices:
            has_notice = True
            header_bodies.append(docstring)
            document_notice = any(MICROSOFT_OWNER.search(line) for line in notices)
    if has_notice and not has_microsoft and not document_notice:
        return data, True
    for body in header_bodies:
        validate_licenses(body)
    if has_microsoft:
        header_only = not text[comments[-1][1] :].strip()
        for begin, end, replacement in reversed(replacements):
            text = text[:begin] + replacement + text[end:]
        if has_microsoft and header_only:
            text = text.rstrip() + "\n"
        return bom + text.replace("\n", newline).encode(encoding), False
    if not add_missing and not document_notice:
        raise ValueError(
            "missing copyright header; confirm authorship before using --fix --add-missing"
        )
    if c_source:
        header = f"/*\n * {COPYRIGHT}\n * {LICENSE}\n */\n\n"
    else:
        header = f"{marker} {COPYRIGHT}\n{marker} {LICENSE}.\n\n"
    if start and not text[:start].endswith("\n"):
        header = "\n" + header
    header_only = not text[start:].strip()
    text = text[:start] + header + text[start:]
    if header_only:
        text = text.rstrip() + "\n"
    return bom + text.replace("\n", newline).encode(encoding), False


def file_version(source: Path) -> tuple[int, int, int]:
    info = source.stat()
    return info.st_ino, info.st_size, info.st_mtime_ns


def replace_source(source: Path, content: bytes, read: tuple[int, int, int]) -> None:
    """Publish complete content so a failed write leaves the original intact."""
    descriptor, name = tempfile.mkstemp(dir=source.parent, prefix=".copyright-")
    temporary = Path(name)
    try:
        with os.fdopen(descriptor, "wb") as stream:
            stream.write(content)
        shutil.copymode(source, temporary)
        if file_version(source) != read:
            raise ValueError("changed while being fixed; rerun --fix")
        os.replace(temporary, source)
    finally:
        temporary.unlink(missing_ok=True)


def main(argv: Sequence[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument(
        "--check", action="store_true", help="check without writing (default)"
    )
    mode.add_argument(
        "--fix", action="store_true", help="normalize existing Microsoft headers"
    )
    parser.add_argument(
        "--add-missing",
        action="store_true",
        help="with --fix, confirm Microsoft authorship of files without a copyright notice",
    )
    parser.add_argument(
        "--root",
        type=Path,
        default=Path(__file__).resolve().parents[1],
        help="source tree root (defaults to the directory containing scripts/)",
    )
    parser.add_argument(
        "--languages",
        nargs="+",
        choices=LANGUAGES,
        help="limit checking or fixing to these languages (defaults to all)",
    )
    args = parser.parse_args(argv)
    if args.add_missing and not args.fix:
        parser.error("--add-missing requires --fix and confirmed Microsoft authorship")
    try:
        args.root = args.root.resolve(strict=True)
        paths = source_files(args.root, args.languages)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"Copyright check failed: {error}", file=sys.stderr)
        return 1
    failures = changed = third_party = 0
    for path in paths:
        source = args.root / path
        try:
            # Never follow a symlinked path component out of the source root.
            if source.resolve() != source or not source.is_file():
                raise ValueError("expected a regular file without symlinked components")
            read = file_version(source)
            original = source.read_bytes()
            updated, preserved = normalize(path, original, args.add_missing)
            third_party += preserved
            if updated != original:
                if args.fix:
                    replace_source(source, updated, read)
                    changed += 1
                    print(f"Updated {path}")
                else:
                    failures += 1
                    print(
                        f"{path}: noncanonical Microsoft header (run with --fix)",
                        file=sys.stderr,
                    )
        except (
            OSError,
            UnicodeError,
            ValueError,
            SyntaxError,
            tokenize.TokenError,
        ) as error:
            failures += 1
            print(f"{path}: {error}", file=sys.stderr)
    print(
        f"Checked {len(paths)} files; updated {changed}; "
        f"preserved {third_party} third-party-only headers; errors {failures}."
    )
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
