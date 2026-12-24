# Let the Stag project driver track source and dependency changes.
.PHONY: all stag2 stag2_build prepare clean

all: stag2 stag2_build

stag2 stag2_build: prepare
	bash bootstrap/seed-js.sh _build/$@.mjs $@

prepare:
	@bash bootstrap/prepare.sh
	mkdir -p _build

native := backends/native
runtime := $(native)/runtime
jit := $(native)/jit

_build/stag-jit: $(jit)/build.sh $(jit)/worker.cpp $(jit)/host.c $(jit)/host.h
	mkdir -p $(@D)
	bash $(jit)/build.sh $@

_build/libstag_rt.a _build/stag_rt.bc &: $(runtime)/build.sh $(wildcard $(runtime)/stag_*.c $(runtime)/*.h) \
                                      $(native)/include/stag_ffi.h $(jit)/host.c $(jit)/host.h
	bash $(runtime)/build.sh $(@D)

clean:
	rm -f _build/stag2.mjs _build/stag2_build.mjs _build/stag-jit _build/libstag_rt.a _build/stag_rt.bc
