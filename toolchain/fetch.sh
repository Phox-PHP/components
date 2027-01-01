#!/usr/bin/env bash
# Download the compiler and the other tools into .build/tools, and check them. Nothing else here
# needs the network, apart from the scripts that import a new version.
set -euo pipefail
FETCHING=1
source "$(dirname "$0")/env.sh"
mkdir -p "$TOOLS/downloads" && cd "$TOOLS"
get() { # url sha256 directory
  local file="downloads/${1##*/}"
  [ -d "$3" ] && return
  say "download ${1##*/}"
  [ -f "$file" ] || curl -sSfL -o "$file" "$1"
  echo "$2  $file" | sha256sum -c --quiet
  rm -rf "$3.part" && mkdir "$3.part"
  tar xf "$file" --strip-components=1 --no-same-owner -C "$3.part"
  mv "$3.part" "$3"
}
GH=https://github.com
get "$GH/WebAssembly/wasi-sdk/releases/download/wasi-sdk-$WASI_SDK_VERSION/wasi-sdk-$WASI_SDK_VERSION.0-x86_64-linux.tar.gz" "$WASI_SDK_SHA256" "wasi-sdk-$WASI_SDK_VERSION"
get "$GH/bytecodealliance/wit-bindgen/releases/download/v$WIT_BINDGEN_VERSION/wit-bindgen-$WIT_BINDGEN_VERSION-x86_64-linux.tar.gz" "$WIT_BINDGEN_SHA256" "wit-bindgen-$WIT_BINDGEN_VERSION"
# PHP's scanners are written for re2c. Without it, PHP's make keeps the generated files it came
# with, and a fix in a scanner would silently be missing.
get "$GH/skvadrik/re2c/releases/download/$RE2C_VERSION/re2c-$RE2C_VERSION.tar.xz" "$RE2C_SHA256" "re2c-$RE2C_VERSION-src"
if [ ! -x "re2c-$RE2C_VERSION/bin/re2c" ]; then
  say "build re2c $RE2C_VERSION"
  (
    # It would also build a variant for each of eleven other languages.
    others=(--disable-{dlang,golang,haskell,java,js,ocaml,python,rust,swift,vlang,zig})
    unset CC CXX AR RANLIB NM CFLAGS LDFLAGS
    mkdir -p "$WORK/re2c" && cd "$WORK/re2c"
    quiet configure.log "$TOOLS/re2c-$RE2C_VERSION-src/configure" --prefix="$TOOLS/re2c-$RE2C_VERSION" "${others[@]}"
    quiet make.log make -j"$(nproc)" install
  )
fi
command -v bison >/dev/null || { echo "bison is missing" >&2; exit 1; }
rm -f ready-* && touch "ready-$WASI_SDK_VERSION-$WIT_BINDGEN_VERSION-$RE2C_VERSION"
# The C library is a part of every box.
LIBC="$SDK/share/wasi-sysroot/lib/wasm32-wasip2"
mkdir -p "$OUT/libc"
cp "$LIBC"/{libc,libdl,libsetjmp}.so "$LIBC"/libwasi-emulated-{signal,process-clocks,mman,getpid}.so "$OUT/libc/"
