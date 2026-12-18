// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read 32-bit MMIO words through /dev/mem. Read-only: PROT_READ, no write path.
 *
 * A load from an address nothing answers never returns, and that CPU stays stuck until a reboot, so
 * an address must be written with 0x and fit in 32 bits. A decimal number once read as hex did that.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	int fd = open("/dev/mem", O_RDONLY | O_SYNC);

	if (fd < 0) {
		perror("open /dev/mem");
		return 1;
	}
	for (int i = 1; i < argc; i++) {
		char *end;
		uint64_t addr = strtoull(argv[i], &end, 16);
		volatile uint32_t *map;

		if (strncmp(argv[i], "0x", 2) || *end || addr >> 32 || addr & 3) {
			fprintf(stderr, "not a 32-bit aligned 0x address: %s\n", argv[i]);
			return 2;
		}
		map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, (off_t)(addr & ~0xfffULL));
		if (map == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		printf("%010llx: %08x\n", (unsigned long long)addr, map[(addr & 0xfff) / 4]);
		munmap((void *)map, 4096);
	}
	return 0;
}
