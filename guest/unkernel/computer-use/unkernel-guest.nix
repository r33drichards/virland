{ runtime }:
{
  config,
  lib,
  pkgs,
  ...
}:

let
  # The Unkernel guest is always ARM64, independent of the host architecture.
  codexVersion = "0.178.0";
  codex = pkgs.stdenvNoCC.mkDerivation {
    pname = "codex";
    version = codexVersion;
    src = pkgs.fetchurl {
      url = "https://registry.npmjs.org/@openai/codex/-/codex-${codexVersion}-linux-arm64.tgz";
      hash = "sha512-gWK0bE5DGVbjihSwp/gC60ihEdEx+Sdyth1mR8xojzFkLIjG24qP+5wKHPCm18/yYvudQKiey0z9KxC+ZsY5kQ==";
    };
    nativeBuildInputs = [
      pkgs.autoPatchelfHook
      pkgs.makeWrapper
      pkgs.installShellFiles
    ];
    buildInputs = [ pkgs.stdenv.cc.cc.lib ];
    installPhase = ''
      # Keep the CLI alongside its package manifest, helpers and resources.
      mkdir -p "$out/libexec" "$out/bin"
      cp -r vendor/aarch64-unknown-linux-musl "$out/libexec/codex"
      cli="$out/libexec/codex/bin/codex"
      makeWrapper "$cli" "$out/bin/codex" --prefix PATH : "$out/libexec/codex/codex-path"
      installShellCompletion --cmd codex \
        --bash <("$cli" completion bash) \
        --fish <("$cli" completion fish) \
        --zsh <("$cli" completion zsh)
    '';
    doInstallCheck = true;
    installCheckPhase = ''
      test "$("$out/bin/codex" --version)" = "codex-cli ${codexVersion}"
      "$out/libexec/codex/codex-path/rg" --version
    '';
  };
  desktopService = "computer-use-desktop.service";
  startDesktop = pkgs.writeShellScript "computer-use-unkernel-session" ''
    export VIRLAND_TERMINAL_SHELL=${pkgs.zsh}/bin/zsh
    if ${pkgs.gnugrep}/bin/grep -qw 'virland.desktop=1' /proc/cmdline; then
      export XWAYLAND_BIN="${pkgs.xwayland}/bin/Xwayland"
    else
      export COMPUTER_USE_ROOTLESS=1
    fi
    if ! ${pkgs.gnugrep}/bin/grep -qw 'virland.managed=1' /proc/cmdline; then
      exec /usr/lib/kw/bin/wland ${runtime}/bin/browser-entrypoint
    fi

    # The host end of the vsock disappears at hibernation. Keep the
    # compositor and all client sockets in the VM so only the viewer resets.
    export WAYLAND_DISPLAY=wayland-0
    /usr/lib/kw/wlandr --profile session --link vsock:2:1023 --display "$WAYLAND_DISPLAY" &
    relay=$!
    for attempt in {1..100}; do
      if [[ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]]; then
        if [[ -r /etc/profile.d/kw-wayland.sh ]]; then source /etc/profile.d/kw-wayland.sh; fi
        exec ${runtime}/bin/browser-entrypoint
      fi
      kill -0 "$relay" || exit 1
      sleep 0.1
    done
    echo "Timed out waiting for the Wayland session" >&2
    exit 1
  '';
  runInSession = pkgs.writeShellScript "virland-run-in-session" ''
    set -e
    source /run/computer-use/session-env
    export PATH="$PATH:/run/current-system/sw/bin"
    export SHELL="$VIRLAND_TERMINAL_SHELL"
    cd "$HOME"
    exec "$@"
  '';
  openWindow = pkgs.writeShellScriptBin "virland-open" ''
    set -eu
    if [[ $# -eq 0 ]]; then
      echo "Pass a program to open." >&2
      exit 2
    fi
    for attempt in {1..50}; do
      if [[ -S /run/computer-use/bus && -r /run/computer-use/session-env ]]; then
        break
      fi
      sleep 0.2
    done
    if [[ ! -S /run/computer-use/bus || ! -r /run/computer-use/session-env ]]; then
      echo "The graphical session is not ready." >&2
      exit 1
    fi
    pid=$(systemctl show --property=MainPID --value ${desktopService})
    if [[ -z "$pid" || "$pid" = 0 ]]; then
      echo "The graphical session is not running." >&2
      exit 1
    fi
    # Join the session's /data mount and private X11 socket, then drop
    # privileges before reading its environment or running the program.
    session=(
      nsenter --target "$pid" --mount
      --setuid "$(id -u computer-use)" --setgid "$(id -g computer-use)"
      -- ${runInSession}
    )
    if ! "''${session[@]}" bash -c 'type -P -- "$1" >/dev/null' virland-open "$1"; then
      echo "Program not available in the graphical session: $1" >&2
      exit 127
    fi
    # A launcher may fork the actual app and exit, as Chromium does.
    exec systemd-run --quiet --collect --expand-environment=no --service-type=exec \
      --property=ExitType=cgroup --property=PartOf=${desktopService} \
      -- "''${session[@]}" "$@"
  '';
  desktopPath = ''
    if [[ "''${XDG_RUNTIME_DIR:-}" == /run/computer-use && -r /run/computer-use/session-env ]]; then
      virland_session_path=$(${pkgs.bash}/bin/bash -c 'source /run/computer-use/session-env && printf "%s" "$PATH"')
      if [[ -n "$virland_session_path" && "$PATH" != "$virland_session_path" && "$PATH" != "$virland_session_path":* ]]; then
        export PATH="$virland_session_path:$PATH"
      fi
      unset virland_session_path
    fi
  '';
in
{
  imports = [ ../home/linux.nix ];

  boot.isContainer = true;
  boot.initrd.systemd.enable = false;
  boot.nixStoreMountOpts = [ ];
  system.stateVersion = "26.05";
  nix.settings.experimental-features = [
    "nix-command"
    "flakes"
  ];
  environment.systemPackages = [
    openWindow
    codex
    pkgs.htop
  ];
  environment.etc."codex/config.toml".text = ''
    [mcp_servers.computer-use]
    url = "http://127.0.0.1:${toString config.services.computer-use.mcp.port}/mcp"
  '';
  programs.bash.interactiveShellInit = desktopPath;
  programs.zsh.interactiveShellInit = desktopPath;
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
    environment.MCP_V8_EXECUTION_TIMEOUT = "90";
    path = [
      pkgs.foot
      pkgs.htop
    ];
    serviceConfig.ExecStart = lib.mkForce (toString startDesktop);
  };
}
