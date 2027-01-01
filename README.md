# Components

The parts that [phox](https://github.com/Phox-PHP/phox) runs, compiled to WebAssembly. Each is a file
of its own, so each can be updated alone:

| Component | Versions | Result |
|---|---|---|
| `php/` | 8.5.14, and 7.4.33 with the security fixes since its end | one `libphp.so` per version |
| `curl/` | 8.24.0 | one `libcurl.so` for every PHP |

Phox downloads them from the [latest release](https://github.com/Phox-PHP/components/releases/latest),
whose `index.json` lists the newest version of each.

## Build

On x86-64 Linux with bison, Python 3 and the usual tools for C:

```sh
toolchain/fetch.sh       # once: the compiler, nothing else needs the network
curl/build.sh
php/build.sh 7.4
./box.sh 7.4 /tmp/box    # puts the parts together, for phox --box /tmp/box
```

Everything lands in `.build`, results in `.build/out`.

## What is where

```text
php/7.4/src              what php.net released, byte for byte
php/7.4/release          which release that is, and the number of our build
php/7.4/patches/fixes    security fixes for a version that php.net no longer supports
php/7.4/patches/SKIPPED  patches from the same place that we leave out, and why
php/7.4/patches/phox     what PHP needs to run in a box, one patch for each subject
php/glue                 connects PHP to phox, for all versions
curl/src, curl/glue      the same for curl
toolchain                the compiler's version, and headers that WASI lacks
```

**Nobody edits `src`.** All changes are patches, applied to a copy in this order: `fixes`, then
`phox`. Compilers and results stay out of Git.

## Update

```sh
./import.sh php 8.5.15 SHA256      # or: curl 8.25.0 SHA256
php/fixes.sh 7.4                   # get the latest security fixes
```

Both stage the change, so `git diff --cached` shows what is new. Import first and commit, then adapt
the patches, so that the two can be read apart.

- Old versions get their fixes from [Ondřej Surý](https://salsa.debian.org/php-team/php), who
  maintains them for Debian. `patches/fixes/SOURCE` has the exact commit.
- All parts of a box must come from the same compiler. After a change in `toolchain/versions.sh`,
  build and release all of them.

## Release

CI publishes a release when a component on `main` has a new version or build number, and phox's tests
pass with it. What was published once never changes. So if a change makes
a component's file different, raise `BUILD` in its `release` file, or `LIBC_BUILD` in
`toolchain/versions.sh`. CI compares the files and tells you if you forget.

## Add a version of PHP

1. Import it. If php.net no longer supports it, write its `SKIPPED` and run `php/fixes.sh`.
2. Port the patches from the nearest version: `php/X.Y/patches/phox`.
3. `php/build.sh X.Y casts` lists the functions that PHP calls by a wrong type. Processors do not
   mind, WebAssembly ends the program.
4. `reuse lint` and [REUSE.toml](REUSE.toml): does the version bundle a library that is not listed?
5. Run phox's tests with `PHOX_BOX`, and PHP's own tests against a native build of the same source.

## Licence

Our scripts, glue and patches are under the [MIT licence](LICENSE). **Everything else keeps its own**:
curl has the curl licence, PHP the PHP licence, its engine the Zend licence, and PHP bundles about
twenty libraries with other ones. The security fixes have the licence of the code they fix.

[REUSE.toml](REUSE.toml) says which licence applies to which file, and [LICENSES](LICENSES) has the texts.
So whoever passes on a built component has to follow PHP's or curl's terms, not just ours.
