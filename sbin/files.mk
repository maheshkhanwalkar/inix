PROGS += sbin/init
sbin/init_SRCS := sbin/init/init.c sbin/init/initrd.c sbin/init/ns.c

PROGS += sbin/mount sbin/umount
sbin/mount_SRCS := sbin/mount/mount.c
sbin/umount_SRCS := sbin/umount/umount.c

PROGS += sbin/adduser
sbin/adduser_SRCS := sbin/adduser/adduser.c

# One program under three names (the initrd has no links).
PROGS += sbin/shutdown sbin/reboot sbin/poweroff
sbin/shutdown_SRCS := sbin/shutdown/shutdown.c
sbin/reboot_SRCS := sbin/shutdown/shutdown.c
sbin/poweroff_SRCS := sbin/shutdown/shutdown.c

PROGS-$(CONFIG_SRV_INET) += sbin/ifconfig sbin/route
sbin/ifconfig_SRCS := sbin/ifconfig/ifconfig.c
sbin/route_SRCS := sbin/route/route.c

PROGS-$(CONFIG_DRV_IWM) += sbin/wifi
sbin/wifi_SRCS := sbin/wifi/wifi.c sbin/wifi/networks.c
sbin/wifi_LIBS := libcrypto
sbin/wifi_CFLAGS := -I$(LIBRESSL)/include

PROGS += sbin/jail
sbin/jail_SRCS := sbin/jail/jail.c

PROGS += sbin/keymap
sbin/keymap_SRCS := sbin/keymap/keymap.c
sbin/keymap_LIBS := libkbd

PROGS += sbin/pciconf
sbin/pciconf_SRCS := sbin/pciconf/pciconf.c
sbin/pciconf_LIBS := libpci

PROGS += sbin/display
sbin/display_SRCS := sbin/display/display.c

PROGS += sbin/backlight
sbin/backlight_SRCS := sbin/backlight/backlight.c

PROGS += sbin/tzset
sbin/tzset_SRCS := sbin/tzset/tzset.c

# Disks: partitions, file systems and their checks.
PROGS += sbin/gpt sbin/mkfs.ext2 sbin/fsck.ext2 sbin/mkfs.fat sbin/fsck.fat sbin/fsck
sbin/fsck_SRCS := sbin/fsck/fsck.c
sbin/gpt_SRCS := sbin/gpt/gpt.c
sbin/mkfs.ext2_SRCS := sbin/mkfs.ext2/mkfs.ext2.c servers/ext2fs/csum.c
sbin/fsck.ext2_SRCS := sbin/fsck.ext2/fsck.ext2.c servers/ext2fs/csum.c
sbin/mkfs.fat_SRCS := sbin/mkfs.fat/mkfs.fat.c
sbin/fsck.fat_SRCS := sbin/fsck.fat/fsck.fat.c

# Accounts, beside adduser: they share the databases' editing.
PROGS += sbin/userdel sbin/usermod sbin/groupadd sbin/groupdel
sbin/userdel_SRCS := sbin/userdel/userdel.c sbin/accounts/db.c
sbin/usermod_SRCS := sbin/usermod/usermod.c sbin/accounts/db.c
sbin/groupadd_SRCS := sbin/groupadd/groupadd.c sbin/accounts/db.c
sbin/groupdel_SRCS := sbin/groupdel/groupdel.c sbin/accounts/db.c

# The clock, beside the time server (servers/timed).
PROGS-$(CONFIG_SRV_INET) += sbin/ntpdate
sbin/ntpdate_SRCS := sbin/ntpdate/ntpdate.c

# The log, jobs at times, and processes' cores.
PROGS += sbin/syslogd sbin/cron sbin/coredumpd
sbin/syslogd_SRCS := sbin/syslogd/syslogd.c
sbin/cron_SRCS := sbin/cron/cron.c sbin/cron/tab.c
sbin/coredumpd_SRCS := sbin/coredumpd/coredumpd.c

# The services: svcd keeps the daemons /etc/svc.conf lists running, svc
# asks it how they are.
PROGS += sbin/svcd sbin/svc
sbin/svcd_SRCS := sbin/svcd/svcd.c
sbin/svc_SRCS := sbin/svc/svc.c

# Commands that are shell scripts (sbin/NAME/NAME.sh), installed as they
# are: sysupgrade upgrades the system from make dist's sets; sysinstall
# copies it onto another disk.
SBIN_SCRIPTS := sysupgrade sysinstall
define sbin-script
$(DESTDIR)/sbin/$(1): sbin/$(1)/$(1).sh
	@mkdir -p $$(dir $$@)
	$(Q)cp $$< $$@ && chmod 755 $$@
endef
$(foreach s,$(SBIN_SCRIPTS),$(eval $(call sbin-script,$(s))))
