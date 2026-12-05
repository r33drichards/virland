# module file: virland_drm.ko (the DRM driver inside is still called vgpu_drm)
obj-m += virland_drm.o
virland_drm-y := vgpu_drm.o

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

ccflags-y += -std=gnu11 -Wall -Wextra -Wno-unused-parameter

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
