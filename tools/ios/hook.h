/*
 * In the shared cache calls go straight to a function, not through a pointer: neither dyld's interposing nor changed pointers reach
 * them. The function's first four instructions become a jump to ours, in this process's own copy of the page.
 */
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <stdint.h>
#include <string.h>

static kern_return_t
hook(const void *old, const void *new)
{
	const struct { uint32_t ldr, br; uint64_t to; } __attribute__((packed)) jump = { 0x58000050, 0xd61f0200, (uint64_t)new };  /* ldr x16, 8; br x16 */
	const vm_address_t a = (vm_address_t)old, page = a & ~(vm_address_t)(vm_page_size - 1);
	const vm_size_t size = ((a + sizeof(jump) - 1) & ~(vm_address_t)(vm_page_size - 1)) + vm_page_size - page;
	kern_return_t e = vm_protect(mach_task_self(), page, size, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY);
	if (e == 0) {
		memcpy((void *)a, &jump, sizeof(jump));
		e = vm_protect(mach_task_self(), page, size, 0, VM_PROT_READ | VM_PROT_EXECUTE);
		sys_icache_invalidate((void *)a, sizeof(jump));
	}
	return e;
}
