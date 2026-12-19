{
  lib,
  stdenv,
  buildNpmPackage,
  importNpmLock,
  makeBinaryWrapper,
  nodejs_24,
  coreutils,
  bash,
  crane,
  gnutar,
  util-linux,
  unkernelHost ? null,
  cleverHost ? null,
  guestImage ? null,
  desktopOperations,
  agentgateway,
}:

let
  runtime = ../guest/unkernel;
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
  version = "0.3.0";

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
      (runtime + "/web-stream.mjs")
      (runtime + "/public")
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
    cp -R *.mjs node_modules public "$runtime/"
    ${lib.optionalString (cleverHost != null) ''
      ln -s ${cleverHost}/bin/virland-clever-wasm "$out/lib/virland-clever-wasm"
    ''}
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
