#!/usr/bin/env bash
set -euo pipefail
unset CDPATH
compiler=$1
case $compiler in /*) ;; *) compiler="$(pwd -P)/$compiler" ;; esac
case ${STAG2_JIT:-} in
  /*|'') ;;
  */*) export STAG2_JIT="$(pwd -P)/$STAG2_JIT" ;;
esac
host=$(cd -P "$(dirname "$0")/../.." && pwd)/bootstrap/node
tmp=$(mktemp -d)
tmp=$(cd -P "$tmp" && pwd)
trap 'rm -rf "$tmp"' EXIT
cd "$tmp"
export STAG_CACHE=1 STAG_CACHE_DIR="$tmp/cache"
build() { "$host" "$compiler" "$@"; }
touch stag-project
mkdir -p app lib/{node,browser,native,portable} adapter unused
cat > lib/stag <<'EOF'
(library (name example)
 (select platform
  ((js node) (implementation node/platform.stag)
             (libraries adapter) (js_externals node/value.mjs))
  ((js browser) (implementation browser/platform.stag))
  ((native posix) (implementation native/platform.stag))
  ((interpreter) (implementation portable/platform.stag))))
EOF
echo 'val answer : int' > lib/platform.stagi
echo '(library (name adapter))' > adapter/stag
echo 'let n = 2' > adapter/value.stag
echo 'export const base = 40n' > lib/node/value.mjs
cat > lib/node/platform.stag <<'EOF'
external base : int = "base" [@@js]
let answer = Int.add base Adapter.Value.n
EOF
echo 'let answer = 12' > lib/portable/platform.stag
echo 'let answer = 24' > lib/browser/platform.stag
echo 'let answer = 36' > lib/native/platform.stag
echo '(executable (name demo) (libraries example))' > app/stag
echo 'let _ = print_int Example.Platform.answer' > app/main.stag
echo '(library (name unrelated) (compiled_only) (select host ((native) (implementation posix/host.stag))))' > unused/stag
build test unrelated
# A skipped test root still has to supply a valid library to consumers.
mkdir consumer
echo '(test (name checks) (libraries unrelated))' > consumer/stag
echo 'let _ = ()' > consumer/main.stag
if build test checks 2>err; then exit 1; fi
grep -Fq 'unsupported-platform' err
grep -Fq 'unused/stag' err
mkdir cached
check_cache() {
  local entry
  local entries=(cache/v1/t3/*/*.s2bc)
  test "${#entries[@]}" -eq 3
  for entry in "${entries[@]}"; do
    if [[ $1 == cold ]]; then
      ln "$entry" cached/
    else
      test "$entry" -ef "cached/${entry##*/}"
    fi
  done
}
for pass in cold warm; do
  test "$(build exec demo)" = 12
  build compile --target=js -o node.mjs demo
  test "$(node node.mjs)" = 42
  build compile --target=browser -o browser.mjs demo
  test "$(node --input-type=module -e 'globalThis.__stag_host = {stdout: s => process.stdout.write(s)}; await import("./browser.mjs")')" = 24
  build compile --target=llvm -o "$pass.ll" demo
  # A miss publishes a replacement inode. Keep a hard link to the cold
  # artefacts so a rewritten entry cannot reuse the original inode.
  check_cache "$pass"
done
cmp cold.ll warm.ll
if [[ -n ${STAG2_JIT:-} ]]; then
  test "$(build exec --jit demo)" = 36
fi
# An edit confined to the browser must leave the other artefacts warm.
echo 'let answer = 25' > lib/browser/platform.stag
build compile --target=js -o unchanged.mjs demo
unchanged=$(node unchanged.mjs)
test "$unchanged" = 42
build compile --target=llvm -o unchanged.ll demo
cmp cold.ll unchanged.ll
check_cache warm
build compile --target=browser -o browser.mjs demo
changed=$(node --input-type=module -e 'globalThis.__stag_host = {stdout: s => process.stdout.write(s)}; await import("./browser.mjs")')
test "$changed" = 25
entries=(cache/v1/t3/*/*.s2bc)
test "${#entries[@]}" -eq 4
# Reuse the same implementation and plan in two different JS hosts.
echo 'let _ = print_int 123' > app/main.stag
echo '(executable (name demo))' > app/stag
build compile --target=js -o node.mjs demo
build compile --target=browser -o browser.mjs demo
test "$(node --input-type=module -e 'globalThis.__stag_host = {stdout: s => process.stdout.write("browser" + s)}; await import("./browser.mjs")')" = browser123
echo '(executable (name demo) (libraries example))' > app/stag
echo 'let _ = print_int Example.Platform.answer' > app/main.stag
echo 'let answer = true' > lib/browser/platform.stag
if build compile --target=browser -o wrong.mjs demo 2>err; then exit 1; fi
# The mismatch is reported at the shared signature's obligation.
grep -Fq 'lib/platform.stagi:1:1: type-mismatch:' err
# A source error, in contrast, must point into the selected implementation.
echo 'let answer = missing_value' > lib/browser/platform.stag
if build compile --target=browser -o wrong.mjs demo 2>err; then exit 1; fi
grep -Eq '^lib/browser/platform\.stag:[0-9]+:[0-9]+: unbound-value:' err
test "$(build exec demo)" = 12
echo "Platform selection and warm-cache checks passed"
