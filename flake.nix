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

      scry_glass = pkgs.stdenv.mkDerivation {
        pname = "scry-glassd";
        version = "0.1.0";
        src = self;
        buildInputs =
          darwinSdkInputs
          ++ [
            pkgs.jansson
          ];
        buildPhase = ''
          runHook preBuild
          make -C src/glass all
          runHook postBuild
        '';
        doCheck = true;
        checkPhase = ''
          runHook preCheck
          make -C src/glass verify-macho verify-core-pure verify-auth-pure
          runHook postCheck
        '';
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/bin" "$out/lib" "$out/include/scry"
          install -m 0755 src/glass/build/scry-glassd "$out/bin/scry-glassd"
          install -m 0644 src/glass/build/libscry_glass_core.a "$out/lib/libscry_glass_core.a"
          install -m 0644 src/glass/build/libscry_glass_engine.a "$out/lib/libscry_glass_engine.a"
          install -m 0644 src/glass/build/libscry_auth.a "$out/lib/libscry_auth.a"
          install -m 0644 include/scry/glass.h "$out/include/scry/glass.h"
          install -m 0644 include/scry/glass_host.h "$out/include/scry/glass_host.h"
          install -m 0644 include/scry/glass_engine.h "$out/include/scry/glass_engine.h"
          runHook postInstall
        '';
      };

      scry_vm = pkgs.stdenv.mkDerivation {
        pname = "scry-vmd";
        version = "0.1.0";
        src = self;
        dontStrip = true;
        nativeBuildInputs = [
          pkgs.darwin.sigtool
        ];
        buildInputs =
          darwinSdkInputs
          ++ [
            pkgs.jansson
          ];
        buildPhase = ''
          runHook preBuild
          make -C src/vm all
          runHook postBuild
        '';
        doCheck = true;
        checkPhase = ''
          runHook preCheck
          make -C src/vm verify-macho
          runHook postCheck
        '';
        installPhase = ''
          runHook preInstall
          mkdir -p "$out/bin" "$out/lib" "$out/share/scry"
          install -m 0755 src/vm/build/scry-vmd "$out/bin/scry-vmd"
          install -m 0644 src/vm/build/libscry_vm_core.a "$out/lib/libscry_vm_core.a"
          install -m 0644 src/vm/scry-vmd.entitlements "$out/share/scry/scry-vmd.entitlements"
          runHook postInstall
        '';
        postFixup = ''
          codesign --force --sign - --entitlements src/vm/scry-vmd.entitlements "$out/bin/scry-vmd"
        '';
      };

      default = pkgs.symlinkJoin {
        name = "scry-0.1.0";
        paths = [
          scry
          scryd
          scry_glass
          scry_vm
          libscry_probe
          libscry_core
        ];
        postBuild = ''
          rm -f "$out/bin/scry" "$out/bin/scryd" "$out/bin/scry-glassd" "$out/bin/scry-vmd"
          install -m 0755 "${scry}/bin/scry" "$out/bin/scry"
          install -m 0755 "${scryd}/bin/scryd" "$out/bin/scryd"
          install -m 0755 "${scry_glass}/bin/scry-glassd" "$out/bin/scry-glassd"
          install -m 0755 "${scry_vm}/bin/scry-vmd" "$out/bin/scry-vmd"
          mkdir -p "$out/share/scry/skills/scry"
          install -m 0644 "${self}/skills/scry/SKILL.md" "$out/share/scry/skills/scry/SKILL.md"
        '';
      };
    in {
      inherit
        libscry_core
        libscry_probe
        scry_glass
        scry_vm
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

      glass-unit-tests = pkgs.stdenv.mkDerivation {
        name = "scry-glass-unit-tests";
        src = self;
        buildInputs =
          darwinSdkInputs
          ++ [
            pkgs.jansson
          ];
        buildPhase = ''
          runHook preBuild
          make -C tests/glass unit auth
          runHook postBuild
        '';
        doCheck = true;
        checkPhase = ''
          runHook preCheck
          ./tests/glass/build/test_glass_unit
          ./tests/glass/build/test_glass_auth
          ./tests/glass/build/test_fidelity_conformance
          ./tests/glass/build/test_vm_unit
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
