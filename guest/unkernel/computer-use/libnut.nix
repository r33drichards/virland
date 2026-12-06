{
  stdenv,
  lib,
  fetchFromGitHub,
  fetchzip,
  cmake,
  nodejs_22,
  libx11,
  libxi,
  libxtst,
}:

let
  nodeAddonApi = fetchzip {
    url = "https://registry.npmjs.org/node-addon-api/-/node-addon-api-7.1.0.tgz";
    hash = "sha256-CkULElzMFtwRTAa/0EHJWxmzfs96lid3BK5BXPXi0s0=";
  };
in
stdenv.mkDerivation {
  pname = "libnut";
  version = "2.7.5";

  # The source revision recorded by the locked @nut-tree-fork/libnut-linux package.
  src = fetchFromGitHub {
    owner = "ZachJW34";
    repo = "libnut-core";
    rev = "dd54b1b700b5749b03604b6635c0ccd59b215b9d";
    hash = "sha256-IFJ4MclQnRqNMGvwtNbjT3+WfnDHxYamAB1HXY5YU6w=";
  };

  nativeBuildInputs = [ cmake ];
  buildInputs = [
    libx11
    libxi
    libxtst
  ];
  cmakeFlags = [ "-DCMAKE_JS_INC=${lib.getDev nodejs_22}/include/node" ];

  preConfigure = ''
    mkdir -p node_modules
    ln -s ${nodeAddonApi} node_modules/node-addon-api
  '';

  installPhase = ''
    runHook preInstall
    install -Dm755 libnut.node "$out/libnut.node"
    runHook postInstall
  '';
}
