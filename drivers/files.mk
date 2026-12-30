# Device drivers (user processes), installed in /sbin.
PROGS-$(CONFIG_DRV_I8042) += drivers/i8042
PROGS-$(CONFIG_DRV_AHCI) += drivers/ahci
PROGS-$(CONFIG_DRV_NVME) += drivers/nvme
PROGS-$(CONFIG_DRV_E1000) += drivers/e1000
PROGS-$(CONFIG_DRV_USB) += drivers/usb
PROGS-$(CONFIG_DRV_IWM) += drivers/iwm
PROGS-$(CONFIG_DRV_VIRTIO_GPU) += drivers/virtio-gpu
PROGS-$(CONFIG_DRV_I915) += drivers/i915
PROGS-$(CONFIG_DRV_9P) += drivers/9p
PROGS-$(CONFIG_DRV_HDA) += drivers/hda

drivers/i8042_SRCS := drivers/i8042/i8042.c
drivers/i8042_DEST := sbin/i8042

drivers/ahci_SRCS := drivers/ahci/ahci.c
drivers/ahci_DEST := sbin/ahci
drivers/ahci_LIBS := libpci libblk

drivers/nvme_SRCS := drivers/nvme/nvme.c
drivers/nvme_DEST := sbin/nvme
drivers/nvme_LIBS := libpci libblk

drivers/e1000_SRCS := drivers/e1000/e1000.c
drivers/e1000_DEST := sbin/e1000
drivers/e1000_LIBS := libpci

drivers/usb_SRCS := drivers/usb/usb.c drivers/usb/xhci.c drivers/usb/hid.c drivers/usb/msc.c
drivers/usb_DEST := sbin/usb
drivers/usb_LIBS := libpci libblk

drivers/iwm_SRCS := drivers/iwm/iwm.c drivers/iwm/trans.c drivers/iwm/fw.c drivers/iwm/scan.c \
	drivers/iwm/mlme.c drivers/iwm/data.c
drivers/iwm_DEST := sbin/iwm
drivers/iwm_LIBS := libpci

drivers/i915_SRCS := drivers/i915/i915.c drivers/i915/info.c drivers/i915/aux.c drivers/i915/vbt.c drivers/i915/gmbus.c drivers/i915/modeset.c \
	drivers/i915/gem.c drivers/i915/engine.c drivers/i915/vm.c drivers/i915/exec.c \
	drivers/i915/power.c
drivers/i915_DEST := sbin/i915
drivers/i915_LIBS := libdrmsrv libfs libpci

drivers/hda_SRCS := drivers/hda/hda.c drivers/hda/codec.c drivers/hda/stream.c \
	drivers/hda/snd.c drivers/hda/ctl.c drivers/hda/pcm.c
drivers/hda_DEST := sbin/hda
drivers/hda_LIBS := libfs libpci

drivers/virtio-gpu_SRCS := drivers/virtio-gpu/virtio-gpu.c
drivers/virtio-gpu_DEST := sbin/virtio-gpu
drivers/virtio-gpu_LIBS := libdrmsrv libfs libvirtio libpci

drivers/9p_SRCS := drivers/9p/9p.c
drivers/9p_DEST := sbin/9p
drivers/9p_LIBS := libfs libvirtio libpci
