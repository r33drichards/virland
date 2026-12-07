{ lib, pkgs, ... }:

let
  darwin = import ./vendor/darwin/shell.nix;
  defaultZshrc = pkgs.writeText "virland-default-zshrc" ''
    # System Zsh settings are in /etc/zshrc. Put local additions here.
    export PATH="$HOME/.local/bin:$PATH"
  '';
in
{
  users.users.computer-use = {
    createHome = true;
    shell = pkgs.zsh;
  };

  environment.systemPackages = [ pkgs.git ] ++ lib.optional darwin.programs.atuin.enable pkgs.atuin;
  programs.zsh = {
    inherit (darwin.programs.zsh) enable enableCompletion;
    ohMyZsh = darwin.programs.zsh.oh-my-zsh;
    # Atuin initializes its config in the guest user's home directory.
    interactiveShellInit = lib.mkAfter (
      lib.optionalString darwin.programs.atuin.enable ''
        if [[ $options[zle] = on ]]; then
          eval "$(${lib.getExe pkgs.atuin} init zsh)"
        fi
      ''
    );
  };

  systemd.services.virland-shell-profile = {
    description = "Initialize the guest's local Zsh configuration";
    requiredBy = [ "computer-use-desktop.service" ];
    before = [ "computer-use-desktop.service" ];
    path = [ pkgs.coreutils ];
    serviceConfig = {
      Type = "oneshot";
      RemainAfterExit = true;
      User = "computer-use";
      UMask = "0077";
    };
    script = ''
      # Discard stale generated links from guests that booted the Home Manager preview.
      for name in .zshenv .zprofile .zshrc; do
        target="$HOME/$name"
        if [[ -L "$target" && ! -e "$target" && "$(readlink "$target")" == /nix/store/*-home-manager-files/"$name" ]]; then
          rm -- "$target"
        fi
      done
      if [[ ! -e "$HOME/.zshrc" && ! -L "$HOME/.zshrc" ]]; then
        set -o noclobber
        cat ${defaultZshrc} > "$HOME/.zshrc"
      fi
    '';
  };
}
