{
  description = "Instrumented macOS UI environment with millisecond causality, signal-processing oracles, and live WindowServer capture";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = {
    self,
    nixpkgs,
  }: let
    systems = ["aarch64-darwin" "x86_64-darwin" "x86_64-linux" "aarch64-linux"];
    forAllSystems = f: nixpkgs.lib.genAttrs systems (system: f nixpkgs.legacyPackages.${system});
  in {
    formatter = forAllSystems (pkgs: pkgs.alejandra);

    devShells = forAllSystems (pkgs: {
      default = pkgs.mkShell {
        packages =
          [
            pkgs.alejandra
            pkgs.jansson
            pkgs.just
            pkgs.python3
          ]
          ++ pkgs.lib.optionals pkgs.stdenv.hostPlatform.isDarwin [
            pkgs.apple-sdk_15
          ];
      };
    });

    checks = forAllSystems (pkgs: {
      no-comments = import ./checks/no-comments/test.nix {
        inherit pkgs;
        src = self;
      };
    });
  };
}
