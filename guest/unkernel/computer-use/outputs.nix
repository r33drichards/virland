{
  self,
  nixpkgs,
  computer-use,
  mcp-exec,
  mcpjs,
  agentgateway,
  rust-overlay,
  ...
}:
let
  systems = [
    "x86_64-linux"
    "aarch64-linux"
  ];
  forLinux = nixpkgs.lib.genAttrs systems;
  hosts = systems ++ [ "aarch64-darwin" ];
  forHosts = nixpkgs.lib.genAttrs hosts;
  linuxPackages = forLinux (
    system:
    let
      pkgs = nixpkgs.legacyPackages.${system};
      browser = import ./browser-runtime.nix { inherit pkgs computer-use mcp-exec gateway; };
      inherit (browser) desktopOperations runtime;
      server = mcpjs.packages.${system}.default.overrideAttrs (old: {
        cargoDeps = old.cargoDeps.overrideAttrs (vendor: {
          # Vendor staging depends on the pinned Cargo.lock and is shared across architectures.
          vendorStaging = vendor.vendorStaging.overrideAttrs (_: {
            outputHash = "sha256-4s0iJvbX/yzK+02CYRS1x2i0R6LtoFRkFHHr2ZOtg8A=";
          });
        });
      });
      ops = computer-use.outPath + "/images/mcp-js";
      mcpServers = pkgs.writeText "computer-use-mcp-servers.json" (builtins.toJSON [
        {
          name = "browser";
          transport = "stdio";
          command = "browser-mcp";
        }
        {
          name = "exec";
          transport = "stdio";
          command = "computer-use-exec";
        }
      ]);
      guestAgentgateway = (pkgs.extend rust-overlay.overlays.default).callPackage
        ../../../host/agentgateway.nix { src = agentgateway; };
      codeGateway = pkgs.writeShellApplication {
        name = "computer-use-mcp-code";
        runtimeInputs = [ pkgs.coreutils ];
        text = ''
          data_dir="''${DATA_DIR:-/data}"
          export HOME="$data_dir/chrome/home"
          mkdir -p "$HOME" "$data_dir/mcp/sessions"
          cd "$HOME"
          export MCP_V8_BIND_HOST="''${MCP_V8_BIND_HOST:-127.0.0.1}"
          export MCP_V8_HTTP_PORT="''${MCP_V8_HTTP_PORT:-8080}"
          export MCP_V8_ALLOWED_ORIGINS="''${MCP_V8_ALLOWED_ORIGINS:-http://localhost:$MCP_V8_HTTP_PORT,http://127.0.0.1:$MCP_V8_HTTP_PORT}"
          export MCP_V8_HEAP_STORE=none
          export MCP_V8_MCP_CONFIG=${mcpServers}
          export MCP_V8_MCP_STUBS=false
          export MCP_V8_SESSION_DB_PATH="$data_dir/mcp/sessions"
          export MCP_V8_RUN_JS_DESCRIPTION=@${ops + "/run_js.md"}
          instructions='Discover the available guest tools with mcp.listTools() inside run_js.'
          if [[ "''${COMPUTER_USE_ROOTLESS:-0}" == 1 ]]; then
            instructions+=' In this rootless guest, desktop_execute controls Wayland windows. Call getWindows for window IDs, then pass windowId to target the listed window. Coordinates are relative to that window.'
          fi
          MCP_V8_INSTRUCTIONS="$instructions"$'\n\n'"$(< ${ops + "/instructions.md"})"
          export MCP_V8_INSTRUCTIONS
          export MCP_V8_POLICIES_JSON='{"mcp_tools":{"policies":[{"url":"file://${ops + "/mcp_tools.rego"}"}]},"filesystem":{"policies":[{"url":"file://${ops + "/filesystem.rego"}"}]}}'
          exec ${server}/bin/server "$@"
        '';
      };
      gateway = pkgs.writeShellApplication {
        # Keep the desktop entrypoint's existing command name.
        name = "computer-use-mcp-js";
        runtimeInputs = [ pkgs.coreutils pkgs.nodejs_22 ];
        text = ''
          umask 077
          exec node ${./mcp-gateway.mjs} \
            ${codeGateway}/bin/computer-use-mcp-code ${guestAgentgateway}/bin/agentgateway ${mcpServers}
        '';
      };
      # Mirror the rootfs pieces from the upstream Dockerfile without using it.
      rootfs = pkgs.runCommand "computer-use-rootfs" { } ''
        mkdir -p "$out"/{bin,usr/bin,etc,data}
        ln -s ${pkgs.bash}/bin/bash "$out/bin/sh"
        ln -s ${pkgs.bashInteractive}/bin/bash "$out/bin/bash"
        ln -s ${pkgs.coreutils}/bin/env "$out/usr/bin/env"
        printf 'root:x:0:0:root:/root:/bin/bash\nbrowser:x:1000:1000:browser:/data/chrome/home:/bin/bash\n' > "$out/etc/passwd"
        printf 'root:x:0:\nbrowser:x:1000:\n' > "$out/etc/group"
        echo 6272736a732d73657373696f6e2d3031 > "$out/etc/machine-id"
        ln -s ${pkgs.cacert}/etc/ssl "$out/etc/ssl"
        mkdir -p "$out/etc/chromium/policies/managed"
        echo '{"CommandLineFlagSecurityWarningsEnabled":false}' > "$out/etc/chromium/policies/managed/session.json"
      '';
    in
    {
      imageStream = pkgs.dockerTools.streamLayeredImage {
        name = "computer-use";
        tag = "nix";
        contents = [
          rootfs
          runtime
        ];
        extraCommands = ''
          mkdir -p tmp
          chmod 1777 tmp
        '';
        config = {
          Entrypoint = [ "${runtime}/bin/browser-entrypoint" ];
          Env = [
            "SESSION_MODE=1"
            "DATA_DIR=/data"
            "HOME=/data/chrome/home"
            "MCP_V8_BIND_HOST=0.0.0.0"
          ];
          User = "1000:1000";
          ExposedPorts = {
            "6080/tcp" = { };
            "8080/tcp" = { };
          };
        };
      };
      inherit desktopOperations gateway runtime;
    }
  );
  unkernelImage =
    hostSystem:
    let
      guest = nixpkgs.lib.nixosSystem {
        system = "aarch64-linux";
        modules = [
          self.nixosModules.default
          (import ./unkernel-guest.nix { inherit (linuxPackages.aarch64-linux) runtime; })
        ];
      };
    in
    nixpkgs.legacyPackages.${hostSystem}.callPackage ./unkernel-image.nix { inherit guest; };
in
{
  packages = forHosts (
    system:
    (linuxPackages.${system} or { })
    // {
      # Stage the Linux tree on a case-sensitive filesystem. Darwin's Nix
      # volume can merge distinct paths when restoring their original case.
      unkernelImage = unkernelImage (if system == "aarch64-darwin" then "aarch64-linux" else system);
    }
  );
  nixosModules.computer-use = import ./module.nix { packages = linuxPackages; };
  nixosModules.default =
    { lib, ... }:
    {
      imports = [ self.nixosModules.computer-use ];
      services.computer-use.enable = lib.mkDefault true;
    };
  nixosModules.docker =
    { pkgs, ... }:
    {
      assertions = [
        {
          assertion = builtins.elem pkgs.stdenv.hostPlatform.system systems;
          message = "Computer Use requires x86_64-linux or aarch64-linux.";
        }
      ];
      systemd.tmpfiles.rules = [ "d /var/lib/computer-use 0700 1000 1000 -" ];
      virtualisation.oci-containers = {
        backend = "docker";
        containers.computer-use = {
          image = "computer-use:nix";
          imageStream = self.packages.${pkgs.stdenv.hostPlatform.system}.imageStream;
          pull = "never";
          ports = [
            "127.0.0.1:6080:6080"
            "127.0.0.1:8080:8080"
          ];
          volumes = [ "/var/lib/computer-use:/data" ];
          extraOptions = [
            "--cap-drop=ALL"
            "--security-opt=no-new-privileges"
            "--shm-size=512m"
          ];
        };
      };
      # Do not give host users membership in the Docker group here.
    };
}
