{
  lib,
  makeRustPlatform,
  rust-bin,
  cmake,
  perl,
  src,
}:
let
  # The fork uses library APIs newer than the compiler in our nixpkgs pin.
  # Match its toolchain without changing the rest of the guest's packages.
  version = (builtins.fromTOML (builtins.readFile (src + "/rust-toolchain.toml"))).toolchain.channel;
  toolchain = rust-bin.stable.${version}.minimal;
  rustPlatform = makeRustPlatform { cargo = toolchain; rustc = toolchain; };
in
rustPlatform.buildRustPackage {
  pname = "virland-agentgateway";
  version = "0-unstable-${builtins.substring 0 12 src.rev}";
  inherit src;
  passthru.rustToolchain = toolchain;

  cargoLock = {
    lockFile = src + "/Cargo.lock";
    outputHashes = {
      "async-openai-0.43.0" = "sha256-Veqhxufaj3Jyx4BxnqNaUy0l08pvF6gfXXlb6ftC+/c=";
      "google-cloud-auth-1.20.0" = "sha256-s/YI7L67oqh2z1c7Cj2UPNAEchbIAKQiaYTHiWojKHU=";
      "http-serde-2.1.1" = "sha256-Ez8GFqETQC7+CsyVLfokz5w5yNGekWc3l+4snWTKH4E=";
      "schemars-1.2.1" = "sha256-BAAAPT3KkDFQlxwxrmBEW7Ew53/5p8bLkseaiGALPSk=";
      "wiremock-0.6.5" = "sha256-SI0B6QLhZ56TiXleATQY2WZuR6rgsRRb1kOXXh3tBTQ=";
      "yaml-serde-edit-0.1.1" = "sha256-GyEOvU31mJcNzrnN3THgw4xg2/OWRhyJUZkvEtuzsQ4=";
    };
  };

  nativeBuildInputs = [ cmake perl ];
  postPatch = ''
    patchShebangs tools/report_build_info.sh
  '';
  cargoBuildFlags = [ "-p" "agentgateway-app" ];
  env = {
    CARGO_PROFILE_RELEASE_LTO = "false";
    CARGO_PROFILE_RELEASE_CODEGEN_UNITS = "16";
    CARGO_PROFILE_RELEASE_OPT_LEVEL = "1";
    VERSION = src.rev;
    GIT_REVISION = src.rev;
  };
  # The full workspace suite needs external servers. Exercise the installed
  # binary here and the stdio integration in Virland's release test.
  doCheck = false;
  doInstallCheck = true;
  installCheckPhase = ''
    "$out/bin/agentgateway" --version
  '';
  postInstall = ''
    install -Dm644 LICENSE "$out/share/licenses/agentgateway/LICENSE"
  '';
  meta.license = lib.licenses.asl20;
}
