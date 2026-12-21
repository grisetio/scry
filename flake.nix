{
  description = "Instrumented macOS UI environment with millisecond causality, signal-processing oracles, and live WindowServer capture";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = {
    self,
    nixpkgs,
  }: let
    systems = ["aarch64-darwin" "x86_64-darwin" "x86_64-linux" "aarch64-linux"];
    forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});

    mkDarwinSdkInputs = pkgs: [
      pkgs.apple-sdk_15
      (pkgs.darwinMinVersionHook "15.0")
    ];

    mkDarwinPackages = pkgs: let
      darwinSdkInputs = mkDarwinSdkInputs pkgs;

      libscry_core = pkgs.stdenv.mkDerivation {
        pname = "libscry_core";
        version = "0.1.0";
        src = self;
        nativeBuildInputs = [
          pkgs.python3
        ];
        buildInputs = darwinSdkInputs;
        buildPhase = ''
          runHook preBuild
          make -C src/core lib
          runHook postBuild
        '';
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/lib" "$out/include/scry"
          install -m 0644 .work/build/core/libscry_core.a "$out/lib/libscry_core.a"
          install -m 0644 include/scry/*.h "$out/include/scry/"
          runHook postInstall
        '';
      };

      libscry_probe = pkgs.stdenv.mkDerivation {
        pname = "libscry_probe";
        version = "0.1.0";
        src = self;
        buildInputs =
          darwinSdkInputs
          ++ [
            pkgs.jansson
          ];
        buildPhase = ''
          runHook preBuild
          make -C src/probe all
          runHook postBuild
        '';
        doCheck = true;
        checkPhase = ''
          runHook preCheck
          make -C src/probe verify-macho
          runHook postCheck
        '';
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/lib" "$out/include/scry"
          install -m 0755 src/probe/build/libscry_probe.dylib "$out/lib/libscry_probe.dylib"
          install -m 0644 src/probe/build/libscry_probe.a "$out/lib/libscry_probe.a"
          install -m 0644 include/scry/probe.h "$out/include/scry/probe.h"
          runHook postInstall
        '';
      };

      scryd = pkgs.stdenv.mkDerivation {
        pname = "scryd";
        version = "0.1.0";
        src = self;
        nativeBuildInputs = [
          pkgs.python3
        ];
        buildInputs =
          darwinSdkInputs
          ++ [
            pkgs.jansson
          ];
        buildPhase = ''
          runHook preBuild
          make -C src/cli scryd
          runHook postBuild
        '';
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/bin"
          install -m 0755 build/scryd "$out/bin/scryd"
          runHook postInstall
        '';
      };

      scry = pkgs.stdenv.mkDerivation {
        pname = "scry";
        version = "0.1.0";
        src = self;
        buildInputs =
          darwinSdkInputs
          ++ [
            pkgs.jansson
          ];
        buildPhase = ''
          runHook preBuild
          make -C src/cli scry
          runHook postBuild
        '';
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/bin"
          install -m 0755 build/scry "$out/bin/scry"
          runHook postInstall
        '';
      };

      default = pkgs.symlinkJoin {
        name = "scry-0.1.0";
        paths = [
          scry
          scryd
          libscry_probe
          libscry_core
        ];
        postBuild = ''
          rm -f "$out/bin/scry" "$out/bin/scryd"
          install -m 0755 "${scry}/bin/scry" "$out/bin/scry"
          install -m 0755 "${scryd}/bin/scryd" "$out/bin/scryd"
        '';
      };
    in {
      inherit
        libscry_core
        libscry_probe
        scryd
        scry
        default
        ;
    };

    mkDarwinChecks = pkgs: let
      darwinSdkInputs = mkDarwinSdkInputs pkgs;
    in {
      core-tests = pkgs.stdenv.mkDerivation {
        name = "scry-core-tests";
        src = self;
        nativeBuildInputs = [
          pkgs.python3
        ];
        buildInputs = darwinSdkInputs;
        buildPhase = ''
          runHook preBuild
          make -C src/core all
          runHook postBuild
        '';
        doCheck = true;
        checkPhase = ''
          runHook preCheck
          make -C src/core test
          runHook postCheck
        '';
        installPhase = ''
          touch "$out"
        '';
      };

      probe-unit-tests = pkgs.stdenv.mkDerivation {
        name = "scry-probe-unit-tests";
        src = self;
        buildInputs =
          darwinSdkInputs
          ++ [
            pkgs.jansson
          ];
        buildPhase = ''
          runHook preBuild
          make -C tests/probe unit
          runHook postBuild
        '';
        doCheck = true;
        checkPhase = ''
          runHook preCheck
          ./tests/probe/build/test_probe_unit
          runHook postCheck
        '';
        installPhase = ''
          touch "$out"
        '';
      };

      cli-tests = pkgs.stdenv.mkDerivation {
        name = "scry-cli-tests";
        src = self;
        nativeBuildInputs = [
          pkgs.python3
        ];
        buildInputs =
          darwinSdkInputs
          ++ [
            pkgs.jansson
          ];
        buildPhase = ''
          runHook preBuild
          make -C src/cli all
          make -C tests/cli all
          runHook postBuild
        '';
        doCheck = true;
        checkPhase = ''
          runHook preCheck
          HOME="$TMPDIR" PYTHONDONTWRITEBYTECODE=1 SCRY_DOCTOR_NO_FRAMEWORKS=1 python3 -I tests/cli/run_tests.py --build "$PWD/build"
          runHook postCheck
        '';
        installPhase = ''
          touch "$out"
        '';
      };
    };
  in {
    formatter = forAllSystems (pkgs: pkgs.alejandra);

    devShells = forAllSystems (pkgs: {
      default = pkgs.mkShell {
        packages = [
          pkgs.alejandra
          pkgs.jansson
          pkgs.just
          pkgs.python3
        ];
        buildInputs = pkgs.lib.optionals pkgs.stdenv.hostPlatform.isDarwin (mkDarwinSdkInputs pkgs);
      };
    });

    packages =
      forAllSystems (pkgs:
        pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isDarwin (mkDarwinPackages pkgs));

    checks = forAllSystems (pkgs:
      {
        no-comments = import ./checks/no-comments/test.nix {
          inherit pkgs;
          src = self;
        };

        calibration-static =
          pkgs.runCommand "calibration-static-check" {
            nativeBuildInputs = [
              pkgs.python3
            ];
          } ''
            cp -r ${self} src
            chmod -R u+w src
            cd src
            PYTHONDONTWRITEBYTECODE=1 python3 -I -B -m unittest discover -q -s tests/calibration/selftest
            PYTHONDONTWRITEBYTECODE=1 python3 -I tests/calibration/validate_calibration.py --repo-root . --static-only
            touch "$out"
          '';
      }
      // pkgs.lib.optionalAttrs pkgs.stdenv.hostPlatform.isDarwin (mkDarwinChecks pkgs));
  };
}
