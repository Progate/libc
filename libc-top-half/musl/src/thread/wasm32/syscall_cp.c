/* BrowserOS: 取り消しの点になる syscall（musl の src/thread/<arch>/syscall_cp.s と同じ口）。取り消しを
 * 頼まれていれば syscall の前に __cancel へ進む。wasm にはプログラムカウンタが無いので、非同期に届いた
 * SIGCANCEL は次の取り消しの点で拾う（__cp_begin・__cp_end は pthread_cancel.c が番地を比べるための印）。
 *
 * cp syscall の中に居るあいだは __browseros_cancel_cp を立てる。シグナルは syscall の戻り際にだけ配られ、
 * 配り手は __syscall の中で走るので、配られる時点で cp syscall の中に居れば旗は立っている。
 * src/internal/wasm32/syscall.c は、-EINTR で終わった syscall を SA_RESTART でやり直すとき、この旗が立っていて
 * cancel が来ているならやり直さない（やり直すと取り消しに進めず、戻ったところで待ち直すだけになる）。
 * ネストする（シグナルのハンドラの中で cp syscall を呼んだとき）ので、入る前の値に戻す */
#include "pthread_impl.h"
#include "syscall.h"

hidden long __cancel(void);

hidden const char __cp_begin[1], __cp_end[1], __cp_cancel[1];

hidden _Thread_local int __browseros_cancel_cp;

hidden long __syscall_cp_asm(volatile void *cancel, syscall_arg_t nr,
                             syscall_arg_t u, syscall_arg_t v, syscall_arg_t w,
                             syscall_arg_t x, syscall_arg_t y, syscall_arg_t z)
{
	if (*(volatile int *)cancel) return __cancel();
	int old = __browseros_cancel_cp;
	__browseros_cancel_cp = 1;
	a_barrier();
	long r = __syscall(nr, u, v, w, x, y, z);
	a_barrier();
	__browseros_cancel_cp = old;
	return r;
}
