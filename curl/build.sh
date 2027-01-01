#!/usr/bin/env bash
# Build curl, .build/out/curl/libcurl.so. One build serves every version of PHP.
set -euo pipefail
source "$(dirname "$0")/../toolchain/env.sh"
source "$ROOT/curl/release"
GLUE="$ROOT/curl/glue" W="$WORK/curl"
say "curl $VERSION-$BUILD"
rm -rf "$W" && mkdir -p "$W/parts" "$W/include/nettle" "$OUT/curl"
cp -a --reflink=auto "$ROOT/curl/src" "$W/src"
# Git sets new times at checkout. Make must not conclude that generated files are out of date.
find "$W/src" -exec touch -h -d @1 {} +
cd "$W"
export CFLAGS="$CFLAGS -fvisibility=default" # PHP has to see its functions
# phox does TLS, and glue/phox.c lets curl ask for it. It goes where curl has its backend for
# rustls. configure would look for that library, so it is told that there is no TLS at all.
"$WIT_BINDGEN" c --out-dir bindings "$GLUE/tls.wit" >/dev/null
cp "$GLUE/phox.c" src/lib/vtls/rustls.c
export CPPFLAGS="-DUSE_RUSTLS -I$W -I$W/bindings"
# It also wants hash functions from someone else, such as Nettle.
for header in md5 sha2 version; do echo '#include "phox_hash.h"' > "include/nettle/$header.h"; done
CPPFLAGS="$CPPFLAGS -I$W/include -I$GLUE -DCURL_HAVE_MD5 -DUSE_GNUTLS_MD5 -DCURL_HAVE_SHA256 -DUSE_GNUTLS_SHA256"
# A box has no threads, pipes or Unix sockets.
quiet configure.log src/configure --host=wasm32-wasi --build=x86_64-pc-linux-gnu --prefix="$W/install" \
  --disable-shared --enable-static --disable-symbol-hiding --without-ssl \
  --disable-threaded-resolver --disable-socketpair --disable-unix-sockets --disable-ldap \
  --without-libpsl --without-brotli --without-zstd --without-zlib --without-nghttp2 --without-libidn2 \
  --disable-manual --disable-docs
quiet make.log make -j"$(nproc)" -C lib
$CC $CFLAGS -c bindings/tls.c -o parts/phox_tls.o
$CC $CFLAGS -I"$GLUE" -c "$GLUE/phox_hash.c" -o parts/phox_hash.o
cp bindings/tls_component_type.o parts/
"$AR" r lib/.libs/libcurl.a parts/*.o
# PHP is compiled against these headers, and its configure tries the library.
quiet install.log make -C lib install
quiet install.log make -C include install
quiet install.log make install-pkgconfigDATA
quiet install.log make install-binSCRIPTS # curl-config, for PHP before 7.4
rm parts/* && cd parts && "$AR" x ../lib/.libs/libcurl.a
$CC $CFLAGS -shared -Wl,--experimental-pic -Wl,--no-gc-sections -Wl,--export-dynamic \
  ./*.o $LDFLAGS -Wno-unused-command-line-argument -o "$OUT/curl/libcurl.so"
ls -l "$OUT/curl/libcurl.so"
