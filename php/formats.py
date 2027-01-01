#!/usr/bin/env python3
"""List the calls that print a number as if it had another size: php/formats.py .build/work/php-7.0

printf("%ld %s", seconds, name) is fine where a long has 64 bits. In a box it has 32 and the time has
64, so everything after the time is read from the wrong place. This compiles the files of a finished
build once more, without a result, to let the compiler compare. It works on a copy of the source, in
which all functions that take a format say so."""
import concurrent.futures
import os
import pathlib
import re
import shlex
import shutil
import subprocess
import sys

work = pathlib.Path(sys.argv[1]).resolve()
source, copy = work / "src", work / "formats"
FUNCTION = re.compile(r"\bchar\s*\*\s*(?:\w*(?:format|fmt))?\s*(?:TSRMLS_DC)?,\s*\.\.\.\s*\)(?=\s*[;{])")
NO_CODE = re.compile(r"/\*(?s:.*?)\*/|^[ \t]*#(?:.*\\\n)*.*", re.M)
MISMATCH = re.compile(r"(\S+?):(\d+):\d+: warning: .*specifies type '([^']*)'(?: \(aka '([^']*)'\))? but the argument has "
                      r"(?:underlying )?type '([^']*)'(?: \(aka '([^']*)'\))?")


def mark(text):
    # The same without comments and lines for the preprocessor:
    code = NO_CODE.sub(lambda m: re.sub(r"[^\n]", " ", m[0]), text)
    for m in reversed(list(FUNCTION.finditer(code))):
        start = max(code.rfind(end, 0, m.start()) for end in ";{}") + 1
        start += len(code[start:]) - len(code[start:].lstrip())
        bracket, depth = m.start(), 1
        while depth and bracket > start:
            bracket -= 1
            depth += {")": 1, "(": -1}.get(code[bracket], 0)
        if depth or "FORMAT" in code[start:bracket] or re.match("typedef|#", code[start:]) or "scanf" in code[start:bracket]:
            continue
        at = code.count(",", bracket, m.start()) + 1
        text = f"{text[:start]}__attribute__((format(printf, {at}, {at + 1}))) {text[start:]}"
    return text


def size(c_type):
    if re.search(r"[*\]]|\(\*", c_type):
        return 4
    return 8 if re.search(r"long long|int64|double|float", c_type) else 4


def compile_again(arguments):
    command, skip = [], False
    for a in arguments:
        if skip or a == "-o":
            skip = not skip
        elif a not in ("-prefer-non-pic", "-prefer-pic", "-static", "-shared"):
            command.append(a.replace(str(source), str(copy)))
    command += ["-fsyntax-only", "-Wno-everything", "-Wformat", "-DZEND_CHECK_FORMAT_STRINGS"]
    done = subprocess.run(command, cwd=work / "build", capture_output=True, text=True, errors="replace")
    if done.returncode:
        sys.exit(done.stderr)
    return done.stderr


shutil.rmtree(copy, ignore_errors=True)
subprocess.run(["cp", "-a", "--reflink=auto", source, copy], check=True)
for file in (*copy.rglob("*.h"), *copy.rglob("*.c")):
    text = file.read_bytes().decode("latin1")
    # PHP 7.0 has formats of its own for its integers, as %pd.
    if (marked := re.sub(r"%p([dux])", r"%ll\1", mark(text))) != text:
        file.write_bytes(marked.encode("latin1"))

jobs = {}
for line in (work / "make.log").read_text(errors="replace").replace("\\\n", " ").splitlines():
    if "--mode=compile" in line:
        arguments = shlex.split(line.split("--mode=compile", 1)[1])
        jobs[next(a for a in arguments if re.search(r"\.[cS]$", a))] = arguments
jobs = [a for file, a in jobs.items() if file.endswith(".c")]
if not jobs:
    sys.exit("no files were compiled, so there is nothing to check")
bad = set()
with concurrent.futures.ThreadPoolExecutor(len(os.sched_getaffinity(0))) as pool:
    for output in pool.map(compile_again, jobs):
        for m in filter(None, map(MISMATCH.match, output.splitlines())):
            # %Z is PHP's own, for a value.
            if "zval" not in m[5] and size(m[4] or m[3]) != size(m[6] or m[5]):
                bad.add((m[1].replace(f"{copy}/", ""), int(m[2]), m[3], m[6] or m[5]))
shutil.rmtree(copy)
for file, line, expected, given in sorted(bad):
    print(f"{file}:{line}: prints a {given} as {expected}")
print(f"{len(jobs)} files, {len(bad)} formats of another size")
sys.exit(bool(bad))
