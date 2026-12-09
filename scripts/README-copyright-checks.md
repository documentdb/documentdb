# Copyright header tooling

Run from the DocumentDB source root with Python 3.8 or newer:

```sh
python3 scripts/check_oss_copyright.py --check
python3 scripts/check_oss_copyright.py --languages shell makefile python sql rust
python3 scripts/check_oss_copyright.py --fix
```

The default source root is the directory containing `scripts/`, independent of
the current working directory. `--root` selects another source directory.
Only Git-tracked files within that directory are considered, including
extensionless Shell and Python scripts. Directories containing a
`FORK_METADATA.toml` hold vendored forks and are skipped, so their upstream
headers are left unchanged. `--languages` restricts checking or fixing to the
named languages.

`--fix` normalizes existing Microsoft notices. Use `--fix --add-missing` only
after confirming Microsoft authorship of files without notices. Third-party
notices are preserved; conflicting license declarations require manual review.

`--fix` replaces each changed file through a temporary file, refuses symlinked
paths and non-regular files, and reports (without overwriting) a file saved
while it was being fixed.
Review the result with `git diff`; Git is the undo mechanism.

## Tool maintenance

```sh
python3 -m pip install -r scripts/requirements-copyright-checks.txt
python3 -m mypy --strict --python-version 3.8 scripts/check_oss_copyright.py scripts/test_check_oss_copyright.py
python3 -m black --check --target-version py38 scripts/check_oss_copyright.py scripts/test_check_oss_copyright.py
python3 scripts/test_check_oss_copyright.py -v
```

The copyright workflow runs these quality gates on Python 3.8 and 3.12.
During a staged migration, source enforcement is enabled per language as its
headers are normalized; the `--languages` example above matches the languages
CI currently checks. Do not replace the workflow's selected languages with an
unrestricted check until the remaining source batches are ready.
