#!/usr/bin/env bash
# Get the security fixes for a version that php.net no longer supports:
#   php/fixes.sh 7.4
# Ondřej Surý maintains them for Debian (https://deb.sury.org). The ones in patches/SKIPPED stay
# out. The change is staged, for you to review and commit.
set -euo pipefail
cd "$(dirname "$0")/.."
V="$1" && to="php/$V/patches/fixes" skipped="php/$V/patches/SKIPPED"
url=https://salsa.debian.org/php-team/php.git branch="debian/main/$V"
git="$(mktemp -d)" && trap 'rm -rf "$git"' EXIT
git clone -q --depth 1 --filter=blob:none --sparse --branch "$branch" "$url" "$git"
git -C "$git" sparse-checkout set debian/patches
from="$git/debian/patches"

rm -rf "$to" && mkdir -p "$to"
touch "$skipped"
mine() { sed 's/ *#.*//; /^$/d' "$1"; }
for file in $(mine "$skipped"); do
  [ -e "$from/$file" ] || { echo "$skipped names $file, which is gone" >&2; exit 1; }
done
mine "$from/series" | awk '{print $1}' | grep -vxFf <(mine "$skipped") > "$to/series"
while read -r file; do
  mkdir -p "$(dirname "$to/$file")"
  cp "$from/$file" "$to/$file"
done < "$to/series"
printf '%s\nbranch %s\ncommit %s\n' "$url" "$branch" "$(git -C "$git" rev-parse HEAD)" > "$to/SOURCE"
git add -f "$to" "$skipped"
git diff --cached --stat -- "$to" | tail -n 1
echo "$(wc -l < "$to/series") fixes, $(mine "$skipped" | wc -l) left out"
# configure comes ready-made with PHP's release, and nobody makes it again.
while read -r file; do
  ! grep -aqE '^\+\+\+ b/(.*\.m4|configure\.(ac|in))\s*$' "$to/$file" || echo "has no effect on configure: $file"
done < "$to/series"
