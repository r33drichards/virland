{
  description = "Virland native macOS windows and CLI for Unkernel guests";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/7a0f122f5090cf4c2ade2a13a0e229d4e19ba71f";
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
      pkgs = nixpkgs.legacyPackages.aarch64-darwin;
      inherit (guest.packages.aarch64-linux) desktopOperations;
      unkernelHost = pkgs.callPackage ./host/unkernel-app.nix { };
      virland = pkgs.callPackage ./host/virland-package.nix {
        inherit desktopOperations unkernelHost;
        guestImage = guest.packages.aarch64-darwin.unkernelImage;
      };
      cliApp = {
        type = "app";
        program = "${virland}/bin/virland";
        meta.description = virland.meta.description;
      };
    in
    {
      inherit (guest) nixosModules;
      packages = guest.packages // {
        aarch64-darwin = guest.packages.aarch64-darwin // {
          inherit desktopOperations unkernelHost virland;
          default = virland;
        };
      };
      apps.aarch64-darwin = {
        default = cliApp;
        virland = cliApp;
      };
    };
}
