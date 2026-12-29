/*
 * pciconf: list the PCI functions there are, as the pci server knows
 * them (PCI_LIST), in FreeBSD's format.
 *
 *   pciconf -l [-v]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/pci.h>

/* Classes, and the subclasses there are many of. */
static const char *const classes[] = {
	"old", "mass storage", "network", "display", "multimedia", "memory", "bridge",
	"simple comms", "base peripheral", "input device", "docking station", "processor",
	"serial bus", "wireless", "intelligent I/O", "satellite communication",
	"encrypt/decrypt", "dasp", "processing accelerator", "non-essential instrumentation",
};

static const struct {
	uint8_t class, subclass;
	const char *name;
} subclasses[] = {
	{ 0x01, 0x00, "SCSI" }, { 0x01, 0x01, "ATA" }, { 0x01, 0x04, "RAID" },
	{ 0x01, 0x06, "SATA" }, { 0x01, 0x08, "NVM" },
	{ 0x02, 0x00, "ethernet" }, { 0x02, 0x80, "network" },
	{ 0x03, 0x00, "VGA" }, { 0x03, 0x02, "3D" }, { 0x03, 0x80, "display" },
	{ 0x04, 0x01, "audio" }, { 0x04, 0x03, "HDA" },
	{ 0x05, 0x00, "RAM" },
	{ 0x06, 0x00, "HOST-PCI" }, { 0x06, 0x01, "PCI-ISA" }, { 0x06, 0x04, "PCI-PCI" },
	{ 0x06, 0x80, "bridge" },
	{ 0x07, 0x00, "UART" }, { 0x07, 0x80, "simple comms" },
	{ 0x08, 0x80, "base peripheral" },
	{ 0x0c, 0x03, "USB" }, { 0x0c, 0x05, "SMBus" }, { 0x0c, 0x80, "serial bus" },
	{ 0x0d, 0x80, "wireless" },
	{ 0x11, 0x80, "dasp" },
};

static void usage(void)
{
	fprintf(stderr, "usage: pciconf -l [-v]\n");
	exit(2);
}

int main(int argc, char **argv)
{
	bool list = false, verbose = false;
	int c;
	while ((c = getopt(argc, argv, "lv")) != -1) {
		if (c == 'l')
			list = true;
		else if (c == 'v')
			verbose = true;
		else
			usage();
	}
	if (!list || optind != argc)
		usage();

	static struct pci_info f[256];
	int n = pci_list(f, 256);
	if (n < 0) {
		fprintf(stderr, "pciconf: no PCI server\n");
		return 1;
	}
	for (int i = 0; i < n; i++) {
		/* (A driver's name is not known: "none" is free, "used" a driver's.) */
		printf("%s@pci0:%u:%u:%u:\tclass=0x%02x%02x%02x rev=0x%02x hdr=0x%02x "
		       "vendor=0x%04x device=0x%04x subvendor=0x%04x subdevice=0x%04x\n",
		       f[i].claimed ? "used" : "none", f[i].bus, f[i].dev, f[i].fn,
		       f[i].class, f[i].subclass, f[i].progif, f[i].revision, f[i].header,
		       f[i].vendor, f[i].device, f[i].subvendor, f[i].subdevice);
		if (!verbose)
			continue;
		if (f[i].class < sizeof(classes) / sizeof(classes[0]))
			printf("    class      = %s\n", classes[f[i].class]);
		for (size_t j = 0; j < sizeof(subclasses) / sizeof(subclasses[0]); j++)
			if (subclasses[j].class == f[i].class &&
			    subclasses[j].subclass == f[i].subclass)
				printf("    subclass   = %s\n", subclasses[j].name);
	}
	return 0;
}
