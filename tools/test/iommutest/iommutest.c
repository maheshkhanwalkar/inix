/*
 * iommutest: devices' DMA, confined by the IOMMU, tried with QEMU's
 * edu device, whose DMA engine copies between memory and a buffer of
 * its own (QEMU's docs/specs/edu.rst).
 *
 * We take edu through /srv/pci, as root, and get DMA memory for it
 * without driver rights: the IOMMU confining it is permission enough.
 * A copy to the device and back arrives; a read from memory not mapped
 * for it is blocked, and the kernel reports it; and so is a read from
 * memory that was the device's, once it is freed (so the IOMMU's cache
 * of it was flushed).  A DMA memory object (a GPU's buffer) is reached
 * by its device in each of its pages, its addresses are its driver's
 * alone, and the device loses it when it goes.  Only reads go astray
 * here: if the IOMMU let them through, nothing would be harmed.
 *
 * Without an IOMMU there is nothing to try, and we say so.  Prints
 * "iommutest: N failed".
 *
 *   iommutest          the checks
 *   iommutest user     (as a user) exit 0 if /srv/pci gives us nothing
 */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <inix/pci.h>
#include <inix/sys.h>
#include <sys/mman.h>

#define PAGE     4096

/* edu's registers (BAR 0) and buffer. */
#define EDU_ID       0x00
#define EDU_DMA_SRC  0x80
#define EDU_DMA_DST  0x88
#define EDU_DMA_LEN  0x90
#define EDU_DMA_CMD  0x98
#define  DMA_START   0x1
#define  DMA_TO_RAM  0x2                /* (else from memory into its buffer) */
#define EDU_BUF      0x40000            /* its buffer, 4 KiB, at this DMA address */

#define STRAY        0x100000           /* memory the device is never given */

static int failures;

static void check(const char *what, bool ok)
{
	printf("%s %s\n", ok ? "ok  " : "FAIL", what);
	if (!ok)
		failures++;
}

static volatile uint8_t *regs;

static uint64_t rd(unsigned reg) { return *(volatile uint64_t *)(regs + reg); }
static void wr(unsigned reg, uint64_t v) { *(volatile uint64_t *)(regs + reg) = v; }

/* Have edu copy len bytes from src to dst (one of them its buffer): false if it never finished. */
static bool dma(uint64_t src, uint64_t dst, size_t len, bool to_ram)
{
	wr(EDU_DMA_SRC, src);
	wr(EDU_DMA_DST, dst);
	wr(EDU_DMA_LEN, len);
	wr(EDU_DMA_CMD, DMA_START | (to_ram ? DMA_TO_RAM : 0));
	for (int i = 0; i < 300 && (rd(EDU_DMA_CMD) & DMA_START); i++)
		usleep(10000);
	return !(rd(EDU_DMA_CMD) & DMA_START);
}

/*
 * How many times the kernel has reported the device's DMA blocked.
 * (Not where: QEMU's AMD-Vi leaves the address out of its events.)
 */
static int reports(const struct pci_dev *d)
{
	static char log[65536] __attribute__((aligned(KLOG_ALIGN)));
	char what[64], text[KLOG_TEXT_MAX + 1];
	uint64_t seq = 0;
	int n = 0;
	long len;
	usleep(300000);                 /* (the IOMMUs are looked at 10 times a second) */
	snprintf(what, sizeof(what), "device %02x:%02x.%x: blocked DMA read", d->bus, d->dev, d->fn);
	while ((len = sys_klog_read(log, sizeof(log), &seq)) > 0) {
		const struct klog_rec *r = (const void *)log, *end = (const void *)(log + len);
		for (; r < end; r = KLOG_NEXT(r)) {
			snprintf(text, sizeof(text), "%.*s", (int)r->len, r->text);
			if (strstr(text, what))
				n++;
		}
	}
	return n;
}

/*
 * A DMA memory object: each page reached (through the bounce page a, at
 * pa), its pages' addresses given only for it, and lost when it goes.
 */
static void dma_objects(struct pci_dev *d, uint8_t *a, uint64_t pa)
{
	int res = pci_dma_resource(d);
	long h = sys_memobj_create_dma(2 * PAGE, res);
	uint8_t *obj = h < 0 ? MAP_FAILED : (void *)sys_vm_map_obj(h, 0, 2 * PAGE,
								    PROT_READ | PROT_WRITE);
	uint64_t pages[2] = { 0 };
	check("a DMA memory object, mapped", h >= 0 && (long)obj > 0);
	if (h < 0 || (long)obj <= 0)
		return;
	check("its pages' addresses, for its device", sys_memobj_pages(h, 0, pages, 2, res) == 2 &&
	      pages[0] && pages[1]);
	obj[PAGE] = 0x5a;
	obj[PAGE + 1] = 0xa5;
	memset(a, 0, PAGE);
	bool done = dma(pages[1], EDU_BUF, 64, false) && dma(EDU_BUF, pa, 64, true);
	check("the device reads its second page", done && a[0] == 0x5a && a[1] == 0xa5);

	long plain = sys_memobj_create(PAGE, 0);
	uint64_t p;
	check("an ordinary object's are not given", plain >= 0 &&
	      sys_memobj_pages(plain, 0, &p, 1, res) == -EPERM);
	sys_handle_close(plain);

	int before = reports(d);
	sys_vm_free(obj, 2 * PAGE);
	sys_handle_close(h);
	check("once it goes, the device is stopped reading it",
	      dma(pages[1], EDU_BUF, 64, false) && reports(d) > before);

	/* Write-combining (MEMOBJ_WC): what is written through the mapping, read. */
	h = sys_memobj_create_wc(PAGE, res);
	obj = h < 0 ? MAP_FAILED : (void *)sys_vm_map_obj(h, 0, PAGE, PROT_READ | PROT_WRITE);
	check("a write-combining one, mapped", h >= 0 && (long)obj > 0 &&
	      sys_memobj_pages(h, 0, pages, 1, res) == 1);
	if (h >= 0 && (long)obj > 0) {
		obj[0] = 0x3c;
		obj[1] = 0xc3;
		memset(a, 0, PAGE);
		done = dma(pages[0], EDU_BUF, 64, false) && dma(EDU_BUF, pa, 64, true);
		check("the device reads what was written to it", done && a[0] == 0x3c &&
		      a[1] == 0xc3);
		sys_vm_free(obj, PAGE);
	}
	if (h >= 0)
		sys_handle_close(h);
	check("not without DMA", sys_memobj_create(PAGE, MEMOBJ_WC) == -EINVAL);
}

/* edu, from /srv/pci; false if there is none (for us). */
static bool find_edu(struct pci_dev *d)
{
	while (pci_find_class(0x00, 0xff, -1, d)) {      /* (unclassified, "other") */
		if (d->vendor == 0x1234 && d->device == 0x11e8)
			return true;
		pci_release(d);
	}
	return false;
}

int main(int argc, char **argv)
{
	struct pci_dev d = { 0 };
	struct sys_sysinfo si;

	if (argc > 1 && strcmp(argv[1], "user") == 0)
		return find_edu(&d) ? 1 : 0;
	if (argc > 1 && strcmp(argv[1], "die") == 0)
		return find_edu(&d) ? 0 : 1;    /* (not given back: it goes as we do) */
	sys_sysinfo(&si);
	if (si.iommu == IOMMU_NONE) {
		printf("iommutest: no IOMMU: nothing to try\n");
		printf("iommutest: 0 failed\n");
		return 0;
	}
	printf("iommutest: %s\n", si.iommu == IOMMU_VTD ? "VT-d" : "AMD-Vi");
	check("root takes edu through /srv/pci", find_edu(&d));
	if (failures || !(regs = pci_map_bar(&d, 0, MAP_UNCACHED, NULL))) {
		check("its registers", false);
		printf("iommutest: %d failed\n", failures);
		return 1;
	}
	check("it is edu", (*(volatile uint32_t *)(regs + EDU_ID) & 0xff) == 0xed);
	pci_write16(&d, PCI_COMMAND, pci_read16(&d, PCI_COMMAND) | PCI_CMD_MEMORY | PCI_CMD_MASTER);

	uint64_t pa, pb;
	uint8_t *a = pci_dma_alloc(&d, PAGE, &pa), *b = pci_dma_alloc(&d, PAGE, &pb);
	check("DMA memory for it, without driver rights", a && b);
	if (!a || !b) {
		printf("iommutest: %d failed\n", failures);
		return 1;
	}

	/* Memory it was given: there and back. */
	for (int i = 0; i < PAGE; i++)
		a[i] = i * 7 + 3;
	bool done = dma(pa, EDU_BUF, PAGE, false) && dma(EDU_BUF, pb, PAGE, true);
	check("it reaches its own memory", done && memcmp(a, b, PAGE) == 0);

	/* Memory it was not. */
	int before = reports(&d);
	check("it is stopped reading memory not its own", dma(STRAY, EDU_BUF, 64, false));
	int after = reports(&d);
	check("and the kernel says so", after > before);

	/* Memory that was its own, freed. */
	munmap(b, PAGE);
	check("memory freed is no longer its own", dma(pb, EDU_BUF, 64, false) &&
	      reports(&d) > after);
	done = dma(pa, EDU_BUF, 64, false);
	memset(a, 0, PAGE);
	check("and the rest still is", done && dma(EDU_BUF, pa, 64, true) && a[0] == 3 &&
	      a[1] == 10);

	dma_objects(&d, a, pa);

	pci_release(&d);
	printf("iommutest: %d failed\n", failures);
	return failures != 0;
}
