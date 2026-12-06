{ packages }:
{ config, lib, pkgs, ... }:

let
  cfg = config.services.computer-use;
  system = pkgs.stdenv.hostPlatform.system;
  stateDir = "/var/lib/computer-use";
  dataDir = "/data";
  serviceConfig = {
    User = "computer-use";
    Group = "computer-use";
    StateDirectory = "computer-use";
    StateDirectoryMode = "0700";
    BindPaths = [ "${stateDir}:${dataDir}" ];
    WorkingDirectory = dataDir;
    UMask = "0077";
    NoNewPrivileges = true;
    Restart = "on-failure";
    RestartSec = "2s";
  };
in {
  options.services.computer-use = {
    enable = lib.mkEnableOption "the Computer Use desktop and MCP server";
    mcp = {
      bindAddress = lib.mkOption {
        type = lib.types.str;
        default = "127.0.0.1";
        description = "Address for the Streamable HTTP MCP endpoint.";
      };
      port = lib.mkOption {
        type = lib.types.port;
        default = 8080;
        description = "Port for the Streamable HTTP MCP endpoint.";
      };
    };
  };

  config = lib.mkIf cfg.enable {
    assertions = [{
      assertion = builtins.hasAttr system packages;
      message = "Computer Use requires x86_64-linux or aarch64-linux.";
    }];

    users.groups.computer-use = {};
    users.users.computer-use = {
      isSystemUser = true;
      group = "computer-use";
      home = "${stateDir}/chrome/home";
    };

    systemd.services.computer-use-desktop = {
      description = "Computer Use desktop and local tool servers";
      wantedBy = [ "multi-user.target" ];
      environment = {
        DATA_DIR = dataDir;
        SESSION_MODE = "1";
        XDG_RUNTIME_DIR = "/run/computer-use";
        WEBSOCKIFY_BIND = "127.0.0.1";
        BROWSER_MCP_BIND_HOST = "127.0.0.1";
      };
      serviceConfig = serviceConfig // {
        ExecStart = "${packages.${system}.runtime}/bin/browser-entrypoint";
        RuntimeDirectory = "computer-use";
        RuntimeDirectoryMode = "0700";
        PrivateTmp = true;
        KillMode = "mixed";
        TimeoutStopSec = "20s";
      };
    };

    systemd.services.computer-use-mcp = {
      description = "Computer Use MCP gateway";
      wantedBy = [ "multi-user.target" ];
      requires = [ "computer-use-desktop.service" ];
      after = [ "computer-use-desktop.service" ];
      partOf = [ "computer-use-desktop.service" ];
      environment = {
        DATA_DIR = dataDir;
        MCP_V8_BIND_HOST = cfg.mcp.bindAddress;
        MCP_V8_HTTP_PORT = toString cfg.mcp.port;
        MCP_V8_ALLOWED_ORIGINS = "http://localhost:${toString cfg.mcp.port},http://127.0.0.1:${toString cfg.mcp.port}";
      };
      serviceConfig = serviceConfig // {
        ExecStart = "${packages.${system}.gateway}/bin/computer-use-mcp-js";
      };
    };
  };
}
