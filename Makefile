# Root Makefile for vgpu-wayland (macOS Host + Linux Guest)

UNAME_S := $(shell uname -s)

.PHONY: all host guest guest-kernel guest-proxy guest-tests clean

ifeq ($(UNAME_S),Darwin)
all: host
else
all: guest
endif

host:
	swift build --disable-sandbox -c release --package-path host

host-debug:
	swift build --disable-sandbox --package-path host

guest: guest-kernel guest-proxy guest-tests

guest-kernel:
	$(MAKE) -C guest/kernel/vgpu_drm

guest-proxy:
	cmake -S guest/proxy -B guest/proxy/build
	cmake --build guest/proxy/build -j

guest-tests:
	cmake -S guest/tests/dmabuf_client -B guest/tests/dmabuf_client/build
	cmake --build guest/tests/dmabuf_client/build -j

clean:
	rm -rf host/.build guest/proxy/build guest/tests/dmabuf_client/build
	-$(MAKE) -C guest/kernel/vgpu_drm clean
