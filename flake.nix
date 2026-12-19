{
  description = "Virland CLI for Unkernel guests with native windows on macOS and headless mode on Linux";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/7a0f122f5090cf4c2ade2a13a0e229d4e19ba71f";
    agentgateway = {
      url = "github:r33drichards/agentgateway/7efefddd943d01bc74538cc9abf516e813caf4b9";
      flake = false;
    };
    rust-overlay = {
      url = "github:oxalica/rust-overlay/d7247da512f137bc56f529511a0fea50ec0b37b3";
      inputs.nixpkgs.follows = "nixpkgs";
    };
    computer-use = {
      url = "github:r33drichards/computer-use/bebeebc518461fac4f0fa89186f2c724c02d64dc";
      flake = false;
    };
    mcp-exec = {
      url = "github:r33drichards/mcp-exec/86a6aee684bae7db574473005c824f6602ef24ac";
      flake = false;
    };
    mcpjs.url = "github:r33drichards/mcp-js/453c6b29e4797efa204e417c2baf966fec6bc4ff";
  };

  outputs =
    inputs@{ nixpkgs, ... }:
    let
      guest = import ./guest/unkernel/computer-use/outputs.nix inputs;
      packages = builtins.mapAttrs (
        system: systemPackages:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          mac = pkgs.stdenv.hostPlatform.isDarwin;
          desktopOperations =
            if mac then guest.packages.aarch64-linux.desktopOperations else systemPackages.desktopOperations;
          clever-wasm = pkgs.callPackage ./host/clever-wasm { };
          unkernelHost = pkgs.callPackage ./host/unkernel-app.nix { };
          agentgateway = (pkgs.extend inputs.rust-overlay.overlays.default).callPackage
            ./host/agentgateway.nix { src = inputs.agentgateway; };
          virland = pkgs.callPackage ./host/virland-package.nix (
            {
              inherit desktopOperations agentgateway;
              cleverHost = clever-wasm;
            }
            // nixpkgs.lib.optionalAttrs mac {
              inherit unkernelHost;
              guestImage = systemPackages.unkernelImage;
            }
          );
        in
        systemPackages
        // {
          inherit virland desktopOperations agentgateway clever-wasm;
          virlandWithClever = virland; # Backward-compatible package name.
          default = virland;
        }
        // nixpkgs.lib.optionalAttrs mac { inherit unkernelHost; }
      ) guest.packages;
    in
    {
      inherit (guest) nixosModules;
      inherit packages;
      apps = builtins.mapAttrs (
        _: { virland, ... }:
        let
          cliApp = {
            type = "app";
            program = "${virland}/bin/virland";
            meta.description = virland.meta.description;
          };
        in
        {
          default = cliApp;
          virland = cliApp;
        }
      ) packages;
    };
}
