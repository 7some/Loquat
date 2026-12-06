#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Orchid Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Self-check for tools/comments.py: python3 tools/comments_test.py"""

import contextlib
import io
import os
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import comments as c

SRC = """// SPDX-License-Identifier: GPL-3.0-or-later

namespace A {

// Leading comment
// on two lines.
int f() {
    // Only line in the block start.

    const char* s = "http://not-a-comment"; // trailing
    const u64 v = 0x3'00030000; // the title's version
    const char q = '"';
    auto raw = R"(/* not a comment */)";
    return a/*glue*/b;
}

/* block
   comment */
int g;

// clang-format off
} // namespace A
"""

EXPECTED = """// SPDX-License-Identifier: GPL-3.0-or-later

namespace A {

int f() {
    const char* s = "http://not-a-comment";
    const u64 v = 0x3'00030000;
    const char q = '"';
    auto raw = R"(/* not a comment */)";
    return a b;
}

int g;

// clang-format off
}
"""

assert c.comment_lines("x.h", SRC) == 9, c.comment_lines("x.h", SRC)
assert c.strip("x.h", SRC) == EXPECTED, c.strip("x.h", SRC)
assert c.code_tokens("x.h", EXPECTED) == c.code_tokens("x.h", SRC)
assert [b[0] for b in c.blocks("x.h", SRC)] == [5, 8, 10, 11, 14, 17, 22]
assert c.comment_lines("x.kt", 'val s = """// not\n"""\n// yes\n') == 1

# Repetition comments: a short comment that is exactly an identifier or string of its code.
REP = [
    "    // Library",                              # 1
    '    auto* library = section(tr("Library"));',  # 2 repeats the comment above
    "    // returns true",                          # 3 no identifier matches
    "    return true;",                             # 4
    '    auto* folders = section(tr("Folders")); // Folders',  # 5 trailing repeat
    "    // the count is kept across frames",       # 6 too long to be a repetition
    "    count = 0;",                               # 7
]
assert c.repetition_hits(REP, 0, 0) == [1], c.repetition_hits(REP, 0, 0)
assert c.repetition_hits(REP, 2, 2) == [], c.repetition_hits(REP, 2, 2)
assert c.repetition_hits(REP, 4, 4) == [5], c.repetition_hits(REP, 4, 4)
assert c.repetition_hits(REP, 5, 5) == [], c.repetition_hits(REP, 5, 5)


def _git(repo, *args):
    return subprocess.run(["git", "-C", repo, *args], capture_output=True, text=True,
                          check=True).stdout.strip()


with tempfile.TemporaryDirectory() as tmp:
    _git(tmp, "init", "-q")
    _git(tmp, "config", "user.name", "Test")
    _git(tmp, "config", "user.email", "test@example.com")
    src = os.path.join(tmp, "src", "sample.cpp")
    os.makedirs(os.path.dirname(src), exist_ok=True)
    with open(src, "w", encoding="utf-8") as f:
        f.write("int base_value = 0;\n")
    _git(tmp, "add", "src/sample.cpp")
    _git(tmp, "commit", "-q", "-m", "base")
    base_rev = _git(tmp, "rev-parse", "HEAD")

    with open(src, "w", encoding="utf-8") as f:
        f.write("int base_value = 0;\n// Library\nint library = 1;\n")
    _git(tmp, "add", "src/sample.cpp")
    _git(tmp, "commit", "-q", "-m", "add repetition")
    buf = io.StringIO()
    with contextlib.redirect_stdout(buf):
        assert c.repetition(base=base_rev, root=tmp) == 1
        assert c.repetition(base="HEAD~1", root=tmp) == 1
    assert "src/sample.cpp:2: comment repeats its code" in buf.getvalue()
    old_root = c.ROOT
    try:
        c.ROOT = tmp
        with contextlib.redirect_stdout(io.StringIO()):
            assert c.main(["repetition", "--base", base_rev]) == 1
            assert c.main(["repetition", f"--base={base_rev}"]) == 1
            assert c.main(["repetition", "--staged", "--base", base_rev]) == 2
            assert c.main(["repetition", "--base"]) == 2
            assert c.main(["repetition", "--unknown"]) == 2
    finally:
        c.ROOT = old_root

    with open(src, "w", encoding="utf-8") as f:
        f.write("int base_value = 0;\nint library = 1;\n")
    _git(tmp, "add", "src/sample.cpp")
    _git(tmp, "commit", "-q", "-m", "remove repetition")
    assert c.repetition(base=base_rev, root=tmp) == 0
    assert c.repetition(base="HEAD~1", root=tmp) == 0

print("comments_test ok")
