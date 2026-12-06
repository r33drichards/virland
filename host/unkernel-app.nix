{
  lib,
  stdenv,
  swift,
  apple-sdk,
}:

stdenv.mkDerivation {
  pname = "virland-unkernel-host";
  version = "0.1.0";

  src = lib.fileset.toSource {
    root = ./Sources;
    fileset = lib.fileset.unions [
      ./Sources/UnkernelHost
      ./Sources/VgpuHost/CompositorWindow.swift
      ./Sources/VgpuHost/KeyMap.swift
    ];
  };
  nativeBuildInputs = [ swift ];
  buildInputs = [ apple-sdk ];

  buildPhase = ''
    runHook preBuild
    swiftc -O UnkernelHost/main.swift VgpuHost/CompositorWindow.swift VgpuHost/KeyMap.swift \
      -o virland-unkernel-host
    runHook postBuild
  '';

  installPhase = ''
    runHook preInstall
    contents="$out/Applications/Virland Unkernel.app/Contents"
    install -Dm755 virland-unkernel-host "$contents/MacOS/virland-unkernel-host"
    install -Dm644 UnkernelHost/Info.plist "$contents/Info.plist"
    runHook postInstall
  '';

  meta.platforms = [ "aarch64-darwin" ];
}
