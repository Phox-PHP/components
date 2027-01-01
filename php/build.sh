#!/usr/bin/env bash
# Build one version of PHP, .build/out/php-X.Y/libphp.so:
#   php/build.sh 7.4               all steps
#   php/build.sh 7.4 compile link  only these: source, configure, compile, link
set -euo pipefail
source "$(dirname "$0")/../toolchain/env.sh"
V="$1" && shift
source "$ROOT/php/$V/release"
GLUE="$ROOT/php/glue" HERE="$ROOT/php/$V" W="$WORK/php-$V" CURL="$WORK/curl/install"
S="$W/src" O="$W/build"
[ -e "$CURL/include/curl/curl.h" ] || { echo "run curl/build.sh first" >&2; exit 1; }
at_least() { [ "$(printf '%s\n' "$1" "$V" | sort -V | head -n 1)" = "$1" ]; }

# The patched source. The one in this repository stays as it is.
step_source() {
  rm -rf "$W" && mkdir -p "$O"
  cp -a --reflink=auto "$HERE/src" "$S"
  # Git sets new times at checkout. With one time for all files, make only generates again what a
  # patch has changed.
  find "$S" -exec touch -h -d @1 {} +
  local file count=0
  if [ -e "$HERE/patches/fixes/series" ]; then
    while read -r file; do
      patch_source "$HERE/patches/fixes/$file" && count=$((count + 1))
    done < "$HERE/patches/fixes/series"
  fi
  for file in "$HERE"/patches/phox/*.patch; do patch_source "$file"; done
  echo "$count fixes and $(ls "$HERE"/patches/phox/*.patch | wc -l) patches for phox applied"
  # PHP's make would generate these with a PHP that is installed here. The patches bring them.
  touch "$S"/Zend/zend_vm_{execute,opcodes}.h "$S/Zend/zend_vm_opcodes.c"
  [ ! -e "$S/Zend/zend_vm_handlers.h" ] || touch "$S/Zend/zend_vm_handlers.h"
}
# git apply and not patch, as it refuses to guess where a change belongs, and knows binary files.
patch_source() {
  (cd "$S" && GIT_CEILING_DIRECTORIES="$W" git apply --whitespace=nowarn -p1 "$1") || { echo "$1 does not apply" >&2; exit 1; }
}

step_configure() {
  cd "$O"
  # Answers that configure cannot find out while cross-compiling:
  export php_cv_shm_mmap_anon=yes     # opcache's "shared" memory is a plain allocation here
  export ac_cv_header_ucontext_h=yes  # toolchain/include/ucontext.h, see there
  export PKG_CONFIG_LIBDIR="$CURL/lib/pkgconfig" PKG_CONFIG_PATH=
  quiet "$W/configure.log" "$S/configure" --host=wasm32-wasi --build=x86_64-pc-linux-gnu \
    --disable-all --enable-embed=static --disable-cgi --disable-cli --disable-phpdbg \
    --enable-ctype --enable-filter --enable-tokenizer --enable-session --enable-fileinfo --enable-pdo --with-curl \
    --enable-mbstring --disable-mbregex \
    --disable-fiber-asm --disable-zend-signals --without-pcre-jit --disable-opcache-jit \
    --disable-shared --enable-static --without-valgrind --disable-gcc-global-regs \
    --with-config-file-path=/etc/phox
}

step_compile() {
  cd "$O"
  quiet "$W/make.log" make -j"$(nproc)" EXTRA_CFLAGS="-include $GLUE/phox_compat.h -ferror-limit=0" all
}

step_link() {
  cd "$W"
  "$WIT_BINDGEN" c --out-dir bindings "$GLUE/wit" >/dev/null
  "$WIT_BINDGEN" c --out-dir bindings "$GLUE/resume" >/dev/null
  mkdir -p "$OUT/php-$V"
  local include="-I$W -I$O -I$O/main -I$O/Zend -I$O/TSRM -I$S -I$S/main -I$S/Zend -I$S/TSRM -I$S/sapi/embed"
  $CC $CFLAGS -D_GNU_SOURCE $include -Wall -Wno-unused-parameter -Wno-unused-command-line-argument \
    -include "$GLUE/phox_compat.h" -shared -Wl,--experimental-pic -Wl,--gc-sections \
    "$GLUE/phox_sapi.c" "$GLUE/pdo_mysql.c" "$S/ext/pdo_mysql/mysql_sql_parser.c" \
    "$GLUE/phox_compat.c" bindings/{php,resume}.c bindings/{php,resume}_component_type.o \
    "$O/libs/libphp.a" "$OUT/curl/libcurl.so" $LDFLAGS -ldl -lm -Wl,--error-limit=0 -o "$OUT/php-$V/libphp.so"
  ls -l "$OUT/php-$V/libphp.so"
}

say "PHP $VERSION-$BUILD"
[ $# -gt 0 ] || set -- source configure compile link
for step; do say "$step" && (step_$step); done
