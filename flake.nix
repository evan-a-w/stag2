{
  description = "Stag 2 compiler and project driver";

  inputs = {
    self.submodules = true;
    nixpkgs.url = "github:NixOS/nixpkgs/nixpkgs-unstable";
    # 26.05 is the last release with Intel Mac support.
    intelMac.url = "github:NixOS/nixpkgs/nixpkgs-26.05-darwin";
  };

  outputs = { self, nixpkgs, intelMac }:
    let
      packagesFor = system:
        (if system == "x86_64-darwin" then intelMac else nixpkgs).legacyPackages.${system};
      workerFor = pkgs:
        let llvm = pkgs.llvmPackages_21;
        in llvm.stdenv.mkDerivation {
          name = "stag-jit";
          src = pkgs.lib.fileset.toSource {
            root = ./backends/native/jit;
            fileset = pkgs.lib.fileset.unions [
              ./backends/native/jit/build.sh
              ./backends/native/jit/worker.cpp
              ./backends/native/jit/orc_common.hpp
              ./backends/native/jit/host.c
              ./backends/native/jit/host.h
            ];
          };
          nativeBuildInputs = [ llvm.llvm.dev ];
          buildInputs = [ llvm.llvm ];
          dontConfigure = true;
          buildPhase = "bash build.sh stag-jit";
          installPhase = ''
            install -Dm755 stag-jit $out/bin/stag-jit
            install -Dm644 ${./backends/native/include/stag_ffi.h} $out/include/stag_ffi.h
          '';
        };
      runtimeFor = pkgs:
        let
          llvm = pkgs.llvmPackages_21;
          orcExt = if pkgs.stdenv.hostPlatform.isDarwin then "dylib" else "so";
        in llvm.stdenv.mkDerivation {
          name = "stag-runtime";
          src = pkgs.lib.fileset.toSource {
            root = ./backends/native;
            fileset = pkgs.lib.fileset.unions [
              ./backends/native/include
              ./backends/native/runtime
              ./backends/native/vm
              ./backends/native/interop
              ./backends/native/jit/host.c
              ./backends/native/jit/host.h
              ./backends/native/jit/build-orc.sh
              ./backends/native/jit/stag_orc.cpp
              ./backends/native/jit/stag_orc.h
              ./backends/native/jit/orc_common.hpp
            ];
          };
          nativeBuildInputs = [ llvm.llvm llvm.llvm.dev ];
          buildInputs = [ llvm.llvm ];
          dontConfigure = true;
          buildPhase = ''
            bash runtime/build.sh build
            bash vm/build.sh build
            bash interop/build.sh build
            bash jit/build-orc.sh "build/libstag_orc.${orcExt}"
          '';
          installPhase = ''
            install -Dm644 -t "$out/lib/stag2/runtime" \
              build/libstag_rt.a build/stag_rt.bc build/libstag_vm.a build/libstag_interop.a
            install -Dm755 "build/libstag_orc.${orcExt}" "$out/lib/stag2/runtime/libstag_orc.${orcExt}"
          '';
        };
      windowsRuntimeFor = pkgs:
        let
          mingwCc = pkgs.pkgsCross.mingw-ucrt-x86_64.llvmPackages_21.stdenv.cc;
          llvm = pkgs.llvmPackages_21;
        in pkgs.stdenvNoCC.mkDerivation {
          name = "stag-runtime-windows";
          src = pkgs.lib.fileset.toSource {
            root = ./backends/native;
            fileset = pkgs.lib.fileset.unions [
              ./backends/native/include
              ./backends/native/runtime
              ./backends/native/jit/host.c
              ./backends/native/jit/host.h
            ];
          };
          nativeBuildInputs = [ mingwCc llvm.llvm ];
          dontConfigure = true;
          dontFixup = true;
          buildPhase = ''
            STAG_TARGET=x86_64-w64-windows-gnu \
            STAG_CC="${mingwCc}/bin/x86_64-w64-mingw32-clang" \
            STAG_AR="${llvm.llvm}/bin/llvm-ar" \
            STAG_LLVM_LINK="${llvm.llvm}/bin/llvm-link" \
              bash runtime/build.sh build
          '';
          installPhase = ''
            install -Dm644 build/libstag_rt.a "$out/lib/stag2/runtime/windows/libstag_rt.a"
          '';
        };
      eachSystem = nixpkgs.lib.genAttrs [
        "aarch64-darwin" "x86_64-darwin"
        "aarch64-linux" "x86_64-linux"
      ];
    in {
      devShells = eachSystem (system:
        let
          pkgs = packagesFor system;
          runtime = "${runtimeFor pkgs}/lib/stag2/runtime";
          llvm = pkgs.llvmPackages_21;
          isLinux = pkgs.stdenv.hostPlatform.isLinux;
          defaultPackages = [ pkgs.git pkgs.gnumake pkgs.nodejs_24 llvm.clang llvm.llvm llvm.llvm.dev ]
            ++ pkgs.lib.optionals isLinux [ llvm.bintools ];
          defaultEnv = {
            STAG2_RUNTIME_A = "${runtime}/libstag_rt.a";
            STAG2_RUNTIME_BC = "${runtime}/stag_rt.bc";
            STAG2_JIT = "${workerFor pkgs}/bin/stag-jit";
          } // pkgs.lib.optionalAttrs isLinux {
            STAG2_LD = "${llvm.bintools}/bin/ld.lld";
          };
        in {
          default = pkgs.mkShellNoCC ({ packages = defaultPackages; } // defaultEnv);
        } // pkgs.lib.optionalAttrs (system == "x86_64-linux") (
          let
            mingwCc = pkgs.pkgsCross.mingw-ucrt-x86_64.llvmPackages_21.stdenv.cc;
            windowsRuntime = windowsRuntimeFor pkgs;
          in {
            windows-cross = pkgs.mkShellNoCC ({
              packages = defaultPackages;
              # Expose MinGW clang and unwrapped lld on PATH without adding
              # mingwCc to packages, whose cc-wrapper setup-hook would set
              # NIX_CC_WRAPPER_TARGET_HOST_x86_64_w64_mingw32=1 and leak host
              # Linux NIX_CFLAGS_COMPILE / NIX_LDFLAGS (-rpath, ELF -L) into
              # Windows cross-compiles.
              shellHook = ''
                export PATH="$PATH:${mingwCc}/bin:${llvm.lld}/bin"
              '';
              STAG2_WINDOWS_CLANG = "${mingwCc}/bin/x86_64-w64-mingw32-clang";
              STAG2_WINDOWS_LD = "${llvm.lld}/bin/ld.lld";
              STAG2_WINDOWS_RUNTIME_A = "${windowsRuntime}/lib/stag2/runtime/windows/libstag_rt.a";
            } // defaultEnv);
          }
        ));

      checks = eachSystem (system:
        let pkgs = packagesFor system;
        in {
          native = pkgs.runCommand "stag2-native-smoke" { nativeBuildInputs = [ pkgs.llvmPackages_21.clang pkgs.binutils ]; } ''
            bash ${./bootstrap/test-native.sh} ${self.packages.${system}.default}/bin
            bash ${./bootstrap/test-ffi.sh} --packaged ${self.packages.${system}.default}/bin/stag-build
            touch "$out"
          '';
        });

      packages = eachSystem (system:
        let pkgs = packagesFor system;
        in {
          stag-jit = workerFor pkgs;
          stag-runtime = runtimeFor pkgs;
          default = pkgs.llvmPackages_21.stdenv.mkDerivation {
            name = "stag2";
            src = self;
            nativeBuildInputs = [ pkgs.nodejs_24 pkgs.makeWrapper pkgs.gnumake ];
            disallowedRequisites = [ pkgs.nodejs_24 ];
            env = {
              STAG2_RUNTIME_A = "${runtimeFor pkgs}/lib/stag2/runtime/libstag_rt.a";
              STAG2_RUNTIME_BC = "${runtimeFor pkgs}/lib/stag2/runtime/stag_rt.bc";
              STAG2_JIT = "${workerFor pkgs}/bin/stag-jit";
              STAG2_CLANG = "${pkgs.llvmPackages_21.clang}/bin/clang";
            } // pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isLinux {
              STAG2_LD = "${pkgs.llvmPackages_21.bintools}/bin/ld.lld";
            };

            postPatch = ''
              patchShebangs bootstrap/node
            '';

            buildPhase = ''
              runHook preBuild
              export STAG_CACHE_DIR="$TMPDIR/cache"
              # Make uses the separately built runtime and worker above.
              make
              runHook postBuild
            '';

            installPhase = ''
              runHook preInstall
              mkdir -p "$out/lib/stag2/"{bin,build_system/build_app} "$out/bin"
              install -Dm644 -t "$out/lib/stag2/backends/native/jit" backends/native/jit/host.{c,h}
              install -Dm644 -t "$out/lib/stag2/backends/native/include" backends/native/include/stag_ffi.h
              ln -s "${runtimeFor pkgs}/lib/stag2/runtime" "$out/lib/stag2/runtime"
              cp build_system/build_app/{js_test_coord,js_test_worker}.mjs \
                "$out/lib/stag2/build_system/build_app/"
              cp -R _build/core "$out/lib/stag2/core"
              for tool in stag2 stag2_build; do
                install -m755 "_build/$tool" "$out/lib/stag2/bin/$tool"
                makeWrapper "$out/lib/stag2/bin/$tool" "$out/bin/$tool" \
                  --set-default STAG2_JIT "$STAG2_JIT" \
                  --set-default STAG2_CLANG "$STAG2_CLANG" ${pkgs.lib.optionalString pkgs.stdenv.hostPlatform.isLinux ''\
                  --set-default STAG2_LD "$STAG2_LD"''}
              done
              ln -s stag2 "$out/bin/stag"
              ln -s stag2_build "$out/bin/stag-build"
              runHook postInstall
            '';

            meta.mainProgram = "stag2";
          };
        } // pkgs.lib.optionalAttrs (system == "x86_64-linux") {
          stag-runtime-windows = windowsRuntimeFor pkgs;
        });
    };
}
