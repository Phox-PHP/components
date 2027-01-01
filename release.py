#!/usr/bin/env python3
"""What goes into a release. CI calls this, see .github/workflows/build.yml.

  release.py pack NAME     .build/out/NAME as .build/release/NAME-VERSION.tar.gz
  release.py collect DIR   complete DIR for a release. What is published already stays as it is, so
                           if a component has changed without a new number, this fails.

NAME is libc, curl or php-X.Y. A release always has all components. Its index.json says which.
"""
import gzip, hashlib, io, json, os, pathlib, re, subprocess, sys, tarfile, urllib.error, urllib.request

ROOT = pathlib.Path(__file__).resolve().parent
REPO = "https://github.com/Phox-PHP/components"
LATEST = f"{REPO}/releases/latest/download"


def settings(file):
    return dict(re.findall(r"^(\w+)=(\S*)", (ROOT / file).read_text(), re.M))


def components():
    """The version of each."""
    toolchain = settings("toolchain/versions.sh")
    found = {"libc": f"{toolchain['WASI_SDK_VERSION']}-{toolchain['LIBC_BUILD']}"}
    for release in [ROOT / "curl/release", *sorted(ROOT.glob("php/*/release"))]:
        made_of = settings(release)
        found[str(release.parent.relative_to(ROOT)).replace("/", "-")] = f"{made_of['VERSION']}-{made_of['BUILD']}"
    return found


def file_name(name, version):
    return f"{name.split('-')[0]}-{version}.tar.gz"


def published():
    try:
        with urllib.request.urlopen(f"{LATEST}/index.json") as answer:
            return json.load(answer)["components"]
    except urllib.error.HTTPError as e:
        if e.code == 404:
            return {}
        raise


def commit():
    return subprocess.run(["git", "-C", ROOT, "rev-parse", "HEAD"], check=True, capture_output=True, text=True).stdout.strip()


def code(archive):
    with tarfile.open(fileobj=io.BytesIO(archive)) as tar:
        return {f.name: tar.extractfile(f).read() for f in tar if f.name.endswith(".so")}


def pack(name):
    """The component's files for a box, and the licences that they have to come with."""
    version = components()[name]
    directory = name.replace("-", "/", 1)
    sources = {"toolchain/licences": ""} if name == "libc" else {f"{directory}/src": "", f"{directory}/opcache": "ext/opcache/"}
    licence = re.compile(r"LICEN[CS]E|COPYING|COPYRIGHT|README\.REDIST\.BINS")
    texts = {f"licences/{name}/{place}{f.relative_to(ROOT / source)}": f.read_bytes() for source, place in sources.items()
             for f in (ROOT / source).rglob("*") if licence.match(f.name) and f.is_file()}
    files = {f.name: f.read_bytes() for f in (ROOT / ".build/out" / name).glob("*.so")}
    assert files and texts, name
    files |= texts
    files[f"licences/{name}/SOURCE"] = f"{REPO}/tree/{commit()}\n".encode()
    files["licences/phox/LICENSE"] = (ROOT / "LICENSE").read_bytes()

    target = ROOT / ".build/release" / file_name(name, version)
    target.parent.mkdir(parents=True, exist_ok=True)
    with gzip.GzipFile(target, "wb", mtime=0) as zipped, tarfile.open(fileobj=zipped, mode="w") as tar:
        for path, content in sorted(files.items()):
            entry = tarfile.TarInfo(path)
            entry.size = len(content)
            tar.addfile(entry, io.BytesIO(content))
    print(target.relative_to(ROOT))


def collect(directory):
    directory, old, index, new, stale = pathlib.Path(directory), published(), {}, [], []
    for name, version in components().items():
        path = directory / file_name(name, version)
        archive = path.read_bytes()
        if name in old and old[name]["version"] == version:
            with urllib.request.urlopen(f"{LATEST}/{path.name}") as answer:
                before = answer.read()
            assert hashlib.sha256(before).hexdigest() == old[name]["sha256"], path.name
            if code(before) != code(archive):
                stale.append(f"{name} {version}")
            path.write_bytes(before)
            index[name] = old[name]
        else:
            new.append(name)
            sha256 = hashlib.sha256(archive).hexdigest()
            index[name] = {"version": version, "file": path.name, "sha256": sha256, "commit": commit()}
    if stale:
        sys.exit(f"{', '.join(stale)}: not what is published under this number. Raise its BUILD, see README.md.")
    (directory / "index.json").write_text(json.dumps({"components": index}, indent=2) + "\n")

    label = lambda name: name.split("-")[0].replace("php", "PHP") + " " + index[name]["version"].rsplit("-", 1)[0]
    (directory / "title").write_text(", ".join(label(n) for n in new if n != "libc" or new == ["libc"]))
    rows = [f"| {label(n)} | `{index[n]['file']}` | {'new' if n in new else ''} |" for n in index]
    (directory / "notes.md").write_text("\n".join(["| | | |", "|---|---|---|", *rows]) + "\n")
    print(f"new: {', '.join(new) or 'nothing'}")
    if output := os.environ.get("GITHUB_OUTPUT"):
        with open(output, "a") as f:
            f.write(f"new={'true' if new else 'false'}\n")


if __name__ == "__main__":
    command, *args = sys.argv[1:]
    {"pack": pack, "collect": collect}[command](*args)
