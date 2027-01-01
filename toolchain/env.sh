# Settings that all components are built with. Source it.
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
source "$ROOT/toolchain/versions.sh"
export LC_ALL=C             # or the order of files would depend on your language
TOOLS="$ROOT/.build/tools"   # what fetch.sh downloads
WORK="$ROOT/.build/work"     # where components are compiled
OUT="$ROOT/.build/out"       # the results, a directory for each component
SDK="$TOOLS/wasi-sdk-$WASI_SDK_VERSION"
WIT_BINDGEN="$TOOLS/wit-bindgen-$WIT_BINDGEN_VERSION/wit-bindgen"
[ -n "${FETCHING:-}" ] || [ -e "$TOOLS/ready-$WASI_SDK_VERSION-$WIT_BINDGEN_VERSION-$RE2C_VERSION" ] || {
  echo "run toolchain/fetch.sh first" >&2
  exit 1
}
export PATH="$TOOLS/re2c-$RE2C_VERSION/bin:$PATH"

export CC="$SDK/bin/clang --target=wasm32-wasip2"
export CXX="$SDK/bin/clang++ --target=wasm32-wasip2"
export AR="$SDK/bin/llvm-ar" RANLIB="$SDK/bin/llvm-ranlib" NM="$SDK/bin/llvm-nm"
# setjmp/longjmp, which PHP uses for fatal errors, as standard wasm exceptions.
SJLJ="-mllvm -wasm-enable-sjlj -mllvm -wasm-use-legacy-eh=false"
EMULATED="-D_WASI_EMULATED_SIGNAL -D_WASI_EMULATED_PROCESS_CLOCKS -D_WASI_EMULATED_MMAN -D_WASI_EMULATED_GETPID"
# Paths inside of the source must not depend on where this repository is.
export CFLAGS="${OPT:--O2} -fPIC -ffile-prefix-map=$ROOT=. $EMULATED -I$ROOT/toolchain/include $SJLJ"
export LDFLAGS="-lsetjmp -lwasi-emulated-signal -lwasi-emulated-process-clocks -lwasi-emulated-mman -lwasi-emulated-getpid"

say() { echo "== $*"; }
# A command whose output only matters when it fails. CI shows all of it, in a group to unfold.
quiet() { # log command...
  local log="$1" status=0
  shift
  if [ -n "${GITHUB_ACTIONS:-}" ]; then
    echo "::group::$(basename "$log" .log)"
    "$@" 2>&1 | tee "$log" || status=$?
    echo "::endgroup::"
  else
    "$@" > "$log" 2>&1 || status=$?
  fi
  [ "$status" = 0 ] || { tail -n 40 "$log" >&2; echo "failed, the whole output is in $log" >&2; return "$status"; }
}
