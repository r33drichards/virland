#!/bin/bash
# Build the patched QEMU that vgpu-wayland's virgl GL path needs
# (virtio-gpu-gl "iosurface-export", see patches/ and docs/virgl_gl_path.md).
#
#   qemu/build.sh            fetch, patch, configure (once), build
#   qemu/build.sh clean      remove qemu/build/
#
# Minimal build: only qemu-system-aarch64, linked against the libraries
# bundled in the installed UTM.app (virglrenderer, epoxy + ANGLE, spice-server,
# glib, pixman, slirp), so nothing of UTM's dependency tree is rebuilt.
#
#  1. reads the installed UTM version and fetches that tag's patches/sources
#     and QEMU patch from github.com/utmapp/UTM;
#  2. extracts UTM's QEMU tarball, applies UTM's patch, then patches/*.patch;
#  3. collects headers UTM.app does not ship (pinned to what that UTM builds
#     from) and pkg-config files pointing at UTM.app's frameworks;
#  4. builds qemu-system-aarch64 and the host test client vgx-client, and
#     signs QEMU with the hypervisor entitlement.
#
# Output: qemu/build/out/qemu-system-aarch64 (run it with qemu/run-vm.sh).
#
# Env: UTM_APP     (default /Applications/UTM.app)
#      UTM_TAG     UTM git tag to take sources from (default v<installed version>);
#                  must match the installed UTM.app, whose libraries we link
#      PYTHON      python >= 3.9 for QEMU's configure (default Homebrew python3.13)
# Needs: Xcode command line tools, Homebrew glib, pixman, libslirp, pkgconf,
#        ninja and uv (meson for libepoxy's generated headers).
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
W="$HERE/build"
DL="$W/downloads"     # cached downloads, checked against pinned hashes
SRC="$W/qemu-src"     # UTM's QEMU + UTM's patch + ours
DEPS="$W/deps"        # headers, pkg-config files, links into UTM.app
OUT="$W/out"          # meson build directory

if [ "${1:-}" = clean ]; then
    rm -rf "$W"
    exit 0
fi

UTM_APP="${UTM_APP:-/Applications/UTM.app}"
FW="$UTM_APP/Contents/Frameworks"
die() { echo "build.sh: $*" >&2; exit 1; }
log() { echo "==> $*"; }

# ---------------------------------------------------------------- prerequisites
[ -d "$FW" ] || die "UTM.app not found at $UTM_APP (set UTM_APP)"
command -v brew >/dev/null || die "Homebrew is required"
HB="$(brew --prefix)"
PYTHON="${PYTHON:-$HB/bin/python3.13}"
for t in clang ninja uvx "$HB/bin/pkg-config" "$PYTHON"; do
    command -v "$t" >/dev/null || die "missing $t (brew install ninja uv pkgconf python@3.13)"
done
for h in glib-2.0/glib.h pixman-1/pixman.h slirp/libslirp.h; do
    [ -f "$HB/include/$h" ] || die "missing $HB/include/$h (brew install glib pixman libslirp)"
done

UTM_VERSION="$(plutil -extract CFBundleShortVersionString raw "$UTM_APP/Contents/Info.plist")"
UTM_TAG="${UTM_TAG:-v$UTM_VERSION}"

# UTM releases these patches were tested with: sha256 of the tag's QEMU patch.
# Another tag still builds if the patches apply, with a warning.
case "$UTM_TAG" in
v5.0.8) UTM_PATCH_SHA=46c457b8865833f56ffe3ebcf525a6820e32b594c6859d97207b230a4d08424f ;;
*)      UTM_PATCH_SHA=
        echo "warning: UTM $UTM_TAG is untested with these patches (tested: v5.0.8)" >&2 ;;
esac
# hashes of other downloads, by URL basename (unlisted ones are not checked)
known_sha() {
    case "$1" in
    qemu-10.0.12-utm.tar.xz)   echo 7c9605290b34152debb842e965a55d2e4fbba4793e536ab677b4027e5dc0ba1a ;;
    spice-0.14.3.tar.bz2)      echo 551d4be4a07667cf0543f3c895beb6da8a93ef5a9829f2ae47817be5e616a114 ;;
    spice-protocol-0.14.4.tar.xz) echo 04ffba610d9fd441cfc47dfaa135d70096e60b1046d2119d8db2f8ea0d17d912 ;;
    esac
}
# headers not in UTM's sources: pinned commits
KHRONOS_EGL_COMMIT=aa39a34729e6d20b0b982e279c351976a5c91075
KHRONOS_GL_COMMIT=6af574a14089ccfee87efe230ebcdd8742859813
ANGLE_COMMIT=63ca6dbc76b6aa53f74bec8d8b522dcdc966f7c8

mkdir -p "$DL"

# fetch URL [NAME [SHA256]]: download into $DL once, verify, print the path
fetch() {
    local url=$1 name=${2:-$(basename "$1")} sha=${3:-}
    local f="$DL/$name"
    [ -n "$sha" ] || sha=$(known_sha "$name")
    if [ ! -s "$f" ]; then
        curl -fsSL --retry 3 -o "$f.part" "$url" || die "download failed: $url"
        mv "$f.part" "$f"
    fi
    if [ -n "$sha" ] && [ "$(shasum -a 256 "$f" | cut -d' ' -f1)" != "$sha" ]; then
        rm -f "$f"
        die "sha256 mismatch for $url"
    fi
    echo "$f"
}

# --------------------------------------------------------- UTM's QEMU sources
UTM_RAW="https://raw.githubusercontent.com/utmapp/UTM/$UTM_TAG"
SOURCES=$(fetch "$UTM_RAW/patches/sources" "utm-$UTM_TAG-sources")
# read KEY="value" without sourcing the file
src_var() {
    local v
    v=$(sed -n "s/^$1=\"\(.*\)\"\$/\1/p" "$SOURCES")
    [ -n "$v" ] || die "$1 not found in UTM $UTM_TAG patches/sources"
    echo "$v"
}
QEMU_SRC=$(src_var QEMU_SRC)
QEMU_NAME=$(basename "$QEMU_SRC" .tar.xz)                       # qemu-10.0.12-utm
VIRGL_COMMIT=$(src_var VIRGLRENDERER_COMMIT)
EPOXY_COMMIT=$(src_var EPOXY_COMMIT)
SPICE_SERVER_SRC=$(src_var SPICE_SERVER_SRC)
SPICE_PROTOCOL_SRC=$(src_var SPICE_PROTOCOL_SRC)
GLIB_VERSION=$(basename "$(src_var GLIB_SRC)" .tar.xz); GLIB_VERSION=${GLIB_VERSION#glib-}
PIXMAN_VERSION=$(basename "$(src_var PIXMAN_SRC)" .tar.gz); PIXMAN_VERSION=${PIXMAN_VERSION#pixman-}

QEMU_TARBALL=$(fetch "$QEMU_SRC")
UTM_PATCH=$(fetch "$UTM_RAW/patches/$QEMU_NAME.patch" "utm-$UTM_TAG-$QEMU_NAME.patch" "$UTM_PATCH_SHA")

# Re-extract whenever the tarball, UTM's patch or ours change.
STAMP=$( { echo "$UTM_TAG"; shasum -a 256 "$QEMU_TARBALL" "$UTM_PATCH" "$HERE"/patches/*.patch | cut -d' ' -f1; } | shasum -a 256 | cut -d' ' -f1)
if [ "$(cat "$SRC/.vgpu-stamp" 2>/dev/null)" != "$STAMP" ]; then
    log "extracting $QEMU_NAME, applying UTM $UTM_TAG's patch and ours"
    rm -rf "$SRC" "$W/extract"
    mkdir -p "$W/extract"
    tar -xJf "$QEMU_TARBALL" -C "$W/extract"
    mv "$W/extract/$QEMU_NAME" "$SRC"
    rmdir "$W/extract"
    patch -d "$SRC" -p1 -s < "$UTM_PATCH" || die "UTM's patch does not apply"
    for p in "$HERE"/patches/*.patch; do
        echo "    $(basename "$p")"
        patch -d "$SRC" -p1 -s -N < "$p" || die "$(basename "$p") does not apply on UTM $UTM_TAG"
    done
    echo "$STAMP" > "$SRC/.vgpu-stamp"
fi

# ------------------------------------------------------------- dependencies
# UTM.app ships the dylibs but no headers. glib, pixman and slirp headers come
# from Homebrew (QEMU pins the glib API it uses to 2.66); the others from the
# sources UTM builds from.
DEPS_STAMP="$UTM_TAG $VIRGL_COMMIT $EPOXY_COMMIT $ANGLE_COMMIT $HB $FW $(shasum -a 256 "$0" | cut -d' ' -f1)"
if [ "$(cat "$DEPS/.stamp" 2>/dev/null)" != "$DEPS_STAMP" ]; then
    log "preparing headers and pkg-config files for UTM.app's libraries"
    rm -rf "$DEPS"
    mkdir -p "$DEPS"/{bin,include,lib/pkgconfig,src}

    # libraries: link names -> UTM.app framework binaries (@rpath install names)
    for p in glib-2.0:glib-2.0.0 gmodule-2.0:gmodule-2.0.0 gobject-2.0:gobject-2.0.0 \
             gthread-2.0:gthread-2.0.0 intl:intl.8 pixman-1:pixman-1.0 slirp:slirp.0 \
             spice-server:spice-server.1 epoxy:epoxy.0 virglrenderer:virglrenderer.1; do
        lib="$FW/${p#*:}.framework/${p#*:}"
        [ -f "$lib" ] || die "$lib not found: unexpected UTM.app layout"
        ln -sf "$lib" "$DEPS/lib/lib${p%%:*}.dylib"
    done

    # virglrenderer headers, at UTM's commit
    raw=https://raw.githubusercontent.com/utmapp/virglrenderer/$VIRGL_COMMIT
    mkdir -p "$DEPS/include/virgl"
    cp "$(fetch "$raw/src/virglrenderer.h" "virglrenderer-$VIRGL_COMMIT.h")" "$DEPS/include/virgl/virglrenderer.h"
    VIRGL_VERSION=$(sed -n "s/^ *version *: *'\([0-9.]*\)'.*/\1/p" \
        "$(fetch "$raw/meson.build" "virglrenderer-$VIRGL_COMMIT-meson.build")" | head -1)
    [ -n "$VIRGL_VERSION" ] || die "cannot read virglrenderer's version"
    IFS=. read -r MA MI MC <<< "$VIRGL_VERSION"
    sed -e "s/@VIRGL_MAJOR_VERSION@/$MA/" -e "s/@VIRGL_MINOR_VERSION@/$MI/" -e "s/@VIRGL_MICRO_VERSION@/$MC/" \
        "$(fetch "$raw/src/virgl-version.h.meson" "virgl-version-$VIRGL_COMMIT.h.meson")" \
        > "$DEPS/include/virgl/virgl-version.h"

    # spice headers (UTM's spice patch does not touch the public headers)
    tar -xf "$(fetch "$SPICE_SERVER_SRC")" -C "$DEPS/src"
    tar -xf "$(fetch "$SPICE_PROTOCOL_SRC")" -C "$DEPS/src"
    SPICE_SERVER_DIR=$(basename "$SPICE_SERVER_SRC" .tar.bz2)        # spice-0.14.3
    SPICE_PROTOCOL_DIR=$(basename "$SPICE_PROTOCOL_SRC" .tar.xz)     # spice-protocol-0.14.4
    mkdir -p "$DEPS/include/spice-server" "$DEPS/include/spice-1"
    cp "$DEPS/src/$SPICE_SERVER_DIR"/server/spice*.h "$DEPS/include/spice-server/"
    cp -R "$DEPS/src/$SPICE_PROTOCOL_DIR/spice" "$DEPS/include/spice-1/"

    # epoxy headers, generated from utmapp/libepoxy at UTM's commit (ANGLE extensions)
    tar -xzf "$(fetch "https://github.com/utmapp/libepoxy/archive/$EPOXY_COMMIT.tar.gz" \
        "libepoxy-$EPOXY_COMMIT.tar.gz")" -C "$DEPS/src"
    E="$DEPS/src/libepoxy-$EPOXY_COMMIT"
    uvx --quiet --python 3.13 meson setup "$E/build" "$E" -Dtests=false -Dglx=no -Degl=yes -Dx11=false \
        > "$DEPS/src/epoxy-meson.log" || die "libepoxy meson setup failed (see $DEPS/src/epoxy-meson.log)"
    ninja -C "$E/build" include/epoxy/gl_generated.h include/epoxy/egl_generated.h \
        include/epoxy/gl_angle_ext_generated.h include/epoxy/egl_angle_ext_generated.h >/dev/null
    mkdir -p "$DEPS/include/epoxy"
    cp "$E"/include/epoxy/*.h "$E"/build/include/epoxy/*.h "$DEPS/include/epoxy/"

    # Khronos platform headers + ANGLE's GLES2 extensions (UTM's spice-display.c uses them)
    mkdir -p "$DEPS/include/EGL" "$DEPS/include/KHR" "$DEPS/include/GLES2"
    kr=https://raw.githubusercontent.com/KhronosGroup
    cp "$(fetch "$kr/EGL-Registry/$KHRONOS_EGL_COMMIT/api/EGL/eglplatform.h" "eglplatform-$KHRONOS_EGL_COMMIT.h")" \
        "$DEPS/include/EGL/eglplatform.h"
    cp "$(fetch "$kr/EGL-Registry/$KHRONOS_EGL_COMMIT/api/KHR/khrplatform.h" "khrplatform-$KHRONOS_EGL_COMMIT.h")" \
        "$DEPS/include/KHR/khrplatform.h"
    for h in gl2.h gl2ext.h gl2platform.h; do
        cp "$(fetch "$kr/OpenGL-Registry/$KHRONOS_GL_COMMIT/api/GLES2/$h" "${h%.h}-$KHRONOS_GL_COMMIT.h")" \
            "$DEPS/include/GLES2/$h"
    done
    cp "$(fetch "https://raw.githubusercontent.com/google/angle/$ANGLE_COMMIT/include/GLES2/gl2ext_angle.h" \
        "gl2ext_angle-$ANGLE_COMMIT.h")" "$DEPS/include/GLES2/gl2ext_angle.h"
    printf '\n/* as in ANGLE'"'"'s copy of gl2ext.h */\n#include <GLES2/gl2ext_angle.h>\n' \
        >> "$DEPS/include/GLES2/gl2ext.h"

    # pkg-config files
    P="$DEPS/lib/pkgconfig"
    pc() {
        printf 'Name: %s\nDescription: %s (UTM.app framework)\nVersion: %s\nCflags: %s\nLibs: %s\n' \
            "$1" "$1" "$2" "$3" "$4" > "$P/$1.pc"
    }
    GC="-I$HB/include/glib-2.0 -I$HB/lib/glib-2.0/include"
    pc glib-2.0 "$GLIB_VERSION" "$GC" "-L$DEPS/lib -lglib-2.0 -lintl"
    pc gobject-2.0 "$GLIB_VERSION" "$GC" "-L$DEPS/lib -lgobject-2.0 -lglib-2.0"
    pc gthread-2.0 "$GLIB_VERSION" "$GC" "-L$DEPS/lib -lgthread-2.0 -lglib-2.0"
    for m in gmodule-2.0 gmodule-no-export-2.0 gmodule-export-2.0; do
        pc $m "$GLIB_VERSION" "$GC" "-L$DEPS/lib -lgmodule-2.0 -lglib-2.0"
    done
    pc pixman-1 "$PIXMAN_VERSION" "-I$HB/include/pixman-1" "-L$DEPS/lib -lpixman-1"
    pc slirp 4.9.1 "-I$HB/include/slirp" "-L$DEPS/lib -lslirp"
    pc spice-protocol "${SPICE_PROTOCOL_DIR#spice-protocol-}" "-I$DEPS/include/spice-1" ""
    pc spice-server "${SPICE_SERVER_DIR#spice-}" \
        "-I$DEPS/include/spice-server -I$DEPS/include/spice-1 $GC -I$HB/include/pixman-1" \
        "-L$DEPS/lib -lspice-server"
    pc epoxy 1.5.9 "-I$DEPS/include" "-L$DEPS/lib -lepoxy"
    pc virglrenderer "$VIRGL_VERSION" "-I$DEPS/include/virgl" "-L$DEPS/lib -lvirglrenderer"

    # A pkg-config that sees only the files above. configure records it in
    # meson's native file, so meson's automatic reconfigures keep using it (an
    # env PKG_CONFIG_LIBDIR would be lost and Homebrew's glib would leak in).
    cat > "$DEPS/bin/pkg-config" <<EOF
#!/bin/sh
PKG_CONFIG_LIBDIR="$P" PKG_CONFIG_PATH= exec "$HB/bin/pkg-config" "\$@"
EOF
    chmod +x "$DEPS/bin/pkg-config"
    rm -rf "$DEPS/src"
    echo "$DEPS_STAMP" > "$DEPS/.stamp"
    rm -rf "$OUT" # configured against the old deps
fi

# ------------------------------------------------------------ configure, build
if [ ! -f "$OUT/build.ninja" ]; then
    log "configuring"
    rm -rf "$OUT"
    mkdir -p "$OUT"
    (cd "$OUT" && PKG_CONFIG="$DEPS/bin/pkg-config" "$SRC/configure" \
        --python="$PYTHON" \
        --target-list=aarch64-softmmu \
        --enable-hvf --enable-spice --enable-opengl --enable-virglrenderer --enable-slirp \
        --disable-cocoa --disable-sdl --disable-gtk --disable-docs --disable-guest-agent \
        --disable-tools --disable-coreaudio --audio-drv-list= --disable-werror \
        --disable-pvg `# ParavirtualizedGraphics task APIs are gone from the macOS 27 SDK` \
        --extra-ldflags="-Wl,-rpath,$FW") > "$OUT/configure.log" 2>&1 ||
        { tail -30 "$OUT/configure.log" >&2; die "configure failed (see $OUT/configure.log)"; }
    grep -q '^#define CONFIG_VGPU_IOSURFACE_EXPORT' "$OUT/config-host.h" ||
        die "IOSurface export not enabled: virglrenderer, opengl, IOSurface or Metal missing"
fi
log "building qemu-system-aarch64"
ninja -C "$OUT" qemu-system-aarch64

# nothing but UTM.app's frameworks and system libraries may be linked
if otool -L "$OUT/qemu-system-aarch64" | tail -n +2 | grep -v -E '@rpath/|/System/Library/|/usr/lib/'; then
    die "qemu-system-aarch64 links libraries outside UTM.app (see above)"
fi
# hypervisor entitlement, ad hoc; no hardened runtime, so DYLD_* still works
xattr -c "$OUT/qemu-system-aarch64"
codesign -s - -f --entitlements "$HERE/hvf.entitlements" "$OUT/qemu-system-aarch64" 2>/dev/null

clang -O2 -Wall -I"$SRC/include" "$HERE/tests/vgx-client.c" -o "$OUT/vgx-client" \
    -framework IOSurface -framework CoreFoundation -framework CoreGraphics -framework ImageIO
log "built $OUT/qemu-system-aarch64 (UTM $UTM_TAG) and $OUT/vgx-client"
