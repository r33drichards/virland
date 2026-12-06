{ runtime }:
{ lib, pkgs, ... }:

let
  startDesktop = pkgs.writeShellScript "computer-use-unkernel-session" ''
    if ${pkgs.gnugrep}/bin/grep -qw 'virland.desktop=1' /proc/cmdline; then
      export XWAYLAND_BIN="${pkgs.xwayland}/bin/Xwayland"
    else
      export COMPUTER_USE_ROOTLESS=1
    fi
    exec /usr/lib/kw/bin/wland ${runtime}/bin/browser-entrypoint
  '';
in
{
  boot.isContainer = true;
  boot.initrd.systemd.enable = false;
  boot.nixStoreMountOpts = [];
  system.stateVersion = "26.05";
  environment.systemPackages = [ pkgs.htop ];
  networking = {
    hostName = "computer-use";
    useDHCP = false;
    useHostResolvConf = false;
    # The Unkernel direct network backend forwards DNS through the host.
    nameservers = [ "10.0.2.3" ];
    firewall.enable = false;
  };

  systemd.services.unkernel-tty = {
    description = "Unkernel host connections";
    wantedBy = [ "multi-user.target" ];
    serviceConfig = {
      ExecStart = "/usr/bin/kwbox tty serve";
      Restart = "on-failure";
    };
  };

  systemd.services.computer-use-desktop = {
    path = [ pkgs.foot pkgs.htop ];
    serviceConfig.ExecStart = lib.mkForce (toString startDesktop);
  };

  systemd.services.computer-use-mcp.environment.MCP_V8_EXECUTION_TIMEOUT = "90";
}
