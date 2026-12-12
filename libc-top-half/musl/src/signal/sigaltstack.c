#include <signal.h>
#include <errno.h>
#include <stdint.h>
#include <unistd.h>
#include "syscall.h"

#ifdef __wasm__
static inline uintptr_t stack_pointer(void)
{
	uintptr_t sp;
	__asm__ volatile(".globaltype __stack_pointer, i32\n"
	                 "global.get __stack_pointer\n"
	                 "local.set %0\n" : "=r"(sp));
	return sp;
}
#else
static inline uintptr_t stack_pointer(void)
{
	return 0;
}
#endif

int sigaltstack(const stack_t *restrict ss, stack_t *restrict old)
{
	if (ss) {
		size_t min = sysconf(_SC_MINSIGSTKSZ);
		if (!(ss->ss_flags & SS_DISABLE) && ss->ss_size < min) {
			errno = ENOMEM;
			return -1;
		}
		if (ss->ss_flags & SS_ONSTACK) {
			errno = EINVAL;
			return -1;
		}
	}
	/* Linux のカーネルは syscall の入口の user SP で on_sig_stack を見る。wasm のカーネルはそれを読めないので、
	 * BrowserOS のカーネルへは余分な第 3 引数で linear memory のスタックの頭を渡す（余った引数は Linux では読まれない） */
	return syscall(SYS_sigaltstack, ss, old, stack_pointer());
}
