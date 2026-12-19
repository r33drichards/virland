# Virland desktop streaming components

These programs run as separate, unmodified executables in the ARM64 guest.
The browser loads Moonlight Web's release assets. Virland supplies the
empty URL prefix in config.js. The corresponding upstream source trees,
build instructions and licenses are available at these revisions.

* [Sunshine v2026.914.233613](https://github.com/SunshineStream/Sunshine/tree/v2026.914.233613)
* [Moonlight Web v3.1.0](https://github.com/MrCreativ3001/moonlight-web-stream/tree/v3.1.0)

The adjacent sources.json lists the exact release and Debian trixie
packages, download locations, SHA-256 hashes and selected libraries.
Debian publishes the corresponding source archives and .dsc files in
each package's pool directory and at [Debian Snapshot](https://snapshot.debian.org/).
The Debian package copyright files are named after the binary packages.
gcc-14-base covers libatomic1, libgcc-s1, libgomp1 and libstdc++6.
