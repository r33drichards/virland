# Source this in a guest shell to run apps on virland:
#   source scripts/guest-env.sh
_virland_repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
export WAYLAND_DISPLAY=wayland-virland
# Vulkan apps use virland's driver (host GPU through Metal)
export VK_ICD_FILENAMES="$_virland_repo/guest/icd/build/virland_icd.json"
# Over SSH there is no desktop session: GTK 4 would wait minutes for the
# desktop portal, and libdecor's GTK plugin for D-Bus, before drawing.
if [[ -n "${SSH_CONNECTION:-}" ]]; then
    export GDK_DEBUG=no-portals
    mkdir -p "$XDG_RUNTIME_DIR/virland-no-libdecor-plugins"
    export LIBDECOR_PLUGIN_DIR="$XDG_RUNTIME_DIR/virland-no-libdecor-plugins"
fi
unset _virland_repo
echo "virland: WAYLAND_DISPLAY=$WAYLAND_DISPLAY, VK_ICD_FILENAMES=$VK_ICD_FILENAMES"
