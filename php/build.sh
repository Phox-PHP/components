#!/usr/bin/env bash
# Build one version of PHP, .build/out/php-X.Y/libphp.so:
#   php/build.sh 7.4               all steps
#   php/build.sh 7.4 compile link  only these: source, configure, compile, link
#   php/build.sh 7.4 casts         compile once more, to look for calls that wasm does not allow
#   php/build.sh 7.4 formats       the same for numbers that are printed with a wrong size
set -euo pipefail
shopt -s nullglob
source "$(dirname "$0")/../toolchain/env.sh"
V="$1" && shift
source "$ROOT/php/$V/release"
GLUE="$ROOT/php/glue" HERE="$ROOT/php/$V" W="$WORK/php-$V" CURL="$WORK/curl/install"
S="$W/src" O="$W/build"
[ -e "$CURL/include/curl/curl.h" ] || { echo "run curl/build.sh first" >&2; exit 1; }
# The same source always gives the same file: PHP is as old as its release, and knows nothing about
# the computer that built it.
SOURCE_DATE_EPOCH="$(date -u -d "$(grep -m1 -oE '^[0-9]{2} [A-Z][a-z]{2} [0-9]{4}' "$HERE/src/NEWS")" +%s)"
export SOURCE_DATE_EPOCH PHP_UNAME=phox PROG_SENDMAIL=/usr/sbin/sendmail
at_least() { [ "$(printf '%s\n' "$1" "$V" | sort -V | head -n 1)" = "$1" ]; }

# The patched source. The one in this repository stays as it is.
step_source() {
  rm -rf "$W" && mkdir -p "$W"
  cp -a --reflink=auto "$HERE/src" "$S"
  # PHP has its own since 5.5.
  [ ! -d "$HERE/opcache" ] || cp -a --reflink=auto "$HERE/opcache" "$S/ext/opcache"
  # Git sets new times at checkout. With one time for all files, make only generates again what a
  # patch has changed.
  find "$S" -exec touch -h -d @1 {} +
  local file count=0
  if [ -e "$HERE/patches/fixes/series" ]; then
    while read -r file; do
      patch_source "$HERE/patches/fixes/$file" && count=$((count + 1))
    done < "$HERE/patches/fixes/series"
  fi
  local ours=("$HERE"/patches/phox/*.patch)
  for file in "${ours[@]}"; do patch_source "$file"; done
  echo "$count fixes and ${#ours[@]} patches for phox applied"
  at_least 7.0 || python3 "$ROOT/php/long64.py" "$S"
  # PHP's make would generate these with a PHP that is installed here. The patches bring them.
  touch "$S"/Zend/zend_vm_{execute,opcodes}.h "$S/Zend/zend_vm_opcodes.c"
  [ ! -e "$S/Zend/zend_vm_handlers.h" ] || touch "$S/Zend/zend_vm_handlers.h"
}
# git apply and not patch, as it refuses to guess where a change belongs, and knows binary files.
# Your own settings for git stay out of it, as some of them change line endings.
patch_source() {
  (cd "$S" && GIT_CEILING_DIRECTORIES="$W" GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1 git apply --whitespace=nowarn -p1 "$1") || { echo "$1 does not apply" >&2; exit 1; }
}

step_configure() {
  rm -rf "$O" && mkdir -p "$O" && cd "$O"
  # Answers that configure cannot find out while cross-compiling:
  export php_cv_shm_mmap_anon=yes     # opcache's "shared" memory is a plain allocation here
  export ac_cv_header_ucontext_h=yes  # toolchain/include/ucontext.h, see there
  at_least 7.0 || export ac_cv_sizeof_long=8 ac_cv_sizeof_long_int=8 # php/long64.py
  # It looks for these as functions, but they are macros:
  at_least 7.0 || export ac_cv_func_isnan=yes ac_cv_func_isinf=yes ac_cv_func_isfinite=yes
  if ! at_least 5.5; then
    # Its tests are in the C of 1989, where a function needs no type. It also takes the wrong guesses
    # for another system.
    local -x CFLAGS="$CFLAGS -std=gnu89" CPPFLAGS="$CFLAGS"
    export ac_cv_sizeof_size_t=4 ac_cv_sizeof_ssize_t=4 ac_cv_sizeof_ptrdiff_t=4 \
      ac_cv_func_utime_null=yes ac_cv_header_sys_poll_h=yes ac_cv_type_mbstate_t=yes
  fi
  export PKG_CONFIG_LIBDIR=../../curl/install/lib/pkgconfig PKG_CONFIG_PATH=
  local more=() cli=(--disable-cli) curl=--with-curl
  # These were a choice, back then:
  at_least 8.0 || more+=(--enable-json)
  at_least 7.4 || more+=(--enable-hash)
  ! at_least 8.6 || cli=() # embed insists on it, but make does not have to build it
  at_least 7.4 || curl+==../../curl/install
  quiet "$W/configure.log" ../src/configure --host=wasm32-wasi --build=x86_64-pc-linux-gnu \
    --disable-all --enable-embed=static --disable-cgi "${cli[@]}" --disable-phpdbg --enable-opcache \
    --enable-ctype --enable-filter --enable-tokenizer --enable-session --enable-fileinfo --enable-pdo "$curl" \
    --enable-mbstring --disable-mbregex \
    --disable-fiber-asm --disable-zend-signals --without-pcre-jit --disable-opcache-jit \
    --disable-shared --enable-static --without-valgrind --disable-gcc-global-regs \
    --with-config-file-path=/etc/phox "${more[@]}"
  # Old versions note which computer built them, and with which compiler.
  at_least 7.4 || sed -i "s/^#define PHP_UNAME .*/#define PHP_UNAME \"$PHP_UNAME\"/" main/php_config.h
  at_least 7.0 || sed -i "s/^\(#define CONFIGURE_COMMAND .*\) 'CC=.*\"$/\1\"/" main/build-defs.h
  # What opcache would have added, which this configure has never heard of. And sys_temp_dir is newer.
  at_least 5.5 || printf '#define %s\n' 'HAVE_FLOCK_LINUX 1' 'P_tmpdir "/tmp"' >> main/php_config.h
}

# Before 8.0 its name had the version in it.
if at_least 8.0; then LIBPHP=libphp; else LIBPHP="libphp${V%%.*}"; fi

step_compile() {
  cd "$O"
  local flags="${WARN:-} -D_GNU_SOURCE -include $GLUE/phox_compat.h -ferror-limit=0"
  # Without the option the lines of several compilers get mixed up, and nobody can read them.
  local make=(make -j"$(nproc)" --output-sync -f Makefile)
  if at_least 8.5; then
    quiet "$W/make.log" "${make[@]}" EXTRA_CFLAGS="$flags" "$LIBPHP.la"
  else
    # opcache can only be a file of its own there, which a box could not load. The next step takes
    # its objects instead.
    # More that configure cannot find out, and does not let us answer:
    local answers="-DHAVE_LIBDL=1 -DHAVE_SHM_MMAP_ANON=1 -DCOOKIE_SEEKER_USES_OFF64_T=1"
    if at_least 5.5; then
      echo 'opcache: $(shared_objects_opcache)' > opcache.mk
    else
      local sources=("$S"/ext/opcache/*.c "$S/ext/opcache/Optimizer/zend_optimizer.c")
      mkdir -p ext/opcache/Optimizer
      {
        echo "opcache: $(printf '%s\n' "${sources[@]}" | sed "s|^$S/||; /win32/d; s/c$/lo/" | tr '\n' ' ')"
        printf '%s\n\t%s\n' 'ext/opcache/%.lo: $(top_srcdir)/ext/opcache/%.c' \
          '$(LIBTOOL) --mode=compile $(CC) -Iext/opcache -I$(top_srcdir)/ext/opcache $(COMMON_FLAGS) $(CFLAGS_CLEAN) $(EXTRA_CFLAGS) -c $< -o $@'
      } > opcache.mk
    fi
    quiet "$W/make.log" "${make[@]}" -f opcache.mk EXTRA_CFLAGS="$flags $answers" "$LIBPHP.la" opcache
  fi
  # A fix in a scanner or parser only counts if the C file made from it changed too. All files that
  # nobody has touched are from 1970.
  local file made
  while read -r file; do
    made="${file%.*}"
    [ ! -e "$O/$made.lo" ] || [ "$(stat -c %Y "$S/$made.c")" != 1 ] || {
      echo "a patch changed $file, but $made.c is still the old one" >&2
      exit 1
    }
  done < <(cd "$S" && find . \( -name '*.re' -o -name '*.y' -o -name '*.l' \) -newermt @2)
}

step_casts() {
  O="$W/casts" WARN=-Wcast-function-type-strict
  step_configure
  step_compile
  python3 "$ROOT/php/casts.py" "$W/make.log"
}

step_formats() {
  python3 "$ROOT/php/formats.py" "$W"
}

step_link() {
  cd "$W"
  "$WIT_BINDGEN" c --out-dir bindings "$GLUE/wit" >/dev/null
  "$WIT_BINDGEN" c --out-dir bindings "$GLUE/resume" >/dev/null
  mkdir -p "$OUT/php-$V"
  local include="-I$W -I$O -I$O/main -I$O/Zend -I$O/TSRM -I$S -I$S/main -I$S/Zend -I$S/TSRM -I$S/sapi/embed"
  # Since 8.4 each database has its own scanner for SQL.
  local parser=("$S"/ext/pdo_mysql/mysql_sql_parser.[c]) opcache=()
  at_least 8.5 || opcache=($(find "$O/ext/opcache" -name '*.o' | sort))
  $CC $CFLAGS -D_GNU_SOURCE $include -Wall -Wno-unused-parameter -Wno-unused-command-line-argument \
    -include "$GLUE/phox_compat.h" -shared -Wl,--experimental-pic -Wl,--gc-sections \
    "$GLUE/phox_sapi.c" "$GLUE/pdo_mysql.c" "${parser[@]}" \
    "$GLUE/phox_compat.c" bindings/{php,resume}.c bindings/{php,resume}_component_type.o \
    "${opcache[@]}" "$O/libs/$LIBPHP.a" "$OUT/curl/libcurl.so" $LDFLAGS -ldl -lm -Wl,--error-limit=0 -o "$OUT/php-$V/libphp.so"
  ! grep -aqF -e "$ROOT" -e "$(uname -r)" "$OUT/php-$V/libphp.so" || { echo "it names this computer" >&2; exit 1; }
  ls -l "$OUT/php-$V/libphp.so"
}

say "PHP $VERSION-$BUILD"
[ $# -gt 0 ] || set -- source configure compile link
for step; do say "$step" && (step_$step); done
