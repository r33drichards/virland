{ closureInfo, e2fsprogs, fetchurl, gnutar, guest, runCommand }:

let
  inherit (guest.config.system.build) toplevel;
  closure = closureInfo { rootPaths = [ toplevel ]; };
  relay = fetchurl {
    url = "https://github.com/pithings/wland/releases/download/v0.1.0-261125-0023837/wlandr-link-linux-arm64.tar.gz";
    hash = "sha256-E1tMxpmWqe5EPO2otxIsLZ7ekQHvOMjbYalHdWNrqt0=";
  };
in runCommand "computer-use-nixos-unkernel" {
  nativeBuildInputs = [ e2fsprogs gnutar ];
} ''
  set -o pipefail
  mkdir -p "$out" root/{bin,data,dev,etc,nix/store,proc,root,run,sys,tmp,usr/lib/kw,usr/local/sbin}
  ln -s ${guest.pkgs.bash}/bin/bash root/bin/sh
  ln -s ${toplevel}/etc/os-release root/etc/os-release
  printf '%s\n' 'root:x:0:0:root:/root:/bin/sh' > root/etc/passwd
  printf '%s\n' 'root:x:0:' > root/etc/group
  printf '%s\n' computer-use > root/etc/hostname
  printf '%s\n' nixoscomputeruse > root/usr/lib/kw-distro
  basename "$out" > root/usr/lib/kw-image

  cat > root/usr/local/sbin/kw-init <<'INIT'
  #!/run/kw-lower/bin/busybox sh
  /usr/lib/kw/rc
  /usr/lib/kw/net background
  export container=unkernel
  exec ${toplevel}/init
  INIT
  chmod 755 root/usr/local/sbin/kw-init
  tar -xzf ${relay} -C root/usr/lib/kw wlandr
  chmod 755 root/usr/lib/kw/wlandr

  sed 's|^/||' ${closure}/store-paths > store-paths
  size=$(cat ${closure}/total-nar-size)
  # Leave room for block rounding and ext4 metadata beyond the NAR size.
  size_mib=$(((size + 1048575) / 1048576))
  truncate -s "$((size_mib + size_mib / 4 + 512))M" "$out/computer-use.ext4"
  tar --numeric-owner --owner=0 --group=0 \
    --transform 'flags=rSh;s|~nix~case~hack~[[:digit:]]\+||g' \
    -cf - -C root . -C / -T "$PWD/store-paths" |
    mke2fs -q -F -L kwroot -t ext4 -m 0 -E root_owner=0:0 -d - "$out/computer-use.ext4"
''
