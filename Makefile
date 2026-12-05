# virland: macOS host (make host, make qemu) + Linux guest (make guest)

UNAME_S := $(shell uname -s)

.PHONY: all host host-debug qemu guest guest-kernel guest-helper guest-icd guest-tests clean

ifeq ($(UNAME_S),Darwin)
all: host qemu
else
all: guest
endif

# --- macOS --------------------------------------------------------------------

# host app: host/.build/release/virland-host
host:
	swift build --disable-sandbox -c release --package-path host

host-debug:
	swift build --disable-sandbox --package-path host

# patched QEMU, built against the installed UTM.app: qemu/build/out/qemu-system-aarch64
qemu:
	qemu/build.sh

# --- Linux guest --------------------------------------------------------------

guest: guest-kernel guest-helper guest-icd

# kernel module: guest/kernel/vgpu_drm/virland_drm.ko
guest-kernel:
	$(MAKE) -C guest/kernel/vgpu_drm

# guest helper (Wayland proxy): guest/proxy/build/virland-proxy
guest-helper:
	cmake -S guest/proxy -B guest/proxy/build
	cmake --build guest/proxy/build -j

# Vulkan driver: guest/icd/build/libvulkan_virland.so + virland_icd.json
guest-icd:
	cmake -S guest/icd -B guest/icd/build
	cmake --build guest/icd/build -j

guest-tests:
	cmake -S guest/tests/dmabuf_client -B guest/tests/dmabuf_client/build
	cmake --build guest/tests/dmabuf_client/build -j
	cmake -S guest/tests/virgl_fresh -B guest/tests/virgl_fresh/build
	cmake --build guest/tests/virgl_fresh/build -j

clean:
	rm -rf host/.build guest/proxy/build guest/icd/build guest/tests/dmabuf_client/build \
		guest/tests/virgl_fresh/build
	-$(MAKE) -C guest/kernel/vgpu_drm clean
