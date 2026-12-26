#!/usr/bin/env bash
# Hermetic end-to-end tests for stag-project dependency management.
# Zero internet access required; uses local bare git repositories and a temporary STAG_STORE.
set -euo pipefail
unset CDPATH

compiler=$(realpath "$1")
peer_compiler=${2:+$(realpath "$2")}
root=$(cd "$(dirname "$0")/../.." && pwd -P)
host="$root/bootstrap/node"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT

run_with() {
  local bin=$1
  shift
  case "$bin" in
    *.mjs) "$host" "$bin" "$@" ;;
    *) "$bin" "$@" ;;
  esac
}

run_build() {
  run_with "$compiler" "$@"
}

reject() {
  local message=$1
  shift
  local status=0
  run_build "$@" >"$work/last.out" 2>"$work/last.err" || status=$?
  if [[ "$status" -eq 0 ]]; then
    echo "Expected failure containing '$message', but command succeeded: $*" >&2
    exit 1
  fi
  if ! grep -Fq "$message" "$work/last.err"; then
    echo "Expected '$message' in stderr, got:" >&2
    cat "$work/last.err" >&2
    exit 1
  fi
}

make_bare_repo() {
  local name=$1
  local repo="$work/repos/$name.git"
  mkdir -p "$work/repos"
  git init --bare -b main "$repo" >/dev/null 2>&1
  echo "$repo"
}

commit_repo() {
  local repo=$1
  local branch=$2
  local setup_cmd=$3
  local clone="$work/clones/$(basename "$repo" .git)-$RANDOM"
  mkdir -p "$work/clones"
  git clone "$repo" "$clone" >/dev/null 2>&1
  (
    cd "$clone"
    git config user.email "test@example.com"
    git config user.name "Stag Test"
    if git show-ref --verify --quiet "refs/remotes/origin/$branch"; then
      git checkout -B "$branch" "origin/$branch" >/dev/null 2>&1
    else
      git checkout --orphan "$branch" >/dev/null 2>&1
      git rm -rf . >/dev/null 2>&1 || true
    fi
    bash -euo pipefail -c "$setup_cmd"
    git add -A
    git commit -m "commit on $branch" >/dev/null 2>&1
    git push origin "HEAD:refs/heads/$branch" >/dev/null 2>&1
    git rev-parse HEAD
  )
}

export STAG_STORE="$work/store"
export STAG_CACHE_DIR="$work/cache"

# ==============================================================================
# 1. Local (path "../lib") dependency: build, exec, test, live edit, same filename
# ==============================================================================
mkdir -p "$work/t1/local-lib" "$work/t1/app/src"
cat > "$work/t1/local-lib/stag" <<'STAG'
(library (name greet))
STAG
cat > "$work/t1/local-lib/util.stag" <<'STAG'
let answer = 40
STAG
cat > "$work/t1/app/stag-project" <<'STAG'
(dep greet (path "../local-lib"))
STAG
cat > "$work/t1/app/src/stag" <<'STAG'
(executable (name demo) (libraries greet))
STAG
# Deliberately use the same relative filename 'util.stag' in both root and dep!
cat > "$work/t1/app/src/util.stag" <<'STAG'
let bonus = 2
STAG
cat > "$work/t1/app/src/main.stag" <<'STAG'
let _ = print_int (Int.add Greet.Util.answer Util.bonus)
STAG
mkdir -p "$work/t1/app/tests"
cat > "$work/t1/app/tests/stag" <<'STAG'
(test (name app_tests) (libraries greet))
STAG
cat > "$work/t1/app/tests/check.stag" <<'STAG'
let%expect_test "uses local path dep" =
  print_int Greet.Util.answer;
  [%expect {| 40 |}]
STAG

(
  cd "$work/t1/app"
  run_build build
  test "$(run_build exec demo)" = 42
  # Warm cache re-run verifies multi-root snapshot & cache keys do not collide.
  test "$(run_build exec demo)" = 42
  run_build test
  run_build test --js
  # No stag.lock created for path-only projects
  test ! -e stag.lock
  # Live edit in local path dep takes effect immediately without copying into store
  printf 'let answer = 98\n' > "$work/t1/local-lib/util.stag"
  test "$(run_build exec demo)" = 100
  test ! -d "$STAG_STORE/src"
)
echo "1. Local (path ...) dependency + live edit passed"

# ==============================================================================
# 2. Git dep with (ref "main"), (rev "<sha>"), (subdir "..."), plus ignored_dirs
#    and dependency's own (test ...) / (executable ...) ignored by root
# ==============================================================================
repo_alpha=$(make_bare_repo alpha)
sha_alpha_v1=$(commit_repo "$repo_alpha" main '
  cat > stag-project <<EOF
(ignored_dirs broken_dir)
EOF
  mkdir -p broken_dir pkg/sub/tests pkg/sub/bin
  echo "not valid stanza (((" > broken_dir/stag
  cat > pkg/sub/stag <<EOF
(library (name alpha_lib))
EOF
  cat > pkg/sub/val.stag <<EOF
let n = 10
EOF
  # Dependency executable with the SAME name as root executable and a failing test!
  cat > pkg/sub/bin/stag <<EOF
(executable (name app) (libraries alpha_lib))
EOF
  cat > pkg/sub/bin/main.stag <<EOF
let _ = print_int 999
EOF
  cat > pkg/sub/tests/stag <<EOF
(test (name dep_fail_test) (libraries alpha_lib))
EOF
  cat > pkg/sub/tests/t.stag <<EOF
let%expect_test "must not run from consumer" = print_int 1; [%expect {| 999 |}]
EOF
')

repo_beta=$(make_bare_repo beta)
sha_beta_v1=$(commit_repo "$repo_beta" main '
  cat > stag <<EOF
(library (name beta_lib))
EOF
  cat > val.stag <<EOF
let n = 32
EOF
')

mkdir -p "$work/t2/app/bin" "$work/t2/app/tests"
cat > "$work/t2/app/stag-project" <<STAG
(dep alpha (git "$repo_alpha" (ref "main") (subdir "pkg/sub")))
(dep beta (git "file://$repo_beta" (rev "$sha_beta_v1")))
STAG
cat > "$work/t2/app/bin/stag" <<'STAG'
(executable (name app) (libraries alpha_lib beta_lib))
STAG
cat > "$work/t2/app/bin/main.stag" <<'STAG'
let _ = print_int (Int.add Alpha_lib.Val.n Beta_lib.Val.n)
STAG
cat > "$work/t2/app/tests/stag" <<'STAG'
(test (name root_tests) (libraries alpha_lib beta_lib))
STAG
cat > "$work/t2/app/tests/t.stag" <<'STAG'
let%expect_test "root test runs while dep test is ignored" =
  print_int (Int.add Alpha_lib.Val.n Beta_lib.Val.n);
  [%expect {| 42 |}]
STAG

(
  cd "$work/t2/app"
  run_build build
  test "$(run_build exec app)" = 42
  run_build test
  # Explicit test on a dependency library is rejected
  reject 'belongs to a dependency' test alpha_lib
  # Verify stag.lock was written deterministically
  test -f stag.lock
  grep -Fq "$sha_alpha_v1" stag.lock
  grep -Fq "$sha_beta_v1" stag.lock
  test -d "$STAG_STORE/src/$sha_alpha_v1"
  test -d "$STAG_STORE/src/$sha_beta_v1"
)
echo "2. Git (ref ...), (rev ...), (subdir ...), ignored_dirs & dep target filtering passed"

# ==============================================================================
# 3. Shared store deduplication across two projects with different URLs for same commit
# ==============================================================================
mkdir -p "$work/t3/proj_a" "$work/t3/proj_b"
cat > "$work/t3/proj_a/stag-project" <<STAG
(dep beta (git "$repo_beta" (rev "$sha_beta_v1")))
STAG
cat > "$work/t3/proj_a/stag" <<'STAG'
(executable (name a) (libraries beta_lib))
STAG
cat > "$work/t3/proj_a/main.stag" <<'STAG'
let _ = print_int Beta_lib.Val.n
STAG

cat > "$work/t3/proj_b/stag-project" <<STAG
(dep beta (git "file://$repo_beta" (rev "$sha_beta_v1")))
STAG
cat > "$work/t3/proj_b/stag" <<'STAG'
(executable (name b) (libraries beta_lib))
STAG
cat > "$work/t3/proj_b/main.stag" <<'STAG'
let _ = print_int Beta_lib.Val.n
STAG

dedup_store="$work/dedup-store"
(
  export STAG_STORE="$dedup_store"
  (cd "$work/t3/proj_a" && test "$(run_build exec a)" = 32)
  # Second project uses a different URL scheme (file://) for the same commit SHA:
  # works even --offline because src/<sha> is shared!
  (cd "$work/t3/proj_b" && test "$(run_build --offline exec b)" = 32)
  count=$(find "$dedup_store/src" -mindepth 1 -maxdepth 1 -type d | wc -l)
  test "$count" -eq 1
)
echo "3. Shared store deduplication across different URLs passed"

# ==============================================================================
# 4. stag.lock reproducibility + stag-build fetch + stag-build update [NAME ...]
# ==============================================================================
sha_alpha_v2=$(commit_repo "$repo_alpha" main '
  cat > pkg/sub/val.stag <<EOF
let n = 100
EOF
')
repo_gamma=$(make_bare_repo gamma)
sha_gamma_v1=$(commit_repo "$repo_gamma" main '
  cat > stag <<EOF
(library (name gamma_lib))
EOF
  cat > val.stag <<EOF
let n = 1
EOF
')

mkdir -p "$work/t4/app"
cat > "$work/t4/app/stag-project" <<STAG
(dep alpha (git "$repo_alpha" (ref "main") (subdir "pkg/sub")))
(dep gamma (git "$repo_gamma" (ref "main")))
STAG
cat > "$work/t4/app/stag" <<'STAG'
(executable (name app) (libraries alpha_lib gamma_lib))
STAG
cat > "$work/t4/app/main.stag" <<'STAG'
let _ = print_int (Int.add Alpha_lib.Val.n Gamma_lib.Val.n)
STAG

(
  cd "$work/t4/app"
  # Pre-lock alpha at v1 and gamma at v1 (exact canonical S-exp format)
  cat > stag.lock <<STAG
(lock
  (version 1)
  (dep alpha (git $repo_alpha) (rev $sha_alpha_v1) (ref main) (subdir pkg/sub))
  (dep gamma (git $repo_gamma) (rev $sha_gamma_v1) (ref main)))
STAG
  cp stag.lock stag.lock.before
  # Normal build MUST NOT auto-bump alpha to v2!
  test "$(run_build exec app)" = 11
  cmp stag.lock.before stag.lock

  # Push v2 to gamma as well
  sha_gamma_v2=$(commit_repo "$repo_gamma" main '
    cat > val.stag <<EOF
let n = 5
EOF
  ')
  # Targeted update of ONLY alpha leaves gamma at v1 (100 + 1 = 101)
  run_build update alpha
  test "$(run_build exec app)" = 101
  grep -Fq "$sha_alpha_v2" stag.lock
  grep -Fq "$sha_gamma_v1" stag.lock

  # Full update bumps gamma to v2 (100 + 5 = 105)
  run_build update
  test "$(run_build exec app)" = 105
  grep -Fq "$sha_gamma_v2" stag.lock

  # Unknown dep name to update fails cleanly
  reject "Unknown dependency 'nope'" update nope

  # Fresh store: stag-build fetch populates store without building
  fresh_store="$work/fresh-store"
  STAG_STORE="$fresh_store" run_build fetch
  test -d "$fresh_store/src/$sha_alpha_v2"
  test -d "$fresh_store/src/$sha_gamma_v2"
  STAG_STORE="$fresh_store" run_build --offline exec app > "$work/t4/out"
  test "$(cat "$work/t4/out")" = 105
)
echo "4. stag.lock reproducibility, fetch, and update [NAME ...] passed"

# ==============================================================================
# 5. --offline / STAG_OFFLINE=1 and STAG_DEP_<NAME> env override
# ==============================================================================
(
  cd "$work/t4/app"
  empty_store="$work/empty-store"
  # Offline with empty store fails cleanly
  STAG_STORE="$empty_store" reject "offline" --offline build
  STAG_STORE="$empty_store" STAG_OFFLINE=1 reject "offline" build
  STAG_STORE="$empty_store" reject "offline" fetch --offline
  reject "Cannot run update with --offline" --offline update

  # Offline succeeds when store is populated
  test "$(run_build --offline exec app)" = 105
  test "$(STAG_OFFLINE=1 run_build exec app)" = 105

  # STAG_DEP_<NAME> overrides a git dep with a local checkout even offline with empty store!
  mkdir -p "$work/t5/override-alpha" "$work/t5/override-gamma"
  printf '(library (name alpha_lib))\n' > "$work/t5/override-alpha/stag"
  printf 'let n = 700\n' > "$work/t5/override-alpha/val.stag"
  printf '(library (name gamma_lib))\n' > "$work/t5/override-gamma/stag"
  printf 'let n = 77\n' > "$work/t5/override-gamma/val.stag"
  out=$(STAG_STORE="$empty_store" STAG_OFFLINE=1 \
        STAG_DEP_ALPHA="$work/t5/override-alpha" \
        STAG_DEP_GAMMA="$work/t5/override-gamma" \
        run_build exec app)
  test "$out" = 777
)
echo "5. --offline, STAG_OFFLINE=1, and STAG_DEP_<NAME> override passed"

# ==============================================================================
# 6. Transitive deps, diamond sharing, root override, conflicts, and cycles
# ==============================================================================
repo_leaf=$(make_bare_repo leaf)
sha_leaf_v1=$(commit_repo "$repo_leaf" main '
  printf "(library (name leaf_lib))\n" > stag
  printf "let x = 7\n" > v.stag
')
sha_leaf_v2=$(commit_repo "$repo_leaf" main '
  printf "let x = 20\n" > v.stag
')

repo_mid_a=$(make_bare_repo mid_a)
sha_mid_a=$(commit_repo "$repo_mid_a" main "
  printf '(dep leaf (git \"%s\" (rev \"%s\")))\n' '$repo_leaf' '$sha_leaf_v1' > stag-project
  printf '(library (name mid_a) (libraries leaf_lib))\n' > stag
  printf 'let v = Int.add Leaf_lib.V.x 1\n' > a.stag
")

repo_mid_b=$(make_bare_repo mid_b)
sha_mid_b=$(commit_repo "$repo_mid_b" main "
  printf '(dep leaf (git \"%s\" (rev \"%s\")))\n' '$repo_leaf' '$sha_leaf_v1' > stag-project
  printf '(library (name mid_b) (libraries leaf_lib))\n' > stag
  printf 'let v = Int.add Leaf_lib.V.x 2\n' > b.stag
")

repo_mid_conflict=$(make_bare_repo mid_conflict)
sha_mid_conflict=$(commit_repo "$repo_mid_conflict" main "
  printf '(dep leaf (git \"%s\" (rev \"%s\")))\n' '$repo_leaf' '$sha_leaf_v2' > stag-project
  printf '(library (name mid_b) (libraries leaf_lib))\n' > stag
  printf 'let v = Int.add Leaf_lib.V.x 2\n' > b.stag
")

# 6a. Transitive diamond sharing (root -> mid_a -> leaf_v1, root -> mid_b -> leaf_v1)
mkdir -p "$work/t6/diamond"
cat > "$work/t6/diamond/stag-project" <<STAG
(dep mid_a (git "$repo_mid_a" (ref "main")))
(dep mid_b (git "$repo_mid_b" (ref "main")))
STAG
cat > "$work/t6/diamond/stag" <<'STAG'
(executable (name app) (libraries mid_a mid_b))
STAG
cat > "$work/t6/diamond/main.stag" <<'STAG'
let _ = print_int (Int.add Mid_a.A.v Mid_b.B.v)
STAG
(
  cd "$work/t6/diamond"
  # (7+1) + (7+2) = 17
  test "$(run_build exec app)" = 17
  # Transitive git dep 'leaf' is recorded in root stag.lock!
  grep -Fq "(dep leaf " stag.lock
)

# 6b. Conflicting transitive declarations without root override -> clear diagnostic
mkdir -p "$work/t6/conflict"
cat > "$work/t6/conflict/stag-project" <<STAG
(dep mid_a (git "$repo_mid_a" (ref "main")))
(dep mid_b (git "$repo_mid_conflict" (ref "main")))
STAG
cat > "$work/t6/conflict/stag" <<'STAG'
(executable (name app) (libraries mid_a mid_b))
STAG
cat > "$work/t6/conflict/main.stag" <<'STAG'
let _ = print_int (Int.add Mid_a.A.v Mid_b.B.v)
STAG
(
  cd "$work/t6/conflict"
  reject "Conflicting declarations for dependency 'leaf'" build
  grep -Fq "pin 'leaf' in root stag-project" "$work/last.err"

  # Root (path ...) override resolves the conflict AND replaces transitive git dep!
  mkdir -p "$work/t6/local-leaf"
  printf '(library (name leaf_lib))\n' > "$work/t6/local-leaf/stag"
  printf 'let x = 50\n' > "$work/t6/local-leaf/v.stag"
  cat >> stag-project <<'STAG'
(dep leaf (path "../local-leaf"))
STAG
  # (50+1) + (50+2) = 103
  test "$(run_build exec app)" = 103
)

# 6c. Cycle detection (a -> b -> a)
mkdir -p "$work/t6/cyc-root" "$work/t6/cyc-a" "$work/t6/cyc-b"
printf '(dep a (path "../cyc-a"))\n' > "$work/t6/cyc-root/stag-project"
printf '(dep b (path "../cyc-b"))\n' > "$work/t6/cyc-a/stag-project"
printf '(dep a (path "../cyc-a"))\n' > "$work/t6/cyc-b/stag-project"
(
  cd "$work/t6/cyc-root"
  reject "Dependency cycle: a -> b -> a" build
)
echo "6. Transitive deps, diamond sharing, root override, conflict & cycle detection passed"

# ==============================================================================
# 7. Dependency with c_sources compiled & linked via --target=native and --jit
# ==============================================================================
if [[ -n "${STAG2_JIT:-}" ]]; then
  repo_cdep=$(make_bare_repo cdep)
  commit_repo "$repo_cdep" main '
    cat > stag <<EOF
(library (name cdep) (c_sources add.c))
EOF
    cat > add.c <<EOF
#include <stdint.h>
int64_t stag_dep_c_add(int64_t a, int64_t b) { return a + b + 100; }
EOF
    cat > api.stag <<EOF
external c_add : int -> int -> int = "stag_dep_c_add"
let compute x y = c_add x y
EOF
  ' >/dev/null

  mkdir -p "$work/t7/app"
  cat > "$work/t7/app/stag-project" <<STAG
(dep cdep (git "$repo_cdep" (ref "main")))
STAG
  cat > "$work/t7/app/stag" <<'STAG'
(executable (name app) (libraries cdep))
STAG
  cat > "$work/t7/app/main.stag" <<'STAG'
let _ = print_int (Cdep.Api.compute 15 27)
STAG
  (
    cd "$work/t7/app"
    test "$(run_build exec --jit app)" = 142
    run_build compile --target=native -O0 -o "$work/t7/native-app" app
    test "$("$work/t7/native-app")" = 142
  )
  echo "7. Dependency with c_sources (--target=native and --jit) passed"
else
  echo "7. Skipping native/JIT c_sources test (STAG2_JIT not set)"
fi

# ==============================================================================
# 8. Online STAG_DEP_* override must not mutate stag.lock and must block update
# ==============================================================================
(
  cd "$work/t4/app"
  cp stag.lock stag.lock.orig
  # Online build/exec/fetch with STAG_DEP_ALPHA active uses the override
  # WITHOUT mutating stag.lock!
  out=$(STAG_DEP_ALPHA="$work/t5/override-alpha" run_build exec app)
  test "$out" = 705
  cmp stag.lock.orig stag.lock
  STAG_DEP_ALPHA="$work/t5/override-alpha" run_build fetch
  cmp stag.lock.orig stag.lock
  # update must be rejected while any STAG_DEP_* override is active
  STAG_DEP_ALPHA="$work/t5/override-alpha" reject "Cannot run update while STAG_DEP_* environment overrides are active" update
  STAG_DEP_ALPHA="$work/t5/override-alpha" reject "STAG_DEP_ALPHA" update gamma
  cmp stag.lock.orig stag.lock
  rm -f stag.lock.orig
)
echo "8. Online STAG_DEP_* lockfile protection and update rejection passed"

# ==============================================================================
# 9. Nested (dep vendor-lib (path "vendor/lib")) inside workspace root is pruned
# ==============================================================================
mkdir -p "$work/t9/app/vendor/lib/tests" "$work/t9/app/vendor/lib/bin" "$work/t9/app/bin" "$work/t9/app/tests"
cat > "$work/t9/app/stag-project" <<'STAG'
(dep vendor-lib (path "vendor/lib"))
STAG
cat > "$work/t9/app/vendor/lib/stag" <<'STAG'
(library (name vlib))
STAG
cat > "$work/t9/app/vendor/lib/val.stag" <<'STAG'
let x = 21
STAG
cat > "$work/t9/app/vendor/lib/bin/stag" <<'STAG'
(executable (name app) (libraries vlib))
STAG
cat > "$work/t9/app/vendor/lib/bin/main.stag" <<'STAG'
let _ = print_int 999
STAG
cat > "$work/t9/app/vendor/lib/tests/stag" <<'STAG'
(test (name vlib_fail_test) (libraries vlib))
STAG
cat > "$work/t9/app/vendor/lib/tests/t.stag" <<'STAG'
let%expect_test "nested dep test must not run" = print_int 1; [%expect {| 999 |}]
STAG
cat > "$work/t9/app/bin/stag" <<'STAG'
(executable (name app) (libraries vlib))
STAG
cat > "$work/t9/app/bin/main.stag" <<'STAG'
let _ = print_int (Int.mul Vlib.Val.x 2)
STAG
cat > "$work/t9/app/tests/stag" <<'STAG'
(test (name root_nested_test) (libraries vlib))
STAG
cat > "$work/t9/app/tests/t.stag" <<'STAG'
let%expect_test "root test sees pruned nested path dep" =
  print_int (Int.mul Vlib.Val.x 2);
  [%expect {| 42 |}]
STAG
(
  cd "$work/t9/app"
  run_build build
  test "$(run_build exec app)" = 42
  run_build test
  reject 'belongs to a dependency' test vlib
)
echo "9. Nested workspace (path \"vendor/lib\") pruning passed"

# ==============================================================================
# 10. Portable relative git URL in stag.lock survives moving workspace + repo
# ==============================================================================
mkdir -p "$work/t10/origin/proj"
git init --bare -b main "$work/t10/origin/sibling.git" >/dev/null 2>&1
sha_sib=$(commit_repo "$work/t10/origin/sibling.git" main '
  printf "(library (name sib))\n" > stag
  printf "let v = 88\n" > val.stag
')
cat > "$work/t10/origin/proj/stag-project" <<'STAG'
(dep sib (git "../sibling.git" (ref "main")))
STAG
cat > "$work/t10/origin/proj/stag" <<'STAG'
(executable (name app) (libraries sib))
STAG
cat > "$work/t10/origin/proj/main.stag" <<'STAG'
let _ = print_int Sib.Val.v
STAG
(
  cd "$work/t10/origin/proj"
  test "$(run_build exec app)" = 88
  # stag.lock MUST keep the portable relative URL "../sibling.git", NOT /tmp/...!
  grep -Fq '(git ../sibling.git)' stag.lock
)
mv "$work/t10/origin" "$work/t10/moved"
(
  cd "$work/t10/moved/proj"
  test "$(run_build --offline exec app)" = 88
)
echo "10. Portable relative git URLs in stag.lock passed"

# ==============================================================================
# 11. Remote default-branch switch retargets mirror symbolic HEAD on update
# ==============================================================================
repo_head=$(make_bare_repo head_switch)
sha_head_main=$(commit_repo "$repo_head" main '
  printf "(library (name hlib))\n" > stag
  printf "let v = 10\n" > val.stag
')
sha_head_next=$(commit_repo "$repo_head" next '
  printf "(library (name hlib))\n" > stag
  printf "let v = 20\n" > val.stag
  printf "user-tracked-sentinel\n" > .stag-complete
')
mkdir -p "$work/t11/app"
cat > "$work/t11/app/stag-project" <<STAG
(dep hlib (git "$repo_head"))
STAG
cat > "$work/t11/app/stag" <<'STAG'
(executable (name app) (libraries hlib))
STAG
cat > "$work/t11/app/main.stag" <<'STAG'
let _ = print_int Hlib.Val.v
STAG
(
  cd "$work/t11/app"
  test "$(run_build exec app)" = 10
  grep -Fq "$sha_head_main" stag.lock
  # Switch remote HEAD from main -> next while keeping main branch alive!
  git --git-dir="$repo_head" symbolic-ref HEAD refs/heads/next
  # Normal exec stays pinned at locked commit
  test "$(run_build exec app)" = 10
  # update retargets to new default branch 'next'
  run_build update
  grep -Fq "$sha_head_next" stag.lock
  test "$(run_build exec app)" = 20
)
echo "11. Remote default-branch HEAD switch on update passed"

# ==============================================================================
# 12. Checkout metadata outside tree, tampered/empty checkout repair,
#     and broken remote update failure propagation
# ==============================================================================
(
  cd "$work/t11/app"
  # (a) Repo's own tracked .stag-complete file is preserved verbatim inside tree/
  test "$(cat "$STAG_STORE/src/$sha_head_next/tree/.stag-complete")" = "user-tracked-sentinel"
  test "$(cat "$STAG_STORE/src/$sha_head_next/complete")" = "$sha_head_next"

  # (b) Empty checkout dir without complete marker in a mirrorless store is rejected offline
  corrupt_store="$work/corrupt-store"
  mkdir -p "$corrupt_store/src/$sha_head_next/tree"
  STAG_STORE="$corrupt_store" reject "offline" --offline exec app

  # (c) Tampered complete marker (wrong SHA OR extra whitespace) is rejected offline in mirrorless store
  printf '0000000000000000000000000000000000000000\n' > "$corrupt_store/src/$sha_head_next/complete"
  STAG_STORE="$corrupt_store" reject "offline" --offline exec app
  printf ' %s\n' "$sha_head_next" > "$corrupt_store/src/$sha_head_next/complete"
  STAG_STORE="$corrupt_store" reject "offline" --offline exec app

  # (d) Tampered complete marker in populated store is atomically repaired online
  printf '0000000000000000000000000000000000000000\n' > "$STAG_STORE/src/$sha_head_next/complete"
  rm -rf "$STAG_STORE/src/$sha_head_next/tree"
  test "$(run_build exec app)" = 20
  test "$(cat "$STAG_STORE/src/$sha_head_next/complete")" = "$sha_head_next"
  test "$(cat "$STAG_STORE/src/$sha_head_next/tree/.stag-complete")" = "user-tracked-sentinel"

  # (e) Valid remote whose symbolic HEAD points to an unborn/missing branch:
  # git fetch succeeds, yet resolve_remote_head MUST fail cleanly instead of
  # falling back to stale mirror HEAD!
  git --git-dir="$repo_head" symbolic-ref HEAD refs/heads/nonexistent
  reject "did not advertise HEAD" update
  # Deleting the remote repo also fails cleanly on update
  rm -rf "$repo_head"
  reject "failed" update
)
echo "12. Checkout completion outside tree, tampered/empty repair, and ls-remote failure propagation passed"

# ==============================================================================
# 13. Ambiguous STAG_DEP_* override and symlink-escaping (subdir ...)
# ==============================================================================
mkdir -p "$work/t13/app" "$work/t13/a" "$work/t13/b" "$work/t13/ov"
printf '(library (name la))\n' > "$work/t13/a/stag"
printf 'let x = 1\n' > "$work/t13/a/v.stag"
printf '(library (name lb))\n' > "$work/t13/b/stag"
printf 'let x = 2\n' > "$work/t13/b/v.stag"
cat > "$work/t13/app/stag-project" <<'STAG'
(dep foo-bar (path "../a"))
(dep foo_bar (path "../b"))
STAG
cat > "$work/t13/app/stag" <<'STAG'
(executable (name app) (libraries la lb))
STAG
cat > "$work/t13/app/main.stag" <<'STAG'
let _ = print_int (Int.add La.V.x Lb.V.x)
STAG
(
  cd "$work/t13/app"
  # Without STAG_DEP_FOO_BAR set, both deps work cleanly
  test "$(run_build exec app)" = 3
  # With STAG_DEP_FOO_BAR set, ambiguity is diagnosed cleanly
  STAG_DEP_FOO_BAR="$work/t13/ov" reject "Ambiguous environment override STAG_DEP_FOO_BAR" build
)

# Symlink-escaping subdir inside a git repo is rejected cleanly
repo_escape=$(make_bare_repo escape)
commit_repo "$repo_escape" main '
  ln -s /tmp escape_link
' >/dev/null
mkdir -p "$work/t13/escape_app"
cat > "$work/t13/escape_app/stag-project" <<STAG
(dep esc (git "$repo_escape" (ref "main") (subdir "escape_link")))
STAG
cat > "$work/t13/escape_app/stag" <<'STAG'
(executable (name app))
STAG
cat > "$work/t13/escape_app/main.stag" <<'STAG'
let _ = print_int 1
STAG
(
  cd "$work/t13/escape_app"
  reject "escapes checkout root" build
)
echo "13. Ambiguous STAG_DEP_* override and subdir symlink escape checks passed"

# ==============================================================================
# 14. Concurrent stag-build update c1 & update c2 with DIFFERENT STAG_STORE dirs
# ==============================================================================
repo_c1=$(make_bare_repo conc1)
sha_c1_v1=$(commit_repo "$repo_c1" main '
  printf "(library (name c1))\n" > stag
  printf "let v = 1\n" > v.stag
')
repo_c2=$(make_bare_repo conc2)
sha_c2_v1=$(commit_repo "$repo_c2" main '
  printf "(library (name c2))\n" > stag
  printf "let v = 10\n" > v.stag
')
mkdir -p "$work/t14/app"
cat > "$work/t14/app/stag-project" <<STAG
(dep c1 (git "$repo_c1" (ref "main")))
(dep c2 (git "$repo_c2" (ref "main")))
STAG
cat > "$work/t14/app/stag" <<'STAG'
(executable (name app) (libraries c1 c2))
STAG
cat > "$work/t14/app/main.stag" <<'STAG'
let _ = print_int (Int.add C1.V.v C2.V.v)
STAG
(
  cd "$work/t14/app"
  test "$(run_build exec app)" = 11
  sha_c1_v2=$(commit_repo "$repo_c1" main 'printf "let v = 2\n" > v.stag')
  sha_c2_v2=$(commit_repo "$repo_c2" main 'printf "let v = 20\n" > v.stag')
  # Deliberately use TWO DIFFERENT STAG_STORE dirs to verify workspace-local _stag/deps.lock!
  # When a peer compiler (e.g. native vs JS) is supplied, also exercises mixed POSIX <-> Node flock!
  peer=${peer_compiler:-$compiler}
  STAG_STORE="$work/t14/store1" run_build update c1 &
  p1=$!
  STAG_STORE="$work/t14/store2" run_with "$peer" update c2 &
  p2=$!
  wait "$p1"
  wait "$p2"
  test -f _stag/deps.lock
  grep -Fq "$sha_c1_v2" stag.lock
  grep -Fq "$sha_c2_v2" stag.lock
  test "$(run_build exec app)" = 22
)
echo "14. Concurrent update serialization across distinct STAG_STORE dirs passed"

# ==============================================================================
# 15. Transitive relative git URL resolving to immediate parent ("../.")
# ==============================================================================
mkdir -p "$work/t15/parent/app" "$work/t15/parent/lib"
(
  cd "$work/t15/parent"
  git init -b main >/dev/null 2>&1
  git config user.email "test@example.com"
  git config user.name "Stag Test"
  mkdir -p shared
  printf '(library (name shared_parent))\n' > shared/stag
  printf 'let n = 60\n' > shared/val.stag
  git add shared
  git commit -m "parent shared" >/dev/null 2>&1
)
cat > "$work/t15/parent/lib/stag-project" <<'STAG'
(dep parent_git (git "../." (ref "main") (subdir "shared")))
STAG
cat > "$work/t15/parent/lib/stag" <<'STAG'
(library (name mid_lib) (libraries shared_parent))
STAG
cat > "$work/t15/parent/lib/mid.stag" <<'STAG'
let value = Int.add Shared_parent.Val.n 4
STAG
cat > "$work/t15/parent/app/stag-project" <<'STAG'
(dep mid (path "../lib"))
STAG
cat > "$work/t15/parent/app/stag" <<'STAG'
(executable (name app) (libraries mid_lib))
STAG
cat > "$work/t15/parent/app/main.stag" <<'STAG'
let _ = print_int Mid_lib.Mid.value
STAG
(
  cd "$work/t15/parent/app"
  test "$(run_build exec app)" = 64
  # Must serialize immediate parent as "../.", NOT bare ".."!
  grep -Fq '(git ../.)' stag.lock
  # Re-reading stag.lock offline must succeed cleanly!
  test "$(run_build --offline exec app)" = 64
)
echo "15. Transitive immediate-parent relative git URL (../.) passed"

echo "All stag-project dependency manager tests passed!"
