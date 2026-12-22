#!/usr/bin/env bash
set -euo pipefail

compiler=$1
host=$(cd "$(dirname "$0")/.." && pwd)/bootstrap/node
out=$2
mkdir "$out"
cp "$(dirname "$0")/stdlib.stag.in" "$out/main.stag"
printf 'let show n = print_int (Core.Int.succ n)\n' > "$out/other.stag"
sources=("$out/other.stag" "$out/main.stag")
cat > "$out/expected" <<'EOF'
0
0
3
-42
9223372036854775807
-9223372036854775808
invalid
invalid
invalid
invalid
invalid
invalid
invalid
invalid
Int.of_string_exn: invalid integer "\000\"\n"
1,2,3
TRUE
9
123
42
abcd
(0 1 2)
copy 1
copy 30
copy 20
2
30,20
free 1
free 30
free 20
(a"two words"(3 4))
(a "two words" (3 4))
line 1, column 0: no s-expression found in input
EOF

"$host" "$compiler" run "${sources[@]}" > "$out/interpreted"
cmp "$out/expected" "$out/interpreted"
"$host" "$compiler" compile --target=js -o "$out/main.mjs" "${sources[@]}"
node "$out/main.mjs" > "$out/generated"
cmp "$out/expected" "$out/generated"
