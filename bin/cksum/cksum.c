/*
 * cksum: the POSIX checksum (CRC-32 with polynomial 0x04c11db7, most
 * significant bit first, over the data and then its length) and size.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>

static uint32_t table[256];

static void make_table(void)
{
	for (uint32_t i = 0; i < 256; i++) {
		uint32_t c = i << 24;
		for (int k = 0; k < 8; k++)
			c = c & 0x80000000u ? c << 1 ^ 0x04c11db7u : c << 1;
		table[i] = c;
	}
}

static uint32_t update(uint32_t crc, const uint8_t *p, size_t n)
{
	while (n--)
		crc = crc << 8 ^ table[(crc >> 24 ^ *p++) & 0xff];
	return crc;
}

static int sum(int fd, const char *name)
{
	static uint8_t buf[65536];
	uint32_t crc = 0;
	uint64_t len = 0;
	ssize_t n;

	while ((n = read(fd, buf, sizeof(buf))) > 0) {
		crc = update(crc, buf, n);
		len += n;
	}
	if (n < 0) {
		fprintf(stderr, "cksum: %s: %s\n", name, strerror(errno));
		return 1;
	}
	for (uint64_t l = len; l; l >>= 8) {
		uint8_t b = l;
		crc = update(crc, &b, 1);
	}
	printf("%u %llu%s%s\n", ~crc, (unsigned long long)len, *name ? " " : "", name);
	return 0;
}

int main(int argc, char **argv)
{
	int status = 0;
	make_table();
	if (argc < 2)
		return sum(0, "");
	for (int i = 1; i < argc; i++) {
		int fd = open(argv[i], O_RDONLY);
		if (fd < 0) {
			fprintf(stderr, "cksum: %s: %s\n", argv[i], strerror(errno));
			status = 1;
			continue;
		}
		status |= sum(fd, argv[i]);
		close(fd);
	}
	return status;
}
