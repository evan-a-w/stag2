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
          src = ./backends/native/jit;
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
        let llvm = pkgs.llvmPackages_21;
        in llvm.stdenv.mkDerivation {
          name = "stag-runtime";
          src = pkgs.lib.fileset.toSource {
            root = ./backends/native;
            fileset = pkgs.lib.fileset.unions [
              ./backends/native/include
              ./backends/native/runtime
              ./backends/native/jit/host.c
              ./backends/native/jit/host.h
            ];
          };
          nativeBuildInputs = [ llvm.llvm ];
          dontConfigure = true;
          buildPhase = "bash runtime/build.sh build";
          installPhase = ''
            install -Dm644 -t "$out/lib/stag2/runtime" build/libstag_rt.a build/stag_rt.bc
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
        in {
          default = pkgs.mkShellNoCC {
            packages = [ pkgs.git pkgs.gnumake pkgs.nodejs_24 llvm.clang llvm.llvm llvm.llvm.dev ];
            STAG2_RUNTIME_A = "${runtime}/libstag_rt.a";
            STAG2_RUNTIME_BC = "${runtime}/stag_rt.bc";
            STAG2_JIT = "${workerFor pkgs}/bin/stag-jit";
          };
        });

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
          default = pkgs.stdenvNoCC.mkDerivation {
            name = "stag2";
            src = self;
            env.NODE_OPTIONS = "--max-old-space-size=8192";
            nativeBuildInputs = [ pkgs.nodejs_24 pkgs.makeWrapper ];

            postPatch = ''
              patchShebangs bootstrap/node
            '';

            installPhase = ''
              runHook preInstall
              # Preserve the driver's relative import of the JS host and its workers.
              mkdir -p "$out/lib/stag2/"{_build,build_system/build_app,cli/host/node} "$out/bin"
              install -Dm644 -t "$out/lib/stag2/backends/native/jit" backends/native/jit/host.{c,h}
              install -Dm644 -t "$out/lib/stag2/backends/native/include" backends/native/include/stag_ffi.h
              ln -s "${runtimeFor pkgs}/lib/stag2/runtime" "$out/lib/stag2/runtime"
              cp cli/host/node/platform.mjs "$out/lib/stag2/cli/host/node/"
              cp build_system/build_app/{js_test_coord,js_test_worker}.mjs \
                "$out/lib/stag2/build_system/build_app/"
              cp bootstrap/node "$out/lib/stag2/node"
              for tool in stag2 stag2_build; do
                cp "_build/$tool.mjs" "$out/lib/stag2/_build/"
                makeWrapper "$out/lib/stag2/node" "$out/bin/$tool" \
                  --prefix PATH : "${pkgs.nodejs_24}/bin" \
                  --set-default STAG2_JIT "${workerFor pkgs}/bin/stag-jit" \
                  --set-default STAG2_CLANG "${pkgs.llvmPackages_21.clang}/bin/clang" \
                  --add-flags "$out/lib/stag2/_build/$tool.mjs"
              done
              ln -s stag2 "$out/bin/stag"
              ln -s stag2_build "$out/bin/stag-build"
              runHook postInstall
            '';

            meta.mainProgram = "stag2";
          };
        });
    };
}
