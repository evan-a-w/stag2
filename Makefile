# Let the Stag project driver track source and dependency changes.
.PHONY: all stag2 stag2_build prepare clean

all: stag2 stag2_build

stag2 stag2_build: prepare
	bootstrap/node bootstrap/seed/stag2_build.mjs compile --target=js -o _build/$@.mjs $@

prepare:
	@command -v node >/dev/null || { echo 'Install Node.js and put node on PATH.' >&2; exit 1; }
	@test -f sink/sink/stag && test -f stag-stdlib/stdlib/prelude/prelude.stag || { \
		echo 'Missing dependency sources. Run git submodule update --init --recursive' >&2; exit 1; }
	mkdir -p _build

clean:
	rm -f _build/stag2.mjs _build/stag2_build.mjs
