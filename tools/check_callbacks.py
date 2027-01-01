#!/usr/bin/env python3
"""Two things the runtime does in one place each, and nowhere else.

1. It hands control to code it does not own -- onEvent, onError -- from one
   place per callback, whose surroundings were written for that:

     _error_cb   called in OptaRuntime::tellNotices(), on the way out of a
                 public call, when the queue and the registers are whole.
                 Everything else that has something to say calls say().
     _event_cb   called in OptaRuntime::publishIaes(), with the event being
                 heard protected and found again afterwards.

   One more call site, in the middle of some operation, is how a callback that
   reads again corrupts the queue or keeps a loop from ending.

2. It reads how many devices and registers there are through
   SiteConfig::deviceCount() and DeviceProfile::registerCount(), which never
   say more than the tables hold. The fields themselves can be written by
   anybody; a loop that trusts one walks off the end of a table.

This does not look for a call. It looks for the NAME -- every line of src/
where `_error_cb`, `_event_cb`, `device_count` or `register_count` appears --
and each such line has to be one of the lines listed here, word for word. An
alias (`auto cb = _error_cb;`), a call in parentheses, a new loop over
`register_count`: each is a line that is not on the list, and fails. So does a
listed line that has gone missing or appears twice: then this list is out of
date, and somebody has to look.

Stdlib only.
"""
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent

# name -> {file: [the only lines where it may appear, comments stripped]}
ALLOWED = {
    "_error_cb": {
        "src/OptaRuntime.h": [
            "void onError(IaesErrorCallback callback) { _error_cb = callback; }",
            "IaesErrorCallback _error_cb = nullptr;",
        ],
        "src/OptaRuntime.cpp": [
            "if (!_error_cb) return true;",
            "if (_error_cb) _error_cb(n.who, n.text);",
        ],
    },
    "_event_cb": {
        "src/OptaRuntime.h": [
            "void onEvent(IaesEventCallback callback) { _event_cb = callback; }",
            "IaesEventCallback _event_cb = nullptr;",
        ],
        "src/OptaRuntime.cpp": [
            "if (!has_broker && !_event_cb) {",
            "if (_event_cb) {",
            "_event_cb(doc, event_type);",
        ],
    },
    "device_count": {
        "src/OptaConfig.h": [
            "uint8_t         device_count    = 0;",
            "return device_count < IAES_MAX_DEVICES ? device_count : (uint8_t)IAES_MAX_DEVICES;",
        ],
        "src/OptaRuntime.cpp": [
            "_config.device_count = _config.deviceCount();",
            "if (_config.device_count >= IAES_MAX_DEVICES) return false;",
            "_config.devices[_config.device_count++] = device;",
        ],
        # A parameter of that name, clamped where it is taken.
        "src/OptaModbus.h": [
            "void startCycle(DeviceProfile* devices, uint8_t device_count,",
        ],
        "src/OptaModbus.cpp": [
            "void OptaModbus::startCycle(DeviceProfile* devices, uint8_t device_count,",
            "_device_count = device_count < IAES_MAX_DEVICES ? device_count : (uint8_t)IAES_MAX_DEVICES;",
        ],
    },
    "register_count": {
        "src/OptaConfig.h": [
            "uint8_t         register_count  = 0;",
            "return register_count < IAES_MAX_REGISTERS ? register_count : (uint8_t)IAES_MAX_REGISTERS;",
            "if (register_count >= IAES_MAX_REGISTERS) return false;",
            "RegisterMapping& r = registers[register_count];",
            "register_count++;",
        ],
        "src/OptaRuntime.cpp": [
            "_config.devices[d].register_count = _config.devices[d].registerCount();",
        ],
    },
}


def code_lines(path):
    """(line number, code) for each line, with // comments and /* */ blocks removed."""
    in_block = False
    for n, raw in enumerate(path.read_text(encoding="utf-8").splitlines(), 1):
        line, out = raw, ""
        while line:
            if in_block:
                end = line.find("*/")
                if end < 0:
                    line = ""
                else:
                    line, in_block = line[end + 2:], False
            else:
                start, slashes = line.find("/*"), line.find("//")
                if slashes >= 0 and (start < 0 or slashes < start):
                    out, line = out + line[:slashes], ""
                elif start >= 0:
                    out, line, in_block = out + line[:start], line[start + 2:], True
                else:
                    out, line = out + line, ""
        yield n, out.strip()


def main():
    problems = []
    seen = {name: {f: {l: 0 for l in lines} for f, lines in files.items()}
            for name, files in ALLOWED.items()}
    for path in sorted((ROOT / "src").rglob("*")):
        if path.suffix not in (".cpp", ".h", ".hpp", ".ino", ".c"):
            continue
        rel = path.relative_to(ROOT).as_posix()
        for n, code in code_lines(path):
            for name in ALLOWED:
                if not re.search(r"(?<![A-Za-z0-9_])" + re.escape(name) + r"(?![A-Za-z0-9_])", code):
                    continue
                if code in seen[name].get(rel, {}):
                    seen[name][rel][code] += 1
                else:
                    problems.append(f"{rel}:{n}: `{name}` appears in a line that is not on the list: {code}")
    for name, files in seen.items():
        for rel, lines in files.items():
            for line, count in lines.items():
                if count != 1:
                    problems.append(f"{rel}: the listed line for `{name}` appears {count} times, not once: {line}")
    if problems:
        print("a callback or a count is used somewhere it should not be:")
        for p in problems:
            print("  " + p)
        return 1
    print("onEvent and onError are each called from one place, and the counts of "
          "devices and registers are read through the functions that bound them")
    return 0


if __name__ == "__main__":
    sys.exit(main())
