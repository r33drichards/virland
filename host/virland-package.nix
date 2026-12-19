{
  lib,
  stdenv,
  buildNpmPackage,
  importNpmLock,
  makeBinaryWrapper,
  fetchurl,
  linkFarm,
  python3,
  runCommand,
  nodejs_24,
  coreutils,
  bash,
  crane,
  gnutar,
  util-linux,
  unkernelHost ? null,
  cleverHost,
  guestImage ? null,
  desktopOperations,
  agentgateway,
}:

let
  runtime = ../guest/unkernel;
  # Keep foreign ELF files in a separate output so host fixups never
  # rewrite the guest loader, its libraries or the upstream executables.
  streaming = runtime + "/moonlight";
  sources = builtins.fromJSON (builtins.readFile (streaming + "/sources.json"));
  downloads = linkFarm "moonlight-downloads" (lib.mapAttrsToList (name: item: {
    inherit name;
    path = fetchurl {
      name = "virland-${name}";
      inherit (item) sha256;
      urls = [ item.url ] ++ lib.optional (item ? snapshot)
        "https://snapshot.debian.org/file/${item.snapshot}";
    };
  }) sources);
  moonlight = runCommand "virland-moonlight" { } ''
    ${python3}/bin/python3 ${streaming}/build.py --inputs ${downloads} --out "$out"
  '';
  hostArgs =
    if stdenv.hostPlatform.isLinux then
      [ "--set" "VIRLAND_INSTALLED" "1" "--prefix" "PATH" ":" (lib.makeBinPath [ coreutils util-linux ]) ]
    else
      [
        "--set"
        "VIRLAND_APP"
        "${unkernelHost}/Applications/Virland Unkernel.app"
        "--set"
        "VIRLAND_GUEST_IMAGE"
        "${guestImage}/computer-use.wasm"
      ];
in
buildNpmPackage {
  pname = "virland";
  version = "0.4.0";

  src = lib.fileset.toSource {
    root = runtime;
    fileset = lib.fileset.unions [
      (runtime + "/cli.mjs")
      (runtime + "/clever.mjs")
      (runtime + "/idl.mjs")
      (runtime + "/servers.mjs")
      (runtime + "/gateway.mjs")
      (runtime + "/resources.mjs")
      (runtime + "/control.mjs")
      (runtime + "/desktop.mjs")
      (runtime + "/hibernate.mjs")
      (runtime + "/supervisor.mjs")
      (runtime + "/guest.mjs")
      (runtime + "/host.mjs")
      (runtime + "/image.mjs")
      (runtime + "/options.mjs")
      (runtime + "/registry.mjs")
      (runtime + "/web-server.mjs")
      (runtime + "/moonlight.mjs")
      (runtime + "/package.json")
      (runtime + "/package-lock.json")
    ];
  };
  nodejs = nodejs_24;
  npmDeps = importNpmLock { npmRoot = runtime; };
  npmConfigHook = importNpmLock.npmConfigHook;
  npmFlags = [ "--ignore-scripts" ];
  dontNpmBuild = true;
  nativeBuildInputs = [ makeBinaryWrapper ];

  installPhase = ''
    runHook preInstall
    runtime="$out/lib/virland"
    mkdir -p "$runtime" "$out/bin"
    cp -R *.mjs node_modules "$runtime/"
    ln -s ${moonlight} "$runtime/node_modules/.virland-moonlight"
    ln -s ${cleverHost}/bin/virland-clever-wasm "$out/lib/virland-clever-wasm"
    ln -s ${agentgateway}/bin/agentgateway "$out/lib/agentgateway"
    ln -s ${desktopOperations}/desktop.mjs "$runtime/node_modules/.virland-desktop.mjs"
    makeBinaryWrapper ${lib.getExe nodejs_24} "$out/bin/virland" \
      --prefix PATH : ${lib.makeBinPath [ bash crane gnutar ]} \
      --add-flags "$runtime/cli.mjs" ${lib.escapeShellArgs hostArgs}
    runHook postInstall
  '';

  meta = {
    description = "Manage Unkernel guests on Linux and macOS";
    mainProgram = "virland";
    platforms = [ "aarch64-darwin" "x86_64-linux" "aarch64-linux" ];
  };
}
