/* Copyright (C) 2026 Lubos Dolezel */
/* free() of very large allocations, up to the largest macOS gives on x86_64. */
#include <stdio.h>
#include <stdlib.h>

int main(void)
{
	for (int shift = 30; shift <= 46; shift++) {
		size_t size = (size_t)1 << shift;
		char *p = malloc(size);
		/* Less may be available than on macOS; freeing what was given must work. */
		if (!p)
			continue;
		p[0] = 1;
		p[size - 1] = 1;
		free(p);
		void *small = malloc(64);
		free(small);
		printf("2^%d freed\n", shift);
	}
	puts("PASS");
	return 0;
}
