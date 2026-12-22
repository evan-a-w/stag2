# Let the Stag project driver track source and dependency changes.
.PHONY: all stag2 stag2_build prepare clean

all: stag2 stag2_build

stag2 stag2_build: prepare
	bootstrap/node bootstrap/seed/stag2_build.mjs compile --target=js -o _build/$@.mjs $@

prepare:
	@bash bootstrap/prepare.sh
	mkdir -p _build

clean:
	rm -f _build/stag2.mjs _build/stag2_build.mjs
