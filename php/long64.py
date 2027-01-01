#!/usr/bin/env python3
"""Give PHP 5 integers of 64 bits: php/long64.py .build/work/php-5.6/src

Before PHP 7 an integer of PHP is a `long` of C. That has 64 bits on any server, but 32 in
WebAssembly. This writes `long long` instead, in all of PHP's source, and adapts what goes with it:
limits, literals, conversions, and the formats that print it."""
import os
import pathlib
import re
import sys

NAMES = {
    "ulong": "unsigned long long",
    "LONG_MAX": "LLONG_MAX", "LONG_MIN": "LLONG_MIN", "ULONG_MAX": "ULLONG_MAX",
    "strtol": "strtoll", "strtoul": "strtoull", "atol": "atoll", "labs": "llabs",
}
TOKEN = re.compile(r"""
    (?P<comment> /\*.*?\*/ | //[^\n]* )
  | (?P<char>    '(?:\\.|[^'\\\n])+' )
  | (?P<string>  "(?:\\.|[^"\\\n])*" )
  | (?P<keep>    \b(?: long\s+long | long\s+double | convert_to_ex_master\(ppzv,\ long )\b )
  | (?P<long>    \blong\b )
  | (?P<name>    \b(?: %s )\b )
  | (?P<number>  \b(?: 0[xX][0-9a-fA-F]+ | [0-9]+ )[uU]?[lL][uU]?\b )
""" % "|".join(NAMES), re.X | re.S)
FORMAT = re.compile(r"(%[-+ #0]*(?:\*|\d+)?(?:\.(?:\*|\d+))?)l([diouxX])")


def widen(m):
    text = m[0]
    if m["long"]:
        return "long long"
    if m["name"]:
        return NAMES[text]
    if m["number"]:
        return re.sub("[lL]", "LL", text)
    if m["string"]:
        return FORMAT.sub(r"\1ll\2", text)
    return text


source, changed = pathlib.Path(sys.argv[1]), 0
for part in ("Zend", "TSRM", "main", "ext", "sapi/embed"):
    for file in (source / part).rglob("*"):
        if file.suffix not in (".c", ".h", ".l", ".y", ".re") or "tests" in file.parts:
            continue
        text = file.read_bytes().decode("latin1")
        if (new := TOKEN.sub(widen, text)) != text:
            # Its time tells make whether a patch has changed it.
            time = file.stat().st_mtime_ns
            file.write_bytes(new.encode("latin1"))
            os.utime(file, ns=(time, time))
            changed += 1
print(f"{changed} files have longer integers")
