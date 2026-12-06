#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Orchid Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Self-check for tools/lint_repo.py: python3 tools/lint_repo_test.py

Each rule is fed the real pre-fix source of the bug it guards and must fire (red); the fix commit
itself must be clean (green). Both blobs are read straight from git so the fixture cannot drift
from the commit MISTAKES.md cites and stays decoupled from later changes or renames at HEAD.
"""

import contextlib
import io
import os
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import lint_repo as l

ROOT = l.ROOT

FIXTURES = [
    ("read_all_bytes_size", "a2377c53c7", "src/core/hle/service/set/system_settings_server.cpp"),
    ("empty_path_join", "298413c009", "src/core/file_sys/nup_writer.cpp"),
    ("env_path_without_absolute", "93c57a1770", "src/common/fs/path_util.cpp"),
]


def blob(rev, path, root=None):
    repo = ROOT if root is None else root
    return subprocess.run(["git", "-C", repo, "show", f"{rev}:{path}"],
                          capture_output=True, text=True, check=True).stdout


def rules_hit(path, text):
    return {name for name, _, _ in l.scan(path, text)}


def verify_fixtures(fixtures=FIXTURES, root=None):
    for name, commit, path in fixtures:
        old = blob(f"{commit}^", path, root=root)
        hit = rules_hit(path, old)
        assert name in hit, f"{name} did not fire on the pre-fix {path} at {commit}^ (hit {hit})"
        fixed = blob(commit, path, root=root)
        left = rules_hit(path, fixed)
        assert name not in left, f"{name} still fires on the fixed {path} at {commit} ({left})"
        print(f"{name}: red on {commit}^, green on {commit} ({path})")


def verify_decoupled_from_head():
    with tempfile.TemporaryDirectory() as tmp:
        def git(*args):
            return subprocess.run(["git", "-C", tmp, *args], capture_output=True, text=True,
                                  check=True).stdout.strip()

        git("init", "-q")
        git("config", "user.name", "Test")
        git("config", "user.email", "test@example.com")
        path = os.path.join(tmp, "src", "x.cpp")
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            f.write("bool f() { return v->ReadAllBytes().size() == 4; }\n")
        git("add", "src/x.cpp")
        git("commit", "-q", "-m", "pre-fix")
        with open(path, "w", encoding="utf-8") as f:
            f.write("bool f() { char b[4]; return v->ReadObject(b) == 4; }\n")
        git("add", "src/x.cpp")
        git("commit", "-q", "-m", "fix")
        fix_commit = git("rev-parse", "HEAD")
        git("rm", "-q", "src/x.cpp")
        git("commit", "-q", "-m", "remove at HEAD")
        with contextlib.redirect_stdout(io.StringIO()):
            verify_fixtures([("read_all_bytes_size", fix_commit, "src/x.cpp")], root=tmp)


def main():
    verify_fixtures(FIXTURES)
    verify_decoupled_from_head()
    print("lint_repo_test ok")


if __name__ == "__main__":
    main()
