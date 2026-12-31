# Let the Stag project driver track source and dependency changes.
.PHONY: all core stag2 stag2_build js vm interop orc prepare clean

all: stag2 stag2_build core
core: _build/core/manifest
_build/core/manifest: _build/stag2_build
	$< export-core $(@D)
stag2: _build/stag2
stag2_build: _build/stag2_build
js: _build/stag2.mjs _build/stag2_build.mjs
vm: _build/libstag_vm.a
interop: _build/libstag_interop.a

seed := bootstrap/node bootstrap/seed/stag2_build.mjs
archive := _build/libstag_rt.a
bitcode := _build/stag_rt.bc
worker := _build/stag-jit
export STAG2_RUNTIME_A ?= $(CURDIR)/$(archive)
export STAG2_RUNTIME_BC ?= $(CURDIR)/$(bitcode)
export STAG2_JIT ?= $(CURDIR)/$(worker)

# The bootstrap process holds the entire compiler and its LLVM IR.
export NODE_OPTIONS := --max-old-space-size=12288 $(NODE_OPTIONS)
# Only local outputs have Make rules. External paths may contain spaces,
# and a worker supplied by name is resolved through PATH.
.PHONY: native-assets
native-assets:
	@real=$$(pwd -P); set --; \
	case "$$STAG2_RUNTIME_A" in $(archive)|./$(archive)|"$$PWD/$(archive)"|"$$real/$(archive)") set -- "$$@" $(archive) $(vm_archive) $(interop_archive) $(orc_lib);; esac; \
	case "$$STAG2_RUNTIME_BC" in $(bitcode)|./$(bitcode)|"$$PWD/$(bitcode)"|"$$real/$(bitcode)") set -- "$$@" $(bitcode);; esac; \
	case "$$STAG2_JIT" in $(worker)|./$(worker)|"$$PWD/$(worker)"|"$$real/$(worker)") set -- "$$@" $(worker);; esac; \
	if [ "$$#" -gt 0 ]; then $(MAKE) "$$@"; fi
	@test -r "$$STAG2_RUNTIME_A" && test -r "$$STAG2_RUNTIME_BC"
	@command -v "$$STAG2_JIT" >/dev/null
_build/stag2_build: prepare native-assets
	$(seed) compile --target=native -O2 -o $@ stag2_build

_build/stag2: _build/stag2_build
	$< compile --target=native -O2 -o $@ stag2

_build/stag2.mjs _build/stag2_build.mjs: _build/%.mjs: prepare
	$(seed) compile --target=js -o $@ $*

prepare:
	@bash bootstrap/prepare.sh
	mkdir -p _build

native := backends/native
runtime := $(native)/runtime
jit := $(native)/jit
vm_dir := $(native)/vm
vm_archive := _build/libstag_vm.a
interop_dir := $(native)/interop
interop_archive := _build/libstag_interop.a
orc_ext := $(if $(filter Darwin,$(shell uname -s)),dylib,so)
orc_lib := _build/libstag_orc.$(orc_ext)

orc: $(orc_lib)

$(worker): $(jit)/build.sh $(jit)/worker.cpp $(jit)/orc_common.hpp $(jit)/host.c $(jit)/host.h
	mkdir -p $(@D)
	bash $(jit)/build.sh $@

$(orc_lib): $(jit)/build-orc.sh $(jit)/stag_orc.cpp $(jit)/stag_orc.h $(jit)/orc_common.hpp $(runtime)/stag_rt_symbols.h
	mkdir -p $(@D)
	bash $(jit)/build-orc.sh $@

$(archive) $(bitcode) &: $(runtime)/build.sh $(wildcard $(runtime)/stag_*.c $(runtime)/*.h) \
                                      $(native)/include/stag_ffi.h $(jit)/host.c $(jit)/host.h
	bash $(runtime)/build.sh $(@D)

$(vm_archive): $(vm_dir)/build.sh $(vm_dir)/stag_vm.c $(vm_dir)/stag_vm_abi.S $(vm_dir)/stag_vm.h \
               $(vm_dir)/stag_vm_format.h $(wildcard $(runtime)/*.h) $(native)/include/stag_ffi.h
	mkdir -p $(@D)
	bash $(vm_dir)/build.sh $(@D)

$(interop_archive): $(interop_dir)/build.sh $(interop_dir)/stag_interop.c $(interop_dir)/stag_interop.h \
                    $(interop_dir)/stag_interop_internal.h $(interop_dir)/stag_bg_jit.c \
                    $(interop_dir)/stag_bg_jit.h $(interop_dir)/stag_live.c $(interop_dir)/stag_live.h \
                    $(vm_dir)/stag_vm.h $(vm_dir)/stag_vm_format.h \
                    $(jit)/stag_orc.h $(jit)/host.h $(wildcard $(runtime)/*.h) $(native)/include/stag_ffi.h
	mkdir -p $(@D)
	bash $(interop_dir)/build.sh $(@D)

clean:
	rm -rf _build/core
	rm -f _build/stag2 _build/stag2_build _build/stag2.mjs _build/stag2_build.mjs $(worker) $(archive) $(bitcode) $(vm_archive) $(interop_archive) $(orc_lib)
