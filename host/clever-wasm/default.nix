{
  lib,
  stdenv,
  stdenvNoCC,
  fetchurl,
  fetchFromGitHub,
  autoPatchelfHook,
  clangStdenv,
}:

let
  inherit (stdenv.hostPlatform) system isDarwin isLinux;
  releases = {
    aarch64-darwin = {
      platform = "darwin-arm64";
      flags = "-mcpu=apple-m1";
      hash = "sha256-ddHEPyR1yqBH3xH9UIheK/Us3JT5YNKja0GCT4iuP+Q=";
    };
    aarch64-linux = {
      platform = "linux-arm64";
      flags = "-march=armv8-a";
      hash = "sha256-0asoDKRI2mRji2uDtOKcBPoFpCHfzZAxI7nqkZQ2yvk=";
    };
    x86_64-linux = {
      platform = "linux-x86_64";
      flags = "-march=x86-64";
      hash = "sha256-d8iA9ZvgVFJKoNUNy38JOLKOwzMpTMUFBFfw9U2y9Kw=";
    };
  };
  release = releases.${system};
  compiler = stdenvNoCC.mkDerivation rec {
    pname = "cleverlang";
    version = "0.3.3";
    src = fetchurl {
      url = "https://github.com/cleverlang/cleverlang/releases/download/v${version}/clever-${version}-${release.platform}.tar.gz";
      inherit (release) hash;
    };
    nativeBuildInputs = lib.optionals isLinux [ autoPatchelfHook ];
    # The Darwin archive includes Linux cross-linker objects, which the
    # Darwin fixup hooks would attempt to patch as host binaries.
    dontFixup = isDarwin;
    dontStrip = true;
    env = lib.optionalAttrs isDarwin { TAR_OPTIONS = "--warning=no-unknown-keyword"; };
    installPhase = ''
      mkdir -p "$out"
      cp -R bin lib LICENSE NOTICE "$out/"
    '';
  };
  src = fetchFromGitHub {
    owner = "cleverlang";
    repo = "clever-wasm";
    rev = "48d35bccab4c5b5ccc06940992c483f0c602ae6d"; # v0.1.1
    hash = "sha256-+QGn2hv29A5glPsDs05PyYKJ2GvToGT+8rCqR+ZJbNI=";
  };
  # Keep the compiler and generated sources out of the installed runtime.
  build = {
    inherit src;
    version = "0.1.1";
    env.CPU_FLAGS = release.flags;
    dontConfigure = true;
  };
  # The generated JIT takes most of the build time. Reuse its objects when
  # iterating on the Virland device bridge, as supported by build_unkernel.sh.
  jit = clangStdenv.mkDerivation (
    build
    // {
      pname = "clever-wasm-jit";
      buildPhase = ''
        export CLEVER_BIN=${compiler}/bin/clever
        bash tools/build_unkernel.sh
      '';
      installPhase = ''
        mkdir -p "$out"
        cp -pr out/jit*/ "$out/"
      '';
      dontStrip = true;
    }
  );
in
clangStdenv.mkDerivation (
  build
  // {
    pname = "virland-clever-wasm";
    patches = [ ./unkernel.patch ];
    postPatch = ''
      mv jit/unkernel_host.c jit/unkernel_driver.c
      cp ${./runner.c} jit/unkernel_host.c
    '';
    buildPhase = ''
      cp -pr ${jit} out
      chmod -R u+w out
      bash tools/build_unkernel.sh
    '';
    installPhase = ''
      install -Dm755 out/unkernel_host "$out/bin/virland-clever-wasm"
      install -Dm644 LICENSE "$out/share/licenses/clever-wasm/LICENSE"
    '';
    meta = {
      description = "Experimental clever-wasm Unkernel host for Virland";
      homepage = "https://github.com/cleverlang/clever-wasm";
      license = with lib.licenses; [
        asl20
        llvm-exception
      ];
      platforms = builtins.attrNames releases;
    };
  }
)
