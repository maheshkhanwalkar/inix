/*
 * cksum: the POSIX checksum (CRC-32 with polynomial 0x04c11db7, most
 * significant bit first, over the data and then its length) and size.
 *
 *   cksum [-q] [-a cksum|sha256] [file ...]
 *
 * -a sha256 prints SHA-256 digests as OpenBSD's does, "SHA256 (file) =
 * digest", which is how the ports' distinfo files have them; -q, the
 * digest alone.
 */
#include <err.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <inix/sha256.h>

static bool quiet;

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
		warn("%s", name);
		return 1;
	}
	for (uint64_t l = len; l; l >>= 8) {
		uint8_t b = l;
		crc = update(crc, &b, 1);
	}
	printf("%u %llu%s%s\n", ~crc, (unsigned long long)len, *name ? " " : "", name);
	return 0;
}

static int sum_sha256(int fd, const char *name)
{
	static uint8_t buf[65536];
	struct sha256 c;
	uint8_t d[SHA256_LEN];
	ssize_t n;

	sha256_init(&c);
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		sha256_update(&c, buf, n);
	if (n < 0) {
		warn("%s", name);
		return 1;
	}
	sha256_final(&c, d);
	if (!quiet && *name)
		printf("SHA256 (%s) = ", name);
	for (int i = 0; i < SHA256_LEN; i++)
		printf("%02x", d[i]);
	putchar('\n');
	return 0;
}

int main(int argc, char **argv)
{
	int c, status = 0;
	int (*fn)(int, const char *) = sum;
	while ((c = getopt(argc, argv, "a:q")) != -1) {
		if (c == 'a' && strcmp(optarg, "sha256") == 0)
			fn = sum_sha256;
		else if (c == 'a' && strcmp(optarg, "cksum") == 0)
			fn = sum;
		else if (c == 'q')
			quiet = true;
		else {
			fprintf(stderr, "usage: cksum [-q] [-a cksum|sha256] [file ...]\n");
			return 2;
		}
	}
	make_table();
	if (optind == argc)
		return fn(0, "");
	for (int i = optind; i < argc; i++) {
		int fd = open(argv[i], O_RDONLY);
		if (fd < 0) {
			warn("%s", argv[i]);
			status = 1;
			continue;
		}
		status |= fn(fd, argv[i]);
		close(fd);
	}
	return status;
}
