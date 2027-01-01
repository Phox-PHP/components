#!/usr/bin/env bash
# Put the parts of a box together in a directory, for phox --box:
#   ./box.sh 7.4 /tmp/box
set -euo pipefail
OUT="$(cd "$(dirname "$0")" && pwd)/.build/out"
[ -e "$OUT/php-$1/libphp.so" ] || { echo "run php/build.sh $1 first" >&2; exit 1; }
mkdir -p "$2"
cp "$OUT/libc"/*.so "$OUT/curl/libcurl.so" "$OUT/php-$1/libphp.so" "$2/"
