{ closureInfo, erofs-utils, fetchurl, gnutar, guest, nodejs_24, runCommand }:

let
  inherit (guest.config.system.build) toplevel;
  closure = closureInfo { rootPaths = [ toplevel ]; };
  npmLock = builtins.fromJSON (builtins.readFile ../package-lock.json);
  sdk = npmLock.packages."node_modules/unkernel";
  kernelPackage = fetchurl { url = sdk.resolved; hash = sdk.integrity; };
  # The link-only release omits the session compositor. Use the relay
  # shipped with the host's pinned wland so both ends speak the same protocol.
  wland = npmLock.packages."node_modules/wland";
  relayPackage = fetchurl { url = wland.resolved; hash = wland.integrity; };
in runCommand "computer-use-nixos-wasm" {
  __structuredAttrs = true;
  # All store references in the image resolve inside the guest filesystem.
  unsafeDiscardReferences.out = true;
  nativeBuildInputs = [ erofs-utils gnutar nodejs_24 ];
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
  tar -xOf ${relayPackage} package/dist/wlandr-linux-arm64.br |
    node -e 'process.stdin.pipe(require("node:zlib").createBrotliDecompress()).pipe(process.stdout)' > root/usr/lib/kw/wlandr
  chmod 755 root/usr/lib/kw/wlandr

  tar -xOf ${kernelPackage} package/dist/unkernel.wasm > kernel.wasm
  image="$out/computer-use.wasm"
  offset=$(node ${../image.mjs} offset kernel.wasm)
  # Restore case-sensitive store names before compression. Build the entire
  # filesystem once at offset zero, without incremental tar updates.
  sed 's|^/||' ${closure}/store-paths > store-paths
  tar --transform 'flags=rSh;s|~nix~case~hack~[[:digit:]]\+||g' \
    -cf - -C / -T "$PWD/store-paths" | tar -xpf - -C root
  # Unkernel requires Zstandard for flat memory mappings.
  mkfs.erofs --quiet --all-root --workers=2 -b4096 -zzstd -C 65536 \
    -L kwroot -T 0 -U clear root.erofs root
  chmod -R u+w root
  rm -rf root
  truncate -s "$offset" "$image"
  cat root.erofs >> "$image"
  node ${../image.mjs} finish kernel.wasm "$image"
  # Read and decompress every file from the exact bytes shipped to users.
  fsck.erofs --offset="$offset" --extract "$image"
''
