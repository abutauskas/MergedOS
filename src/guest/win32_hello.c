/* SPDX-License-Identifier: BSD-2-Clause */
/* A 32-bit Windows console program (built with i686-w64-mingw32-gcc) for the Wine WoW64 self-test. */
#include <stdio.h>

int main(void)
{
	unsigned a = 6, b = 7;

	printf("win32: pointer size %u, %u*%u=%u\n", (unsigned)sizeof(void *), a, b, a * b);
	return 0;
}
