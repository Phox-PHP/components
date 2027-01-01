#!/usr/bin/env python3
"""What goes into a release. CI calls this, see .github/workflows/build.yml.

  release.py check         has a component changed, but not its number?
  release.py pack NAME     .build/out/NAME as .build/release/NAME-VERSION.tar.gz
  release.py collect DIR   complete DIR for a release: what is published already stays as it is

NAME is libc, curl or php-X.Y. A release always has all components. Its index.json says which.
"""
import gzip, hashlib, io, json, os, pathlib, re, subprocess, sys, tarfile, urllib.error, urllib.request

ROOT = pathlib.Path(__file__).resolve().parent
REPO = "https://github.com/Phox-PHP/components"
LATEST = f"{REPO}/releases/latest/download"


def settings(file):
    return dict(re.findall(r"^(\w+)=(\S*)", (ROOT / file).read_text(), re.M))


def components():
    """The version of each, and the files that it is made from."""
    toolchain = settings("toolchain/versions.sh")
    found = {"libc": (f"{toolchain['WASI_SDK_VERSION']}-{toolchain['LIBC_BUILD']}", ["toolchain"])}
    shared = {"curl": ["curl", "toolchain"], "php": ["php/glue", "php/build.sh", "toolchain"]}
    for release in [ROOT / "curl/release", *sorted(ROOT.glob("php/*/release"))]:
        directory = release.parent.relative_to(ROOT)
        made_of = settings(release)
        name = str(directory).replace("/", "-")
        sources = [str(directory), *shared[directory.parts[0]]]
        found[name] = (f"{made_of['VERSION']}-{made_of['BUILD']}", sources)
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


def git(*args):
    return subprocess.run(["git", "-C", ROOT, *args], check=True, capture_output=True, text=True).stdout.strip()


def check():
    old, stale = published(), []
    for name, (version, sources) in components().items():
        if name in old and old[name]["version"] == version:
            git("fetch", "--quiet", "--depth=1", "origin", old[name]["commit"])
            if changed := git("diff", "--name-only", old[name]["commit"], "HEAD", "--", *sources):
                stale.append(name)
                print(f"{name} {version} is published, but these have changed:\n{changed}\n")
    if stale:
        sys.exit(f"raise BUILD (or LIBC_BUILD in toolchain/versions.sh) for: {', '.join(stale)}")


def pack(name):
    """The component's files for a box, and the licences that they have to come with."""
    version = components()[name][0]
    directory = name.replace("-", "/", 1)
    licences = ROOT / ("toolchain/licences" if name == "libc" else f"{directory}/src")
    texts = [f for f in licences.rglob("*") if re.match(r"LICEN[CS]E|COPYING|README\.REDIST\.BINS", f.name) and f.is_file()]
    files = {f.name: f.read_bytes() for f in (ROOT / ".build/out" / name).glob("*.so")}
    assert files and texts, name
    files |= {f"licences/{name}/{f.relative_to(licences)}": f.read_bytes() for f in texts}
    files[f"licences/{name}/SOURCE"] = f"{REPO}/tree/{git('rev-parse', 'HEAD')}\n".encode()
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
    directory, old, index, new = pathlib.Path(directory), published(), {}, []
    for name, (version, _) in components().items():
        file = file_name(name, version)
        if name in old and old[name]["version"] == version:
            index[name] = old[name]
            with urllib.request.urlopen(f"{LATEST}/{file}") as answer:
                (directory / file).write_bytes(answer.read())
        else:
            new.append(name)
            index[name] = {"version": version, "file": file, "commit": git("rev-parse", "HEAD")}
            index[name]["sha256"] = hashlib.sha256((directory / file).read_bytes()).hexdigest()
        assert hashlib.sha256((directory / file).read_bytes()).hexdigest() == index[name]["sha256"], file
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
    {"check": check, "pack": pack, "collect": collect}[command](*args)
