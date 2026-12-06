{
  description = "Computer Use desktop and MCP-JS for NixOS and Docker";

  inputs = {
    desktop.url = "path:../../images/browser";
    mcpjs.url = "github:r33drichards/mcp-js/453c6b29e4797efa204e417c2baf966fec6bc4ff";
    nixpkgs.follows = "desktop/nixpkgs";
  };

  outputs = { self, nixpkgs, desktop, mcpjs, ... }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      forLinux = nixpkgs.lib.genAttrs systems;
      hosts = systems ++ [ "aarch64-darwin" ];
      forHosts = nixpkgs.lib.genAttrs hosts;
      linuxPackages = forLinux (system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          runtime = desktop.packages.${system}.runtime;
          server = mcpjs.packages.${system}.default.overrideAttrs (old: {
            cargoDeps = old.cargoDeps.overrideAttrs (vendor: {
              # Vendor staging depends on the pinned Cargo.lock and is shared across architectures.
              vendorStaging = vendor.vendorStaging.overrideAttrs (_: {
                outputHash = "sha256-4s0iJvbX/yzK+02CYRS1x2i0R6LtoFRkFHHr2ZOtg8A=";
              });
            });
          });
          ops = ../../images/mcp-js;
          gateway = pkgs.writeShellApplication {
            name = "computer-use-mcp-js";
            runtimeInputs = [ pkgs.coreutils ];
            text = ''
              # Fail closed if either desktop tool service is not available.
              for port in 8081 8082; do
                for attempt in $(seq 1 30); do
                  if (exec 9<>"/dev/tcp/127.0.0.1/$port") 2>/dev/null; then
                    break
                  fi
                  if [ "$attempt" -eq 30 ]; then
                    printf 'Computer Use upstream port %s is not ready\n' "$port" >&2
                    exit 1
                  fi
                  sleep 1
                done
              done
              data_dir="''${DATA_DIR:-/data}"
              export HOME="$data_dir/chrome/home"
              mkdir -p "$HOME" "$data_dir/mcp/sessions"
              cd "$HOME"
              export MCP_V8_HEAP_STORE=none
              export MCP_V8_MCP_CONFIG=${ops + "/mcp-servers.json"}
              export MCP_V8_SESSION_DB_PATH="$data_dir/mcp/sessions"
              export MCP_V8_RUN_JS_DESCRIPTION=@${ops + "/run_js.md"}
              export MCP_V8_INSTRUCTIONS=@${ops + "/instructions.md"}
              export MCP_V8_POLICIES_JSON='{"mcp_tools":{"policies":[{"url":"file://${ops + "/mcp_tools.rego"}"}]},"filesystem":{"policies":[{"url":"file://${ops + "/filesystem.rego"}"}]}}'
              exec ${server}/bin/server "$@"
            '';
          };
          # Mirror the rootfs pieces from the upstream Dockerfile without using it.
          rootfs = pkgs.runCommand "computer-use-rootfs" {} ''
            mkdir -p "$out"/{bin,usr/bin,etc,data}
            ln -s ${pkgs.bash}/bin/bash "$out/bin/sh"
            ln -s ${pkgs.bashInteractive}/bin/bash "$out/bin/bash"
            ln -s ${pkgs.coreutils}/bin/env "$out/usr/bin/env"
            ln -s ${gateway}/bin/computer-use-mcp-js "$out/bin/computer-use-mcp-js"
            printf 'root:x:0:0:root:/root:/bin/bash\nbrowser:x:1000:1000:browser:/data/chrome/home:/bin/bash\n' > "$out/etc/passwd"
            printf 'root:x:0:\nbrowser:x:1000:\n' > "$out/etc/group"
            echo 6272736a732d73657373696f6e2d3031 > "$out/etc/machine-id"
            ln -s ${pkgs.cacert}/etc/ssl "$out/etc/ssl"
            mkdir -p "$out/etc/chromium/policies/managed"
            echo '{"CommandLineFlagSecurityWarningsEnabled":false}' > "$out/etc/chromium/policies/managed/session.json"
          '';
        in {
          imageStream = pkgs.dockerTools.streamLayeredImage {
            name = "computer-use";
            tag = "nix";
            contents = [ rootfs runtime gateway server ];
            extraCommands = ''
              mkdir -p tmp
              chmod 1777 tmp
            '';
            config = {
              Entrypoint = [ "${runtime}/bin/browser-entrypoint" ];
              Env = [ "SESSION_MODE=1" "DATA_DIR=/data" "HOME=/data/chrome/home" ];
              User = "1000:1000";
              ExposedPorts."6080/tcp" = {};
            };
          };
          inherit gateway runtime;
        });
      unkernelImage = hostSystem:
        let
          guest = nixpkgs.lib.nixosSystem {
            system = "aarch64-linux";
            modules = [
              self.nixosModules.default
              (import ./unkernel-guest.nix { inherit (linuxPackages.aarch64-linux) runtime; })
            ];
          };
        in nixpkgs.legacyPackages.${hostSystem}.callPackage ./unkernel-image.nix { inherit guest; };
    in {
      packages = forHosts (system: (linuxPackages.${system} or {}) // {
        unkernelImage = unkernelImage system;
      });
      nixosModules.computer-use = import ./module.nix { packages = linuxPackages; };
      nixosModules.default = { lib, ... }: {
        imports = [ self.nixosModules.computer-use ];
        services.computer-use.enable = lib.mkDefault true;
      };
      nixosModules.docker = { pkgs, ... }: {
        assertions = [{
          assertion = builtins.elem pkgs.stdenv.hostPlatform.system systems;
          message = "Computer Use requires x86_64-linux or aarch64-linux.";
        }];
        systemd.tmpfiles.rules = [ "d /var/lib/computer-use 0700 1000 1000 -" ];
        virtualisation.oci-containers = {
          backend = "docker";
          containers.computer-use = {
            image = "computer-use:nix";
            imageStream = self.packages.${pkgs.stdenv.hostPlatform.system}.imageStream;
            pull = "never";
            ports = [ "127.0.0.1:6080:6080" ];
            volumes = [ "/var/lib/computer-use:/data" ];
            extraOptions = [ "--cap-drop=ALL" "--security-opt=no-new-privileges" "--shm-size=512m" ];
          };
        };
        # Do not give host users membership in the Docker group here.
      };
    };
}
