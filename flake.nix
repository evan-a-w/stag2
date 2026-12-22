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
      eachSystem = nixpkgs.lib.genAttrs [
        "aarch64-darwin" "x86_64-darwin"
        "aarch64-linux" "x86_64-linux"
      ];
    in {
      devShells = eachSystem (system:
        let pkgs = packagesFor system;
        in {
          default = pkgs.mkShellNoCC {
            packages = [ pkgs.git pkgs.gnumake pkgs.nodejs_24 ];
          };
        });

      packages = eachSystem (system:
        let pkgs = packagesFor system;
        in {
          default = pkgs.stdenvNoCC.mkDerivation {
            name = "stag2";
            src = self;
            nativeBuildInputs = [ pkgs.nodejs_24 pkgs.makeWrapper ];

            postPatch = ''
              patchShebangs bootstrap/node
            '';

            installPhase = ''
              runHook preInstall
              # Preserve the driver's relative import of the JS host and its workers.
              mkdir -p "$out/lib/stag2/"{_build,build_system/build_app} "$out/bin"
              cp build_system/build_app/{host,js_test_coord,js_test_worker}.mjs \
                "$out/lib/stag2/build_system/build_app/"
              cp bootstrap/node "$out/lib/stag2/node"
              for tool in stag2 stag2_build; do
                cp "_build/$tool.mjs" "$out/lib/stag2/_build/"
                makeWrapper "$out/lib/stag2/node" "$out/bin/$tool" \
                  --prefix PATH : "${pkgs.nodejs_24}/bin" \
                  --add-flags "$out/lib/stag2/_build/$tool.mjs"
              done
              runHook postInstall
            '';

            meta.mainProgram = "stag2";
          };
        });
    };
}
