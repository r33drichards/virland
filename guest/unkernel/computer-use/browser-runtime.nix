# Computer Use's browser runtime with Virland's Wayland and ARM64 changes.
{
  pkgs,
  computer-use,
  mcp-exec,
  gateway,
}:

let
  upstream = computer-use.outPath + "/images/browser";
  patched = pkgs.applyPatches {
    name = "virland-computer-use-browser-source";
    src = upstream;
    patches = [ ./browser.patch ];
    patchFlags = [
      "-p3"
      "--fuzz=0"
    ];
  };
  desktopOperations = pkgs.runCommand "virland-desktop-operations" { } ''
    install -Dm644 ${patched}/browser/desktop.js "$out/desktop.mjs"
  '';

  libnut = pkgs.callPackage ./libnut.nix { };
  browser-mcp = pkgs.buildNpmPackage {
    pname = "browser-mcp";
    version = "2.0.0";
    src = "${patched}/browser";
    npmDeps = pkgs.importNpmLock { npmRoot = "${upstream}/browser"; };
    npmConfigHook = pkgs.importNpmLock.npmConfigHook;
    dontNpmBuild = true;
    # puppeteer-core never downloads a browser; skip any install hooks.
    npmFlags = [ "--ignore-scripts" ];
    nativeBuildInputs = [
      pkgs.makeWrapper
      pkgs.patchelf
    ];
    # nut.js (the desktop_execute tool) drives X through libnut, a
    # native addon linked against X11 and Xtst. Build it from the
    # locked npm package's source revision on ARM64. Drop the unused
    # native addons and clipboardy's bundled xsel binaries.
    postInstall = ''
      app=$out/lib/node_modules/browser-mcp
      install -m 644 ${./wayland-desktop.mjs} "$app/wayland-desktop.mjs"
      modules=$app/node_modules
      rm -rf "$modules"/@nut-tree-fork/libnut-{darwin,win32}/build "$modules"/clipboardy/fallbacks
      ${pkgs.lib.optionalString pkgs.stdenv.hostPlatform.isAarch64 ''
        install -m 755 ${libnut}/libnut.node "$modules"/@nut-tree-fork/libnut-linux/build/Release/libnut.node
      ''}
      patchelf --set-rpath ${
        pkgs.lib.makeLibraryPath [
          pkgs.libx11
          pkgs.libxtst
          pkgs.stdenv.cc.cc.lib
        ]
      } "$modules"/@nut-tree-fork/libnut-linux/build/Release/libnut.node
    '';
    postFixup = ''
      wrapProgram "$out/bin/browser-mcp" --prefix PATH : ${pkgs.nodejs_22}/bin
    '';
  };

  # Built from its own package expression and Cargo.lock.
  mcp-exec-pkg = pkgs.callPackage "${mcp-exec}/nix/package.nix" { };
  exec-server = pkgs.writeShellScriptBin "computer-use-exec" ''
    exec ${pkgs.bash}/bin/bash ${patched}/browser/exec-server.sh
  '';

  # Only the Xvnc server out of TigerVNC: the package also carries the
  # viewer and its toolkit, which the image has no use for.
  xvnc = pkgs.runCommand "xvnc-${pkgs.tigervnc.version}" { } ''
    mkdir -p $out/bin
    cp ${pkgs.tigervnc}/bin/Xvnc $out/bin/Xvnc
  '';

  # The XFCE desktop (docs/desktop.md). There is no xfce4-session: the
  # entrypoint starts the window manager, panel, desktop and settings
  # daemon itself, so nothing can log out, lock the screen or restore
  # a saved session. Each program is nixpkgs' wrapped one, which
  # brings its own GSettings schemas, pixbuf loaders and GIO modules.
  #
  # Two rebuilds keep large, unused dependencies out of the image:
  # the terminal's vte without libsystemd (62 MB), and the settings
  # daemon without colord and xapp (282 MB: scanner and printer
  # libraries, and parts of MATE).
  xfce4-terminal = pkgs.xfce4-terminal.override {
    vte = pkgs.vte.override { systemdSupport = false; };
  };
  xfce4-settings = pkgs.xfce4-settings.override {
    withColord = false;
    xapp = null;
  };

  # `chromium`, for everything in a session that wants the browser:
  # browser/session-chromium.sh starts the session's one Chromium
  # when it is not running, and otherwise opens a window in it.
  session-chromium = pkgs.writeShellScriptBin "chromium" ''
    export CHROMIUM_BIN=${pkgs.chromium}/bin/chromium
    exec ${pkgs.bash}/bin/bash ${patched}/browser/session-chromium.sh "$@"
  '';

  # What the desktop looks up by name: programs, their menu entries
  # and icons, D-Bus services (xfconfd, Thunar), the MIME database,
  # Xfce's default settings. One tree, like a system profile, behind
  # XDG_DATA_DIRS and XDG_CONFIG_DIRS; ./desktop goes in front of it.
  desktop = pkgs.buildEnv {
    name = "xfce-desktop";
    paths = [
      pkgs.xfwm4
      pkgs.xfce4-panel
      pkgs.xfdesktop
      xfce4-settings
      pkgs.xfconf
      pkgs.thunar
      xfce4-terminal
      pkgs.mousepad
      pkgs.ristretto
      pkgs.xfce4-appfinder
      pkgs.xfce4-exo
      pkgs.garcon
      pkgs.libxfce4ui
      pkgs.adwaita-icon-theme
      pkgs.hicolor-icon-theme
      pkgs.shared-mime-info
      # Chromium's icon, for the launcher in ./desktop (its own menu
      # entry would start a browser outside the session's profile).
      (pkgs.runCommand "chromium-icons" { } ''
        mkdir -p $out/share
        ln -s ${pkgs.chromium}/share/icons $out/share/icons
      '')
    ];
    pathsToLink = [
      "/bin"
      "/etc/xdg"
      "/share"
    ];
    ignoreCollisions = true;
    # The caches the packages bring describe one package each.
    postBuild = ''
      if [ -d $out/share/applications ] && [ ! -L $out/share/applications ]; then
        rm -f $out/share/applications/mimeinfo.cache
        ${pkgs.desktop-file-utils}/bin/update-desktop-database $out/share/applications
      fi
      if [ -d $out/share/icons/hicolor ] && [ ! -L $out/share/icons/hicolor ]; then
        rm -f $out/share/icons/hicolor/icon-theme.cache
        ${pkgs.gtk3.out}/bin/gtk-update-icon-cache -f -t $out/share/icons/hicolor
      fi
    '';
  };

  # What a terminal on the desktop has to work with. Python and Node
  # are the ones websockify and the MCP server already run on.
  shell-tools = [
    pkgs.bashInteractive
    pkgs.coreutils
    pkgs.findutils
    pkgs.gnugrep
    pkgs.gnused
    pkgs.gawk
    pkgs.diffutils
    pkgs.less
    pkgs.which
    pkgs.file
    pkgs.tree
    pkgs.procps
    pkgs.ncurses
    pkgs.gnutar
    pkgs.gzip
    pkgs.bzip2
    pkgs.xz
    pkgs.zip
    pkgs.unzip
    pkgs.curl
    pkgs.wget
    pkgs.gitMinimal
    pkgs.openssh
    pkgs.nano
    pkgs.jq
    pkgs.ripgrep
    pkgs.python3
    pkgs.nodejs_22
  ];

  # The image's fonts, and which of them the generic names mean.
  # Without the aliases "sans-serif" and "monospace" resolve to
  # whatever comes first, a serif: in the desktop's menus, in a
  # terminal (whose cells are then a letter and a half wide), and in
  # web pages that ask for a generic family.
  fonts-conf = pkgs.writeText "fonts.conf" ''
    <?xml version="1.0"?>
    <!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
    <fontconfig>
      <include>${
        pkgs.makeFontsConf {
          fontDirectories = [
            pkgs.dejavu_fonts
            pkgs.noto-fonts
            pkgs.noto-fonts-color-emoji
          ];
        }
      }</include>
      ${pkgs.lib.concatMapStrings
        (
          { generic, font }:
          ''
            <alias binding="same"><family>${generic}</family><prefer><family>${font}</family></prefer></alias>
          ''
        )
        [
          {
            generic = "sans-serif";
            font = "DejaVu Sans";
          }
          {
            generic = "sans";
            font = "DejaVu Sans";
          }
          {
            generic = "system-ui";
            font = "DejaVu Sans";
          }
          {
            generic = "serif";
            font = "DejaVu Serif";
          }
          {
            generic = "monospace";
            font = "DejaVu Sans Mono";
          }
          {
            generic = "mono";
            font = "DejaVu Sans Mono";
          }
        ]
      }
    </fontconfig>
  '';

  runtime = pkgs.writeShellApplication {
    name = "browser-entrypoint";
    runtimeInputs = [
      # First: `chromium` is the session's browser.
      session-chromium
      browser-mcp
      gateway
      exec-server
      pkgs.caddy
      pkgs.dbus
      desktop
      # exec-server.sh: mcp-exec, and find to prune its old logs.
      mcp-exec-pkg
      pkgs.python3Packages.websockify
      pkgs.xdpyinfo
      # The clipboard operations of desktop_execute (nut.js runs it).
      pkgs.xsel
      # nut.js uses getconf to detect 64-bit ARM.
      (pkgs.lib.getBin pkgs.glibc)
      # Windows and the screen from a script or a terminal; the
      # entrypoint maximises Chromium with wmctrl.
      pkgs.wmctrl
      pkgs.xdotool
      pkgs.xev
      pkgs.xprop
      pkgs.xrandr
      pkgs.xset
      pkgs.xwininfo
      xvnc
    ]
    ++ shell-tools;
    text = ''
      export NOVNC_WEB=${pkgs.novnc}/share/webapps/novnc
      export CADDYFILE=${upstream}/browser/Caddyfile
      export DBUS_SESSION_CONF=${pkgs.dbus}/share/dbus-1/session.conf
      export XDG_CONFIG_DIRS=${upstream}/desktop/xdg:${desktop}/etc/xdg
      export XDG_DATA_DIRS=${upstream}/desktop/share:${desktop}/share
      export DESKTOP_BASHRC=${upstream}/desktop/bashrc
      export SHELL=${pkgs.bashInteractive}/bin/bash
      export TZDIR=${pkgs.tzdata}/share/zoneinfo
      export SSL_CERT_FILE=${pkgs.cacert}/etc/ssl/certs/ca-bundle.crt
      export FONTCONFIG_FILE=${fonts-conf}
      exec ${pkgs.bash}/bin/bash ${patched}/browser/entrypoint.sh "$@"
    '';
  };
in
{
  inherit desktopOperations runtime;
}
