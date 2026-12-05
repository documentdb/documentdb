#!/usr/bin/env python3
# Copyright (c) Microsoft Corporation.
# Licensed under the MIT License.

"""Regression coverage for OSS copyright checking and conservative fixes."""

from __future__ import annotations

import ast
import contextlib
import io
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from typing import Any
import unittest
from unittest import mock

import check_oss_copyright as checker
from check_oss_copyright import COPYRIGHT, LICENSE, normalize


SCRIPT = Path(__file__).resolve().with_name("check_oss_copyright.py")


class HeaderTests(unittest.TestCase):
    def fix(self, suffix: str, source: bytes, add_missing: bool = False) -> bytes:
        result, _ = normalize(Path("example" + suffix), source, add_missing)
        self.assertEqual(normalize(Path("example" + suffix), result)[0], result)
        return result

    def test_c_banner_and_description_are_preserved(self) -> None:
        source = (
            "/*-------------------------------------------------------------------------\n"
            f" * {COPYRIGHT}  All rights reserved.\n"
            " * SPDX-License-Identifier: MIT\n *\n * src/example.c\n"
            " * Description.\n *-------------------------------------------------------------------------\n */\n"
            "int example;\n"
        )
        expected = source.replace(
            f"{COPYRIGHT}  All rights reserved.\n * SPDX-License-Identifier: MIT",
            f"{COPYRIGHT}\n * {LICENSE}",
        )
        for suffix in (".c", ".h"):
            self.assertEqual(self.fix(suffix, source.encode()), expected.encode())

    def test_c_notice_on_opening_line_keeps_continuation_prefix(self) -> None:
        canonical = f"/* {COPYRIGHT}\n * {LICENSE}\n */\n\nint example;\n"
        legacy = canonical.replace(COPYRIGHT, f"{COPYRIGHT} All rights reserved.")
        for source in (canonical, legacy):
            self.assertEqual(self.fix(".c", source.encode()), canonical.encode())

    def test_rust_block_becomes_line_comments(self) -> None:
        source = (
            f"/*---\n * {COPYRIGHT}  All rights reserved.\n"
            " *\n * src/example.rs\n *---\n */\n#![forbid(unsafe_code)]\n"
        )
        expected = (
            f"// {COPYRIGHT}\n// {LICENSE}.\n//\n// src/example.rs\n"
            "#![forbid(unsafe_code)]\n"
        )
        self.assertEqual(self.fix(".rs", source.encode()), expected.encode())

    def test_headers_never_stack_blank_comment_lines(self) -> None:
        spdx = "SPDX-License-Identifier: MIT"
        shell = f"#!/bin/sh\n#\n# {spdx}\n#\n# {COPYRIGHT}\n#\n# Usage.\nexit 0\n"
        rust = f"/*---\n * {COPYRIGHT}  All rights reserved.\n *\n * {spdx}\n *\n * lib.rs\n *---\n */\n"
        c = (
            f"/*---\n * {COPYRIGHT}  All rights reserved.\n *\n * {spdx}\n *\n"
            " * src/example.c\n *\n *\n * Description.\n *---\n */\n"
        )
        cases = (
            (
                ".sh",
                shell,
                f"#!/bin/sh\n# {COPYRIGHT}\n# {LICENSE}.\n#\n# Usage.\nexit 0\n",
            ),
            (".rs", rust, f"// {COPYRIGHT}\n// {LICENSE}.\n//\n// lib.rs\n"),
            (
                ".c",
                c,
                f"/*---\n * {COPYRIGHT}\n * {LICENSE}\n *\n * src/example.c\n"
                " *\n * Description.\n *---\n */\n",
            ),
        )
        for suffix, source, expected in cases:
            with self.subTest(suffix=suffix):
                self.assertEqual(self.fix(suffix, source.encode()), expected.encode())

    def test_sql_block_and_inline_include(self) -> None:
        source = f"/* {COPYRIGHT} SPDX-License-Identifier: MIT */ \\i sql/base.sql"
        expected = f"-- {COPYRIGHT}\n-- {LICENSE}.\n \\i sql/base.sql"
        self.assertEqual(self.fix(".sql", source.encode()), expected.encode())

    def test_sql_removes_spdx_and_preserves_statements(self) -> None:
        source = (
            f"-- {COPYRIGHT}\n-- {LICENSE}.\n-- SPDX-License-Identifier: MIT\n\n"
            "SELECT 'Copyright (c) Another Author. SPDX-License-Identifier: MIT';\n"
        ).encode()
        self.assertEqual(
            self.fix(".sql", source),
            source.replace(b"-- SPDX-License-Identifier: MIT\n", b""),
        )

    def test_add_missing_requires_explicit_confirmation(self) -> None:
        with self.assertRaisesRegex(ValueError, "confirm authorship"):
            normalize(Path("example.sql"), b"SELECT 1;")
        for suffix, marker in ((".rs", "//"), (".sql", "--"), (".sh", "#")):
            with self.subTest(suffix=suffix):
                expected = f"{marker} {COPYRIGHT}\n{marker} {LICENSE}.\n\nbody"
                self.assertEqual(self.fix(suffix, b"body", True), expected.encode())

    def test_shebang_and_executable_body_are_preserved(self) -> None:
        for suffix in (".sh", ".bash", ""):
            source = b"#!/bin/sh\nset -eu\nprintf '%s\\n' ok\n"
            result = self.fix(suffix, source, True)
            self.assertTrue(result.startswith(b"#!/bin/sh\n# Copyright"))
            self.assertTrue(result.endswith(source.split(b"\n", 1)[1]))

    def test_shebang_without_final_newline(self) -> None:
        self.assertTrue(
            self.fix(".sh", b"#!/bin/sh", True).startswith(b"#!/bin/sh\n# Copyright")
        )

    def test_existing_copyright_in_source_is_not_a_header(self) -> None:
        source = f"SELECT '{COPYRIGHT}';".encode()
        with self.assertRaisesRegex(ValueError, "missing copyright"):
            normalize(Path("example.sql"), source)
        self.assertTrue(self.fix(".sql", source, True).endswith(source))

    def test_third_party_only_is_never_relabelled(self) -> None:
        source = (
            b"/*\n * Copyright 2025 Example Contributors\n"
            b" * SPDX-License-Identifier: Apache-2.0\n */\nint example;\n"
        )
        result, third_party = normalize(Path("example.c"), source, True)
        self.assertEqual(result, source)
        self.assertTrue(third_party)

    def test_third_party_notice_without_symbol_or_year_is_preserved(self) -> None:
        source = b"/* Copyright Example Contributors */\nint example;\n"
        result, third_party = normalize(Path("example.c"), source, True)
        self.assertEqual(result, source)
        self.assertTrue(third_party)

    def test_compact_c_notice_uses_the_c_block_style(self) -> None:
        source = f"/* {COPYRIGHT} */\nint example;\n".encode()
        expected = f"/*\n * {COPYRIGHT}\n * {LICENSE}\n */\nint example;\n".encode()
        self.assertEqual(self.fix(".c", source), expected)

    def test_mixed_ownership_retains_portions_and_license_terms(self) -> None:
        source = (
            f"/*\n * Portions {COPYRIGHT}  All rights reserved.\n"
            " * Portions Copyright (c) 2020 Example Contributors\n"
            " * Permission to use, copy, modify, and distribute this software.\n */\n"
        ).encode()
        result = self.fix(".h", source)
        self.assertIn(f" * Portions {COPYRIGHT}\n * {LICENSE}\n".encode(), result)
        self.assertTrue(result.endswith(source.split(b"\n", 2)[2]))

    def test_notice_after_long_description(self) -> None:
        source = (
            "/*\n"
            + " * Description.\n" * 100
            + f" * {COPYRIGHT}  All rights reserved.\n */\nint example;\n"
        ).encode()
        self.assertIn(LICENSE.encode(), self.fix(".c", source))

    def test_malformed_or_conflicting_notice_requires_review(self) -> None:
        for notice in (
            f"/* {COPYRIGHT} SPDX-License-Identifier: Apache-2.0 */",
            "/* Copyright (c) 2025 Microsoft Corporation. */",
            "/* unterminated",
        ):
            with self.subTest(notice=notice):
                with self.assertRaises(ValueError):
                    normalize(Path("example.c"), notice.encode(), True)

    def test_bom_crlf_and_missing_final_newline_are_preserved(self) -> None:
        source = b"\xef\xbb\xbf#!/bin/sh\r\nprintf ok"
        result = self.fix(".sh", source, True)
        self.assertTrue(result.startswith(b"\xef\xbb\xbf#!/bin/sh\r\n"))
        self.assertTrue(result.endswith(b"printf ok"))
        self.assertNotIn(b"\n", result.replace(b"\r\n", b""))

    def test_mixed_line_endings_are_reported(self) -> None:
        with self.assertRaisesRegex(ValueError, "mixed line endings"):
            normalize(Path("example.sql"), b"SELECT 1;\r\nSELECT 2;\n", True)

    def test_nested_rust_comment_is_not_partially_rewritten(self) -> None:
        source = f"/* {COPYRIGHT}\n/* details */\n*/\nfn example() {{}}\n".encode()
        with self.assertRaisesRegex(ValueError, "nested leading block"):
            normalize(Path("example.rs"), source, True)

    def test_empty_file(self) -> None:
        expected = f"/*\n * {COPYRIGHT}\n * {LICENSE}\n */\n"
        self.assertEqual(self.fix(".c", b"", True), expected.encode())

    def test_header_only_file_has_no_blank_lines_at_eof(self) -> None:
        source = f"-- {COPYRIGHT}\n-- {LICENSE}.\n\n".encode()
        self.assertEqual(self.fix(".sql", source), source.rstrip() + b"\n")

    def test_python_docstring_and_future_import_remain_unchanged(self) -> None:
        source = b'"""Module documentation."""\nfrom __future__ import annotations\nvalue = 1\n'
        result = self.fix(".py", source, True)
        self.assertTrue(result.startswith(f"# {COPYRIGHT}\n# {LICENSE}.\n".encode()))
        self.assertEqual(ast.dump(ast.parse(source)), ast.dump(ast.parse(result)))

    def test_python_shebang_and_encoding_cookie_stay_at_the_front(self) -> None:
        source = (
            b'#!/usr/bin/env python3\n# coding: latin-1\n"""caf\xe9"""\nvalue = 1\n'
        )
        result = self.fix(".py", source, True)
        self.assertTrue(result.startswith(source.split(b'"""', 1)[0]))
        self.assertTrue(result.endswith(b'"""caf\xe9"""\nvalue = 1\n'))
        self.assertEqual(ast.dump(ast.parse(source)), ast.dump(ast.parse(result)))

    def test_python_cookie_is_preserved_when_it_follows_a_copyright_line(self) -> None:
        source = (
            f"# {COPYRIGHT} All rights reserved.\n# coding: utf-8\n"
            '"""Module documentation."""\n'
        ).encode()
        result = self.fix(".py", source)
        self.assertTrue(
            result.startswith(
                f"# coding: utf-8\n# {COPYRIGHT}\n# {LICENSE}.\n".encode()
            )
        )
        self.assertEqual(ast.dump(ast.parse(source)), ast.dump(ast.parse(result)))

    def test_python_bom_crlf_and_cookie_are_preserved(self) -> None:
        source = b"\xef\xbb\xbf#!/usr/bin/python3\r\n# coding: utf-8\r\nvalue = 1"
        result = self.fix(".py", source, True)
        self.assertTrue(
            result.startswith(b"\xef\xbb\xbf#!/usr/bin/python3\r\n# coding: utf-8\r\n")
        )
        self.assertNotIn(b"\n", result.replace(b"\r\n", b""))
        self.assertTrue(result.endswith(b"value = 1"))

    def test_python_third_party_docstring_is_not_relabelled(self) -> None:
        source = b'"""Copyright Example Contributors.\nLicensed under the MIT License.\n"""\n'
        result, third_party = normalize(Path("example.py"), source, True)
        self.assertEqual(result, source)
        self.assertTrue(third_party)

    def test_python_third_party_header_and_cookie_are_not_reordered(self) -> None:
        source = (
            b"# Copyright Example Contributors.\n# coding: latin-1\nvalue = 'caf\xe9'\n"
        )
        result, third_party = normalize(Path("example.py"), source, True)
        self.assertEqual(result, source)
        self.assertTrue(third_party)

    def test_python_microsoft_docstring_is_preserved(self) -> None:
        source = f'"""{COPYRIGHT}\nModule documentation.\n"""\n'.encode()
        result = self.fix(".py", source)
        self.assertTrue(result.startswith(f"# {COPYRIGHT}\n# {LICENSE}.\n".encode()))
        self.assertEqual(ast.dump(ast.parse(source)), ast.dump(ast.parse(result)))

    def test_makefile_recipes_and_variables_are_preserved(self) -> None:
        source = b"VALUE := hello\nall:\n\t@echo $(VALUE)\n"
        for name in (
            "Makefile",
            "Makefile.global",
            "GNUmakefile",
            "makefile",
            "rules.mk",
        ):
            with self.subTest(name=name):
                result, _ = normalize(Path(name), source, True)
                self.assertEqual(
                    result, f"# {COPYRIGHT}\n# {LICENSE}.\n\n".encode() + source
                )
                self.assertEqual(normalize(Path(name), result)[0], result)

    def test_cargo_makefile_uses_hash_comments(self) -> None:
        source = b'[tasks.build]\ncommand = "cargo"\nargs = ["build"]\n'
        result, _ = normalize(Path("Makefile.toml"), source, True)
        self.assertEqual(result, f"# {COPYRIGHT}\n# {LICENSE}.\n\n".encode() + source)
        self.assertEqual(normalize(Path("Makefile.toml"), result)[0], result)

    def test_encoding_text_inside_python_strings_is_not_a_cookie(self) -> None:
        for source in (
            '"""Module documentation\n# coding: utf-8\nretained text\n"""\nvalue = 1\n',
            'value = """String data\n# coding: latin-1\nretained text\n"""\n',
        ):
            with self.subTest(source=source):
                result = self.fix(".py", source.encode(), True)
                self.assertEqual(
                    ast.dump(ast.parse(source)), ast.dump(ast.parse(result))
                )
                self.assertTrue(result.endswith(source.encode()))

    def test_non_mit_expressions_are_refused_in_every_header_position(self) -> None:
        for declaration in (
            "MIT OR Apache-2.0",
            "MIT AND BSD-3-Clause",
            "MIT-0",
            "Apache-2.0",
        ):
            for source in (
                f"// {COPYRIGHT}\n// SPDX-License-Identifier: {declaration}\nfn main() {{}}\n",
                f"/* {COPYRIGHT} */\n/* SPDX-License-Identifier: {declaration} */\nfn main() {{}}\n",
                f"// SPDX-License-Identifier: {declaration}\nfn main() {{}}\n",
            ):
                with self.subTest(declaration=declaration, source=source):
                    with self.assertRaisesRegex(ValueError, "license|SPDX"):
                        normalize(Path("example.rs"), source.encode(), True)

    def test_non_mit_license_sentence_is_not_relabelled(self) -> None:
        source = f"// {COPYRIGHT}\n// Licensed under the Apache License, Version 2.0.\nfn main() {{}}\n"
        with self.assertRaisesRegex(ValueError, "license|License"):
            normalize(Path("example.rs"), source.encode())

    def test_mixed_owner_license_notices_are_preserved(self) -> None:
        foreign_notice = (
            " * Copyright Example Contributors\n"
            " * Licensed under the MIT License.\n"
            " * SPDX-License-Identifier: MIT\n"
        )
        source = f"/*\n * {COPYRIGHT} All rights reserved.\n{foreign_notice} */\nint value;\n"
        result = self.fix(".c", source.encode())
        self.assertIn(foreign_notice.encode(), result)
        self.assertIn(f" * {COPYRIGHT}\n * {LICENSE}\n".encode(), result)

    def test_rust_documentation_is_not_rewritten(self) -> None:
        for documentation in (
            f"/*! {COPYRIGHT}\nModule documentation.\n*/\n",
            f"/**\n * {COPYRIGHT}\n * Item documentation.\n */\n",
            f"//! {COPYRIGHT}\n//! Module documentation.\n",
            f"/// {COPYRIGHT}\n/// Item documentation.\n",
        ):
            with self.subTest(documentation=documentation):
                source = (documentation + "pub fn example() {}\n").encode()
                result = self.fix(".rs", source)
                self.assertTrue(
                    result.startswith(f"// {COPYRIGHT}\n// {LICENSE}.\n".encode())
                )
                self.assertTrue(result.endswith(source))

    def test_adjacent_rust_documentation_stays_documentation(self) -> None:
        for documentation in (
            "//! Module documentation.\n",
            "/// Item documentation.\n",
        ):
            source = f"// {COPYRIGHT} All rights reserved.\n{documentation}pub fn example() {{}}\n"
            result = self.fix(".rs", source.encode())
            self.assertTrue(
                result.endswith((documentation + "pub fn example() {}\n").encode())
            )

    def test_third_party_rust_documentation_is_not_relabelled(self) -> None:
        for documentation in (
            "/*! Copyright Example Contributors\nDocumentation.\n*/\n",
            "/// Copyright Example Contributors\n/// Documentation.\n",
        ):
            source = (documentation + "pub fn example() {}\n").encode()
            result, third_party = normalize(Path("example.rs"), source, True)
            self.assertEqual(result, source)
            self.assertTrue(third_party)

    def test_rust_and_makefile_shebangs_remain_first(self) -> None:
        for filename, source in (
            ("example.rs", b"#!/usr/bin/env rust-script\nfn main() {}\n"),
            ("Makefile", b"#!/usr/bin/make -f\nall:\n\t@echo ok\n"),
        ):
            with self.subTest(filename=filename):
                result, _ = normalize(Path(filename), source, True)
                self.assertTrue(result.startswith(source.split(b"\n", 1)[0] + b"\n"))
                self.assertEqual(normalize(Path(filename), result)[0], result)
                self.assertTrue(result.endswith(source.split(b"\n", 1)[1]))

    def test_case_variant_microsoft_owner_is_not_a_third_party_exemption(self) -> None:
        source = b"/*\n * COPYRIGHT (c) MICROSOFT CORPORATION.\n */\nint value;\n"
        with self.assertRaisesRegex(ValueError, "Microsoft notice"):
            normalize(Path("example.c"), source)

    def test_microsoft_mention_does_not_reassign_a_foreign_notice(self) -> None:
        source = b"/*\n * Copyright Example Contributors\n * Interoperates with Microsoft Corporation software.\n */\n"
        result, foreign = normalize(Path("example.c"), source, True)
        self.assertEqual(result, source)
        self.assertTrue(foreign)

    def test_python_concatenated_third_party_docstrings_are_preserved(self) -> None:
        for source in (
            b'"""Copyright Example """ """Contributors."""\nvalue = 1\n',
            b'("""Copyright Example Contributors."""\n """Documentation.""")\nvalue = 1\n',
        ):
            with self.subTest(source=source):
                result, third_party = normalize(Path("example.py"), source, True)
                self.assertEqual(result, source)
                self.assertTrue(third_party)

    def test_python_docstring_followed_by_semicolon_keeps_program_behavior(
        self,
    ) -> None:
        source = b'"""Module documentation."""; value = 1\n'
        result = self.fix(".py", source, True)
        self.assertEqual(ast.dump(ast.parse(source)), ast.dump(ast.parse(result)))

    def test_only_physical_newlines_split_comment_lines(self) -> None:
        source = f"# {COPYRIGHT}\n# Documentation\u2028Copyright Example Contributors\nvalue = 1\n".encode()
        result = self.fix(".py", source)
        self.assertIn(
            b"# Documentation\xe2\x80\xa8Copyright Example Contributors\n", result
        )

    def test_bare_carriage_returns_are_refused_without_rewriting(self) -> None:
        with self.assertRaisesRegex(ValueError, "line endings"):
            normalize(Path("example.sh"), b"#!/bin/sh\rexit 0\r", True)


class CommandTests(unittest.TestCase):
    def setUp(self) -> None:
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.git("init", "--quiet")

    def git(self, *args: str) -> subprocess.CompletedProcess[bytes]:
        return subprocess.run(
            ["git", "-C", str(self.root), *args],
            check=True,
            capture_output=True,
        )

    def track(self, name: str, content: bytes) -> Path:
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(content)
        self.git("add", "--", name)
        return path

    def run_cli(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(SCRIPT), "--root", str(self.root), *args],
            capture_output=True,
            text=True,
            check=False,
            cwd=self.directory.name,
        )

    def test_check_fails_without_writing_then_fix_is_idempotent(self) -> None:
        path = self.track("oss/space here/example.sql", b"SELECT 1;")
        original = path.read_bytes()
        self.assertEqual(self.run_cli().returncode, 1)
        self.assertEqual(path.read_bytes(), original)
        self.assertEqual(self.run_cli("--fix").returncode, 1)
        self.assertEqual(path.read_bytes(), original)
        fixed = self.run_cli("--fix", "--add-missing")
        self.assertEqual(fixed.returncode, 0, fixed.stderr)
        check = self.run_cli("--check")
        self.assertEqual(check.returncode, 0, check.stderr)
        again = self.run_cli("--fix")
        self.assertEqual(again.returncode, 0, again.stderr)
        self.assertIn("updated 0", again.stdout)

    def test_scope_and_shell_permissions(self) -> None:
        shell = self.track("oss/scripts/postinst", b"#!/bin/sh\nexit 0\n")
        shell.chmod(0o755)
        self.git("add", "--", "oss/scripts/postinst")
        excluded = [
            self.track("outside.c", b"int untouched;"),
            self.track("oss/LICENSE", b"license notice"),
            self.track("oss/expected/result.out", b"SELECT 1;"),
        ]
        untracked = self.root / "oss/untracked.c"
        untracked.write_bytes(b"int untouched;")
        excluded.append(untracked)
        originals = {path: path.read_bytes() for path in excluded}
        result = self.run_cli(
            "--root", str(self.root / "oss"), "--fix", "--add-missing"
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(shell.stat().st_mode & 0o777, 0o755)
        for path, content in originals.items():
            self.assertEqual(path.read_bytes(), content)

    def test_standalone_checkout_uses_default_source_root(self) -> None:
        copied_script = self.track(
            "scripts/check_oss_copyright.py", SCRIPT.read_bytes()
        )
        source = self.track("module/example.c", b"int example;\n")
        with tempfile.TemporaryDirectory() as elsewhere:
            result = subprocess.run(
                [sys.executable, str(copied_script), "--fix", "--add-missing"],
                cwd=elsewhere,
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn(COPYRIGHT.encode(), source.read_bytes())

    def test_subdirectory_checkout_does_not_scan_siblings(self) -> None:
        copied_script = self.track(
            "project/scripts/check_oss_copyright.py", SCRIPT.read_bytes()
        )
        source = self.track("project/module/example.c", b"int example;\n")
        sibling = self.track("sibling/example.c", b"int untouched;\n")
        with tempfile.TemporaryDirectory() as elsewhere:
            result = subprocess.run(
                [sys.executable, str(copied_script), "--fix", "--add-missing"],
                cwd=elsewhere,
                capture_output=True,
                text=True,
                check=False,
            )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Checked 2 files", result.stdout)
        self.assertIn(COPYRIGHT.encode(), source.read_bytes())
        self.assertEqual(sibling.read_bytes(), b"int untouched;\n")

    def test_worktree_symlink_is_not_followed(self) -> None:
        path = self.track("oss/example.c", b"int example;")
        target = self.root / "target.c"
        target.write_bytes(b"int untouched;")
        path.unlink()
        path.symlink_to(target)
        result = self.run_cli("--fix", "--add-missing")
        self.assertEqual(result.returncode, 1)
        self.assertIn("expected a regular file", result.stderr)
        self.assertEqual(target.read_bytes(), b"int untouched;")

    def test_symlinked_parent_cannot_redirect_a_fix(self) -> None:
        path = self.track("oss/module/example.c", b"int example;\n")
        path.unlink()
        path.parent.rmdir()
        with tempfile.TemporaryDirectory() as directory:
            target = Path(directory) / "example.c"
            target.write_bytes(b"int untouched;\n")
            path.parent.symlink_to(directory, target_is_directory=True)
            result = self.run_cli("--fix", "--add-missing")
            self.assertEqual(result.returncode, 1)
            self.assertIn("symlinked components", result.stderr)
            self.assertEqual(target.read_bytes(), b"int untouched;\n")

    def test_fix_replaces_the_file_instead_of_writing_through_aliases(self) -> None:
        path = self.track("oss/example.c", b"int example;\n")
        with tempfile.TemporaryDirectory() as directory:
            alias = Path(directory) / "example.c"
            os.link(path, alias)
            result = self.run_cli("--fix", "--add-missing")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(alias.read_bytes(), b"int example;\n")
            self.assertIn(COPYRIGHT.encode(), path.read_bytes())

    def test_failed_publication_keeps_the_original(self) -> None:
        path = self.track("oss/example.c", b"int example;\n")
        errors = io.StringIO()
        with mock.patch("os.replace", side_effect=OSError("full")):
            with contextlib.redirect_stdout(io.StringIO()):
                with contextlib.redirect_stderr(errors):
                    result = checker.main(
                        ["--root", str(self.root), "--fix", "--add-missing"]
                    )
        self.assertEqual(result, 1)
        self.assertIn("full", errors.getvalue())
        self.assertEqual(path.read_bytes(), b"int example;\n")
        self.assertEqual(list(path.parent.iterdir()), [path])

    def test_save_during_a_fix_is_not_overwritten(self) -> None:
        path = self.track("oss/example.c", b"int example;\n")
        saved = b"int saved_while_fixing;\n"

        def save_then_normalize(*args: Any) -> tuple[bytes, bool]:
            path.write_bytes(saved)
            return normalize(*args)

        errors = io.StringIO()
        with mock.patch.object(checker, "normalize", save_then_normalize):
            with contextlib.redirect_stdout(io.StringIO()):
                with contextlib.redirect_stderr(errors):
                    result = checker.main(
                        ["--root", str(self.root), "--fix", "--add-missing"]
                    )
        self.assertEqual(result, 1)
        self.assertIn("changed while being fixed", errors.getvalue())
        self.assertEqual(path.read_bytes(), saved)
        self.assertEqual(list(path.parent.iterdir()), [path])

    def test_repository_root_alias_is_supported(self) -> None:
        path = self.track("oss/example.c", b"int example;\n")
        with tempfile.TemporaryDirectory() as directory:
            alias = Path(directory) / "checkout"
            alias.symlink_to(self.root, target_is_directory=True)
            result = self.run_cli("--root", str(alias), "--fix", "--add-missing")
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(COPYRIGHT.encode(), path.read_bytes())

    def test_deleted_tracked_file_is_still_skipped(self) -> None:
        deleted = self.track("oss/deleted.c", b"int deleted;\n")
        deleted.unlink()
        self.track("oss/present.c", b"int present;\n")
        result = self.run_cli("--fix", "--add-missing")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Checked 1 files", result.stdout)
        self.assertFalse(deleted.exists())

    def test_nonregular_worktree_file_is_rejected(self) -> None:
        path = self.track("oss/example.c", b"int example;\n")
        path.unlink()
        path.mkdir()
        result = self.run_cli("--fix", "--add-missing")
        self.assertEqual(result.returncode, 1)
        self.assertIn("expected a regular file", result.stderr)

    def test_invalid_mode_and_empty_scope_fail(self) -> None:
        self.assertNotEqual(self.run_cli("--add-missing").returncode, 0)
        result = self.run_cli()
        self.assertEqual(result.returncode, 1)
        self.assertIn("no tracked OSS source files", result.stderr)

    def test_noncanonical_header_fails_check_without_writing(self) -> None:
        original = f"-- {COPYRIGHT} All rights reserved.\nSELECT 1;\n".encode()
        path = self.track("oss/example.sql", original)
        result = self.run_cli()
        self.assertEqual(result.returncode, 1)
        self.assertIn("noncanonical", result.stderr)
        self.assertEqual(path.read_bytes(), original)

    def test_language_filter_does_not_touch_later_migration_stages(self) -> None:
        shell = self.track("oss/script.sh", b"#!/bin/sh\nexit 0\n")
        makefile = self.track("oss/Makefile", b"all:\n\t@echo hello\n")
        python = self.track("oss/example.py", b"value = 1\n")
        sql = self.track("oss/example.sql", b"SELECT 1;\n")
        result = self.run_cli(
            "--fix", "--add-missing", "--languages", "shell", "makefile"
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Checked 2 files", result.stdout)
        self.assertIn(COPYRIGHT.encode(), shell.read_bytes())
        self.assertIn(COPYRIGHT.encode(), makefile.read_bytes())
        self.assertEqual(python.read_bytes(), b"value = 1\n")
        self.assertEqual(sql.read_bytes(), b"SELECT 1;\n")
        self.assertEqual(self.run_cli("--languages", "shell", "makefile").returncode, 0)
        self.assertEqual(self.run_cli().returncode, 1)

    def test_python_and_makefile_discovery(self) -> None:
        names = (
            "oss/example.py",
            "oss/types.pyi",
            "oss/Makefile",
            "oss/Makefile.global",
            "oss/Makefile.toml",
            "oss/GNUmakefile",
            "oss/makefile",
            "oss/rules.mk",
        )
        for name in names:
            self.track(name, b"")
        self.track("oss/scripts/runner", b"#!/usr/bin/env python3\npass\n")
        result = self.run_cli(
            "--fix", "--add-missing", "--languages", "python", "makefile"
        )
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Checked 9 files", result.stdout)
        self.assertEqual(
            self.run_cli("--languages", "python", "makefile").returncode, 0
        )

    def test_unknown_and_empty_language_selections_fail(self) -> None:
        self.track("oss/example.c", b"int example;\n")
        self.assertNotEqual(self.run_cli("--languages", "unknown").returncode, 0)
        self.assertNotEqual(self.run_cli("--languages").returncode, 0)
        result = self.run_cli("--languages", "python")
        self.assertEqual(result.returncode, 1)
        self.assertIn("no tracked OSS source files", result.stderr)

    def test_vendored_forks_are_skipped(self) -> None:
        self.track("oss/libs/upstream/FORK_METADATA.toml", b"")
        vendored = [
            self.track("oss/libs/upstream/crates/lib.rs", b"pub fn f() {}\n"),
            self.track("oss/libs/upstream/scripts/run", b"#!/bin/sh\nexit 0\n"),
            self.track(
                "oss/libs/upstream/header.c",
                f"/* {COPYRIGHT} All rights reserved. */\nint x;\n".encode(),
            ),
        ]
        originals = {path: path.read_bytes() for path in vendored}
        owned = self.track("oss/libs/upstream_tool.rs", b"pub fn g() {}\n")
        result = self.run_cli("--fix", "--add-missing")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("Checked 1 files", result.stdout)
        for path, original in originals.items():
            self.assertEqual(path.read_bytes(), original)
        self.assertIn(COPYRIGHT.encode(), owned.read_bytes())
        self.assertEqual(self.run_cli().returncode, 0)


class IncludeShimTests(unittest.TestCase):
    HEADER = f"-- {COPYRIGHT}\n-- {LICENSE}.\n\n"
    BLOCK = f"/*\n * {COPYRIGHT}\n * {LICENSE}\n */\n"
    CASES = (
        ("\\i sql/example.sql", True),
        (HEADER + "\\i sql/example.sql\n", True),
        (f"/* {COPYRIGHT} */ \\i sql/example.sql", True),
        (BLOCK + "\\i sql/example.sql\n", True),
        (HEADER + "\\i sql/example.sql\nSELECT 1;\n", False),
        (HEADER + "\\i sql/example.sql\n\\i sql/example.sql\n", False),
        (BLOCK + "\\i sql/example.sql\nSELECT 1; /* note */\n", False),
    )

    def fixture(self, root: Path, schedule: str, output: str) -> Path:
        (root / "sql").mkdir()
        (root / "expected").mkdir()
        (root / schedule).write_text("test: example example_pg16\n")
        for name in ("example", "example_pg16"):
            (root / "expected" / (name + ".out")).write_text(output)
        (root / "sql/example.sql").write_text(output)
        return root / "sql/example_pg16.sql"

    def test_validator_accepts_headered_include_but_rejects_extra_statements(
        self,
    ) -> None:
        validator = SCRIPT.parent.parent / (
            "pg_documentdb/src/test/regress/validate_test_output.sh"
        )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            shim = self.fixture(
                root,
                "basic_schedule",
                "SET documentdb.next_collection_id TO 100;\n"
                "SET documentdb.next_collection_index_id TO 100;\n",
            )
            for source, valid in self.CASES:
                with self.subTest(source=source):
                    shim.write_text(source)
                    result = subprocess.run(
                        ["bash", str(validator), "16", "."],
                        cwd=root,
                        capture_output=True,
                        text=True,
                        check=False,
                    )
                    if valid:
                        self.assertEqual(
                            result.returncode, 0, result.stdout + result.stderr
                        )
                    else:
                        self.assertNotEqual(result.returncode, 0)
                        self.assertIn("Duplicate CollectionId", result.stdout)

    def test_distributed_validator_recognizes_headered_include_shims(self) -> None:
        source_validator = SCRIPT.parent.parent / (
            "internal/pg_documentdb_distributed/src/test/regress/"
            "validate_test_output.sh"
        )
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            # The distributed validator reads tests next to its own location.
            validator = root / source_validator.name
            validator.write_bytes(source_validator.read_bytes())
            shim = self.fixture(
                root,
                "basic_schedule_core",
                "SET citus.next_shard_id TO 1000;\n"
                "SET documentdb.next_collection_id TO 100;\n"
                "SET documentdb.next_collection_index_id TO 100;\n",
            )
            for source, valid in self.CASES:
                with self.subTest(source=source):
                    shim.write_text(source)
                    # Later suite-wide checks need real baselines, so assert the
                    # shim decision the validator logs rather than its exit code.
                    result = subprocess.run(
                        ["bash", str(validator), "16"],
                        cwd=root,
                        capture_output=True,
                        text=True,
                        check=False,
                    )
                    skipped = (
                        "Skipping test file prefix validation on "
                        "'example_pg16.sql' due to it being a simple test"
                    )
                    reached = (
                        "Skipping duplicate collectionId check for example_pg16.sql"
                    )
                    self.assertIn(reached, result.stdout, result.stderr)
                    if valid:
                        self.assertIn(skipped, result.stdout)
                    else:
                        self.assertNotIn(skipped, result.stdout)


if __name__ == "__main__":
    unittest.main()
