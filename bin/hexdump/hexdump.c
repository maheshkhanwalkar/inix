/* hexdump: canonical hex and ASCII display (like hexdump -C). */
#include <stdio.h>

static int dump(FILE *f)
{
	unsigned char buf[16];
	unsigned long off = 0;
	size_t n;

	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
		printf("%08lx ", off);
		for (size_t i = 0; i < 16; i++) {
			if (i == 8)
				putchar(' ');
			if (i < n)
				printf(" %02x", buf[i]);
			else
				printf("   ");
		}
		printf("  |");
		for (size_t i = 0; i < n; i++)
			putchar(buf[i] >= 0x20 && buf[i] < 0x7f ? buf[i] : '.');
		printf("|\n");
		off += n;
	}
	printf("%08lx\n", off);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 2)
		return dump(stdin);
	for (int i = 1; i < argc; i++) {
		FILE *f = fopen(argv[i], "r");
		if (!f) {
			perror(argv[i]);
			return 1;
		}
		dump(f);
		fclose(f);
	}
	return 0;
}
