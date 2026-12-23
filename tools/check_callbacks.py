#!/usr/bin/env python3
"""User code is called from one place per callback, and nowhere else.

The runtime hands control to code it does not own in exactly two ways: onEvent
and onError. Each time it does, that code may call back in. So each is called
from a single place whose surroundings were written for that:

  _error_cb(   in OptaRuntime::tellNotices(), on the way out of a public call,
               when the queue and the registers are whole. Everything else that
               has something to say calls say(), which only notes it.
  _event_cb(   in OptaRuntime::publishIaes(), with the event being heard
               protected and found again afterwards.

A twelfth call site, added in the middle of some operation, is how a callback
that reads again corrupts the queue. This fails when one appears.

Stdlib only.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
ALLOWED = {
    "_error_cb(": ("src/OptaRuntime.cpp", "void OptaRuntime::tellNotices()"),
    "_event_cb(": ("src/OptaRuntime.cpp", "uint16_t OptaRuntime::publishIaes()"),
}


def enclosing_function(lines, index):
    for i in range(index, -1, -1):
        if re.match(r"^[A-Za-z].*\bOptaRuntime::\w+\(.*\)\s*(const\s*)?\{\s*$", lines[i]):
            return lines[i].rstrip(" {").strip()
    return None


def main():
    problems = []
    counts = {call: 0 for call in ALLOWED}
    for path in sorted((ROOT / "src").rglob("*")):
        if path.suffix not in (".cpp", ".h", ".hpp", ".ino"):
            continue
        rel = path.relative_to(ROOT).as_posix()
        lines = path.read_text(encoding="utf-8").splitlines()
        for n, line in enumerate(lines):
            code = line.split("//", 1)[0]
            for call, (allowed_file, allowed_function) in ALLOWED.items():
                if call not in code:
                    continue
                counts[call] += 1
                where = enclosing_function(lines, n)
                if rel != allowed_file or where != allowed_function:
                    problems.append(f"{rel}:{n + 1}: {call}...) called in {where or 'no function of the runtime'}; "
                                    f"only {allowed_function} may")
    for call, count in counts.items():
        if count != 1:
            problems.append(f"{call}...) is called from {count} places; exactly one is expected")
    if problems:
        print("user code is called from somewhere it should not be:")
        for p in problems:
            print("  " + p)
        return 1
    print("onEvent and onError are each called from one place, the one written for it")
    return 0


if __name__ == "__main__":
    sys.exit(main())
