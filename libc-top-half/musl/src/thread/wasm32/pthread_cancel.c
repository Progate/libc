/* BrowserOS: musl の src/thread/pthread_cancel.c の wasm32 版。cancel されたスレッドを
 * 取り消しの点から PTHREAD_CANCELED へ進める仕組みは generic と同じで、
 *
 *   - cp syscall（取り消しの点になる syscall）に入るとき、まだ処理されていない cancel が
 *     あれば syscall を始めずに __cancel へ進む（→ wasm32/syscall_cp.c の入口の検査）
 *   - cp syscall の中にいるあいだに cancel が来れば、カーネルはその syscall を -EINTR で
 *     起こし、戻った __syscall_cp_c が cancel を見て __cancel へ進む
 *
 * wasm にはプログラムカウンタが無いので、generic がやる「割り込まれた PC を見て
 * __cp_cancel へ書き換える」はできないが、BrowserOS ではシグナルは syscall の戻り際にだけ
 * 配られる（wasm の実行には割り込めない）。ハンドラが走る時点でスレッドは必ず何かの
 * syscall の中に居て、cp syscall の中であれば戻りは -EINTR なので、既存の経路で
 * 取り消せる。cp syscall の外なら、取り消しは次の点まで遅らせるのが deferred の
 * 意味なので、ハンドラは何もしない（cancel の印は残っていて、次の cp の入口で効く）。
 *
 * generic が PC を見ずに SIGCANCEL を自分へ再送するのは、「cp syscall が別のシグナルの
 * ハンドラに割り込まれ、再開されると取り消しを取りこぼす」場合のためである。
 * （musl の 2012-05-25 のコミット「just always re-raise the signal when cancellation was
 * not acted upon」）。BrowserOS では再送した SIGCANCEL は配り手（→ src/signal/wasm32/
 * __browseros_signal.c）の輪の中で、syscall へ戻る前にまた配られてしまうので、再送すると
 * スレッドは配り手から抜けられず永久に戻れない。再送しないでも取りこぼしは無い:
 * cp syscall が別のハンドラに割り込まれても、そのハンドラは syscall の戻り際の配り手の中で
 * 走り、戻りが -EINTR なのは変わらないので、そこで cancel が効く。
 */
#define _GNU_SOURCE
#include <string.h>
#include "pthread_impl.h"
#include "syscall.h"

hidden long __cancel(), __syscall_cp_asm(), __syscall_cp_c();

long __cancel()
{
	pthread_t self = __pthread_self();
	if (self->canceldisable == PTHREAD_CANCEL_ENABLE || self->cancelasync)
		pthread_exit(PTHREAD_CANCELED);
	self->canceldisable = PTHREAD_CANCEL_DISABLE;
	return -ECANCELED;
}

long __syscall_cp_asm(volatile void *, syscall_arg_t,
                      syscall_arg_t, syscall_arg_t, syscall_arg_t,
                      syscall_arg_t, syscall_arg_t, syscall_arg_t);

long __syscall_cp_c(syscall_arg_t nr,
                    syscall_arg_t u, syscall_arg_t v, syscall_arg_t w,
                    syscall_arg_t x, syscall_arg_t y, syscall_arg_t z)
{
	pthread_t self;
	long r;
	int st;

	if ((st=(self=__pthread_self())->canceldisable)
	    && (st==PTHREAD_CANCEL_DISABLE || nr==SYS_close))
		return __syscall(nr, u, v, w, x, y, z);

	r = __syscall_cp_asm(&self->cancel, nr, u, v, w, x, y, z);
	if (r==-EINTR && nr!=SYS_close && self->cancel &&
	    self->canceldisable != PTHREAD_CANCEL_DISABLE)
		r = __cancel();
	return r;
}

static void _sigaddset(sigset_t *set, int sig)
{
	unsigned s = sig-1;
	set->__bits[s/8/sizeof *set->__bits] |= 1UL<<(s&8*sizeof *set->__bits-1);
}

static void cancel_handler(int sig, siginfo_t *si, void *ctx)
{
	pthread_t self = __pthread_self();
	ucontext_t *uc = ctx;

	a_barrier();
	if (!self->cancel || self->canceldisable == PTHREAD_CANCEL_DISABLE) return;

	if (self->cancelasync) {
		/* 非同期の取り消しはどこでも効く。generic と同じく、ここで直接 __cancel へ進む
		 * （pthread_exit は取り消しの掃除を順に呼んでスレッドを終えるので、ハンドラの中で
		 * 呼んでも掃除の並びは変わらない）。戻ってくることはない */
		_sigaddset(&uc->uc_sigmask, SIGCANCEL);
		pthread_sigmask(SIG_SETMASK, &uc->uc_sigmask, 0);
		__cancel();
	}

	/* deferred はここでは何もしない（→ 頭のコメント）。再送は配り手の輪から
	 * 抜けられなくなるのでしてはいけない */
}

void __testcancel()
{
	pthread_t self = __pthread_self();
	if (self->cancel && !self->canceldisable)
		__cancel();
}

static void init_cancellation()
{
	struct sigaction sa = {
		.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK,
		.sa_sigaction = cancel_handler
	};
	memset(&sa.sa_mask, -1, _NSIG/8);
	__libc_sigaction(SIGCANCEL, &sa, 0);
}

int pthread_cancel(pthread_t t)
{
	static int init;
	if (!init) {
		init_cancellation();
		init = 1;
	}
	a_store(&t->cancel, 1);
	if (t == pthread_self()) {
		if (t->canceldisable == PTHREAD_CANCEL_ENABLE && t->cancelasync)
			pthread_exit(PTHREAD_CANCELED);
		return 0;
	}
	return pthread_kill(t, SIGCANCEL);
}
