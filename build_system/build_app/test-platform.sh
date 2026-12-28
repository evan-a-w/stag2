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
# Existing symlinked ancestors are valid for the build cache. The real
# cache path below must still contain the published entries.
mkdir cache-parent
ln -s cache-parent cache-link
export STAG_CACHE=1 STAG_CACHE_DIR="$tmp/cache-link/cache"
build() {
  case $compiler in
    *.mjs) "$host" "$compiler" "$@" ;;
    *) "$compiler" "$@" ;;
  esac
}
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
echo 'val answer : f32' > lib/platform.stagi
echo '(library (name adapter))' > adapter/stag
echo 'let n = 2' > adapter/value.stag
echo 'export const base = 40n' > lib/node/value.mjs
cat > lib/node/platform.stag <<'EOF'
external base : int = "base" [@@js]
let answer = F32.of_bits (U32.of_int (Int.add base Adapter.Value.n))
EOF
echo 'let answer = -0f32' > lib/portable/platform.stag
echo 'let answer = 1e-45f32' > lib/browser/platform.stag
echo 'let answer = 1f32' > lib/native/platform.stag
echo '(executable (name demo) (libraries example))' > app/stag
echo 'let _ = print_int (U32.to_int (F32.to_bits Example.Platform.answer))' > app/main.stag
echo '(library (name unrelated) (compiled_only) (select host ((native) (implementation posix/host.stag))))' > unused/stag
# Build validates every supported selection, including targets without
# interpreter branches. A benchmark run can ignore those targets.
echo 'val only : int' > unused/host.stagi
mkdir -p unused/posix
echo 'let only = 1' > unused/posix/host.stag
# Warnings from different implementations of the same logical unit each
# have to appear once across all the roots that use this library.
mkdir -p variants/{node,posix}
cat > variants/stag <<'EOF'
(library (name variants)
 (select variant
  ((js node) (implementation node/variant.stag))
  ((native posix) (implementation posix/variant.stag))))
EOF
echo 'val value : int' >variants/variant.stagi
for branch in node posix; do
  cat > "variants/$branch/variant.stag" <<'EOF'
let advise (tree : Stag.Located.t) =
  let warning = Stag.Diagnostic.At (Stag.Located.span tree, "variant", []) in
  Stag.Expansion.Expand (Stag.Located.syntax tree, [warning])
let value = let%apply.advise total = 42 in total
EOF
done
build build 2>warnings || { cat warnings; exit 1; }
for branch in node posix; do
  test "$(grep -c "variants/$branch/variant.stag:.*macro-warning:" warnings)" = 1 || { cat warnings; exit 1; }
done
build bench --interpreter
echo 'let only = missing_value' > unused/posix/host.stag
if build build 2>err; then exit 1; fi
grep -Eq '^unused/posix/host.stag:1:[0-9]+: unbound-value:' err
echo 'let only = 1' > unused/posix/host.stag
build test --interpreter unrelated
# A skipped test root still has to supply a valid library to consumers.
mkdir consumer
echo '(test (name checks) (libraries unrelated))' > consumer/stag
echo 'let _ = ()' > consumer/main.stag
if build test --interpreter checks 2>err; then exit 1; fi
grep -Fq 'unsupported-platform' err
grep -Fq 'unused/stag' err
mkdir cached
check_cache() {
  local entry
  local entries=(cache-parent/cache/v1/t3/*/*.s2bc)
  test "${#entries[@]}" -eq 3
  for entry in "${entries[@]}"; do
    if [[ $1 == cold ]]; then
      ln "$entry" cached/
    else
      test "$entry" -ef "cached/${entry##*/}"
    fi
  done
}
# Check raw f32 bits, including negative zero and the smallest subnormal.
expect_output() {
  local expected=$1 actual
  shift
  actual=$("$@")
  test "$actual" = "$expected"
}
for pass in cold warm; do
  expect_output 2147483648 build exec --interpreter demo
  build compile --target=js -o node.mjs demo
  expect_output 42 node node.mjs
  build compile --target=browser -o browser.mjs demo
  expect_output 1 node --input-type=module -e 'globalThis.__stag_host = {stdout: s => process.stdout.write(s)}; await import("./browser.mjs")'
  build compile --target=llvm -o "$pass.ll" demo
  # A miss publishes a replacement inode. Keep a hard link to the cold
  # artefacts so a rewritten entry cannot reuse the original inode.
  check_cache "$pass"
done
cmp cold.ll warm.ll
if [[ -n ${STAG2_JIT:-} ]]; then
  expect_output 1065353216 build exec --jit demo
fi
# An edit confined to the browser must leave the other artefacts warm.
echo 'let answer = 3e-45f32' > lib/browser/platform.stag
build compile --target=js -o unchanged.mjs demo
unchanged=$(node unchanged.mjs)
test "$unchanged" = 42
build compile --target=llvm -o unchanged.ll demo
cmp cold.ll unchanged.ll
check_cache warm
build compile --target=browser -o browser.mjs demo
changed=$(node --input-type=module -e 'globalThis.__stag_host = {stdout: s => process.stdout.write(s)}; await import("./browser.mjs")')
test "$changed" = 2
entries=(cache-parent/cache/v1/t3/*/*.s2bc)
test "${#entries[@]}" -eq 4
# Default AOT native test, bench, exec, and exec --js select their target branches.
build test unrelated
build test checks
build bench
expect_output 1065353216 build exec demo
expect_output 42 build exec --js demo
# Reuse the same implementation and plan in two different JS hosts.
mv app/main.stag saved-main
mv app/stag saved-stanza
echo 'let _ = print_int 123' > app/main.stag
echo '(executable (name demo))' > app/stag
build compile --target=js -o node.mjs demo
build compile --target=browser -o browser.mjs demo
expect_output browser123 node --input-type=module -e 'globalThis.__stag_host = {stdout: s => process.stdout.write("browser" + s)}; await import("./browser.mjs")'
mv saved-stanza app/stag
mv saved-main app/main.stag
echo 'let answer = true' > lib/browser/platform.stag
if build compile --target=browser -o wrong.mjs demo 2>err; then exit 1; fi
# The mismatch is reported at the shared signature's obligation.
grep -Fq 'lib/platform.stagi:1:1: type-mismatch:' err
# A source error, in contrast, must point into the selected implementation.
echo 'let answer = missing_value' > lib/browser/platform.stag
if build compile --target=browser -o wrong.mjs demo 2>err; then exit 1; fi
grep -Eq '^lib/browser/platform\.stag:[0-9]+:[0-9]+: unbound-value:' err
expect_output 2147483648 build exec --interpreter demo
expect_output 1065353216 build exec demo
echo "Platform selection and warm-cache checks passed"
