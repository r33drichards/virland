# Root Makefile for vgpu-wayland (macOS Host + Linux Guest)

UNAME_S := $(shell uname -s)

.PHONY: all host guest guest-kernel guest-proxy guest-icd guest-tests clean

ifeq ($(UNAME_S),Darwin)
all: host
else
all: guest
endif

host:
	swift build --disable-sandbox -c release --package-path host

host-debug:
	swift build --disable-sandbox --package-path host

guest: guest-kernel guest-proxy guest-icd guest-tests

guest-kernel:
	$(MAKE) -C guest/kernel/vgpu_drm

guest-proxy:
	cmake -S guest/proxy -B guest/proxy/build
	cmake --build guest/proxy/build -j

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
