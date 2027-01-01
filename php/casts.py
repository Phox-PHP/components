#!/usr/bin/env python3
"""List the casts that let PHP call a function as if it had another type.

Processors tolerate a call with a wrong type if the arguments fit. WebAssembly compares the types,
and ends the program if they differ. This reads what make says with -Wcast-function-type-strict,
and compares the types as WebAssembly sees them: a pointer and an int are the same to it, an int
and nothing are not. A function without named parameters, as in `long (*f)()`, is left out, as
there the compiler goes by the arguments of the call."""
import re
import sys

CAST = re.compile(r"^(\S+?):(\d+):\d+: warning: cast from '(.*?)'(?: \(aka '(.*?)'\))? to '(.*?)'(?: \(aka '(.*?)'\))? converts to incompatible function type")


def split(arguments):
    parts, depth, part = [], 0, ""
    for c in arguments:
        depth += (c in "([{<") - (c in ")]}>")
        if c == "," and depth == 0:
            parts.append(part)
            part = ""
        else:
            part += c
    return [p.strip() for p in parts + [part] if p.strip()]


def wasm(c_type):
    t = re.sub(r"\b(const|volatile|restrict|register|static)\b", "", c_type).strip()
    if re.search(r"[*\[(]", t):
        return "i32"
    if t == "void":
        return "nothing"
    if t in ("float", "double"):
        return {"float": "f32", "double": "f64"}[t]
    if re.search(r"long long|int64|zend_u?long|\boff_t|zend_off_t|time_t", t):
        return "i64"
    return "i32"  # structs are passed as a pointer


def signature(c_type):
    t = re.sub(r"__attribute__\(\(.*?\)\)", "", c_type).strip()
    m = re.match(r"^(.*?)\(\*(?:const)?\)\((.*)\)$", t) or re.match(r"^(.*?)\s*\((.*)\)$", t)
    if not m:
        sys.exit(f"cannot read the type {c_type}")
    arguments = split(m[2])
    return ([] if arguments == ["void"] else [wasm(a) for a in arguments] or None), wasm(m[1])


total, bad = 0, set()
for line in open(sys.argv[1], errors="replace"):
    m = CAST.match(line)
    if not m:
        if "converts to incompatible function type" in line:
            sys.exit(f"cannot read the warning {line}")
        continue
    total += 1
    (given, returns), (wanted, expects) = signature(m[4] or m[3]), signature(m[6] or m[5])
    if returns != expects or wanted is not None and given != wanted:
        bad.add((re.sub(r".*/src/", "", m[1]), int(m[2]), m[3], m[5]))
for file, line, given, wanted in sorted(bad):
    print(f"{file}:{line}: {given} as {wanted}")
if not total:
    sys.exit("no casts at all, so this is not what the compiler said about PHP")
print(f"{total} casts, {len(bad)} change the type")
sys.exit(bool(bad))
