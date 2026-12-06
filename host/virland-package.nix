{
  lib,
  buildNpmPackage,
  importNpmLock,
  makeBinaryWrapper,
  nodejs_24,
  unkernelHost,
  guestImage,
}:

let
  runtime = ../guest/unkernel;
in
buildNpmPackage {
  pname = "virland";
  version = "0.1.0";

  src = lib.fileset.toSource {
    root = runtime;
    fileset = lib.fileset.unions [
      (runtime + "/cli.mjs")
      (runtime + "/control.mjs")
      (runtime + "/guest.mjs")
      (runtime + "/options.mjs")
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
    makeBinaryWrapper ${lib.getExe nodejs_24} "$out/bin/virland" \
      --add-flags "$runtime/cli.mjs" \
      --set VIRLAND_APP "${unkernelHost}/Applications/Virland Unkernel.app" \
      --set VIRLAND_GUEST_IMAGE "${guestImage}/computer-use.ext4"
    runHook postInstall
  '';

  meta = {
    description = "Manage Unkernel guests and their native macOS windows";
    mainProgram = "virland";
    platforms = [ "aarch64-darwin" ];
  };
}
