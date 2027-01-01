#!/usr/bin/env bash
# Replace a component's source with another release, exactly as it was published:
#   ./import.sh php 8.5.14 SHA256
#   ./import.sh curl 8.24.0 SHA256
# The change is staged, for you to review and commit.
set -euo pipefail
cd "$(dirname "$0")"
what="$1" version="$2" sha256="$3"
case "$what" in
  php) dir="php/${version%.*}" url="https://www.php.net/distributions/php-$version.tar.xz" ;;
  curl) dir="curl" url="https://curl.se/download/curl-$version.tar.xz" ;;
  *) echo "what is $what?" >&2; exit 1 ;;
esac
file=".build/downloads/${url##*/}"
mkdir -p .build/downloads "$dir"
[ -f "$file" ] || curl -sSfL -o "$file" "$url"
echo "$sha256  $file" | sha256sum -c --quiet

git rm -rq --cached --ignore-unmatch "$dir/src"
rm -rf "$dir/src" && mkdir "$dir/src"
tar xf "$file" --strip-components=1 --no-same-owner -C "$dir/src"
# Our own builds of the same release get a new number.
printf 'VERSION=%s\nSHA256=%s\nBUILD=1\n' "$version" "$sha256" > "$dir/release"
# The sources bring a .gitignore, which would leave out generated files such as configure.
git add -f "$dir/src" "$dir/release"

# What others will check out has to be what was published.
check="$(mktemp -d)" && trap 'rm -rf "$check"' EXIT
git ls-files -z "$dir/src" | git checkout-index -z --stdin --prefix="$check/"
mkdir "$check/published"
tar xf "$file" --strip-components=1 --no-same-owner -C "$check/published"
diff -r "$check/published" "$check/$dir/src" || { echo "git changed something" >&2; exit 1; }
echo "$dir/src is $version: $(git ls-files "$dir/src" | wc -l) files, the same as published"
