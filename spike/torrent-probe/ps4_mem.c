// Free flexible memory on the PS4, for the probe's status lines. Kept apart from
// <orbis/libkernel.h>, which declares sceKernelAvailableFlexibleMemorySize without
// its out parameter.
#include <stddef.h>
#include <stdint.h>

int32_t sceKernelAvailableFlexibleMemorySize(size_t* size);

size_t streamio_free_flexible_memory(void)
{
	size_t size = 0;
	if (sceKernelAvailableFlexibleMemorySize(&size) != 0) return 0;
	return size;
}
