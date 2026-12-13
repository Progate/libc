/* BrowserOS: すべての syscall はここから、カーネルの Linux の syscall の入口 browser_os_linux.syscall を呼ぶ
 * （→ @progate/browser-os の src/wasi/linux/）。番号・引数・戻り値は riscv32 の Linux のもの。
 *
 * wasm の作りのために、ここで 2 つだけ受け渡しを整える。
 *
 * - rt_sigaction: wasm の関数ポインタは関数の表の番号で、表の 1 番は SIG_IGN（1）と重なりうる。カーネルへは
 *   ハンドラの番号に最上位のビットを立てて渡し、受け取った古い動作からは外す。
 * - fork の形の clone（CLONE_VM なし）: wasm は自分のスタックを写せないので、カーネルは asyncify で書き出した
 *   呼び出しの積み重なりから親と子を巻き直す。書き出し先は使わない tls の引数で渡す（-lbrowseros-fork が持つ。
 *   無ければ ENOSYS）。巻き直しでは関数の頭が飛ばされ、子の __stack_pointer は初めの値になるので、呼ぶ前の
 *   値へ書き戻す。スレッド版では TLS も当て直す（→ `restore_tls`）。 */

#include <stdint.h>
#include <signal.h>
#include <string.h>
#include <errno.h>
#include "syscall.h"
#include "ksigaction.h"
#include "pthread_impl.h"

__attribute__((__import_module__("browser_os_linux"), __import_name__("syscall")))
int64_t __browseros_linux_syscall(int32_t, int64_t, int64_t, int64_t, int64_t, int64_t, int64_t);

#ifdef __wasi__
/* シグナルの受け口（→ src/signal/wasm32/__browseros_signal.c）。ランタイムが export を呼ぶので、どのプログラムにも残す。
 * libc.so の道ではシグナルは syscall の戻り値の上の 32 ビットで届く（→ spec.md の 9）のでこの入り口は持たない */
int __browseros_signal(int);
__attribute__((__used__)) static int (*const keep_signal_entry)(int) = __browseros_signal;
#else
/* 積まれたシグナルの配り手（→ src/signal/wasm32/__browseros_signal.c） */
__attribute__((__visibility__("hidden"))) int __browseros_deliver_signals(int);
#endif

/* -lbrowseros-fork が持つ asyncify の書き出し先（→ src/process/wasm32/fork_data.c） */
extern __attribute__((__weak__)) void *__browseros_fork_data(void);

#define HANDLER_BIT 0x80000000UL
/* 戻り値の上の 32 ビットに立つ「SA_RESTART でもやり直さない」の印（→ @progate/browser-os の
 * src/process/signal-channel.ts の NO_RESTART）。タイムアウト（SO_RCVTIMEO・SO_SNDTIMEO）のあるソケットの
 * 待ちが切られたときに立つ。Linux はそれを -ERESTARTSYS ではなく -EINTR で返す（`sock_intr_errno`。signal(7)） */
#define NO_RESTART_BIT (1ULL << 33)
#define CLONE_VM 0x00000100

static unsigned long encode(unsigned long handler)
{
	return handler <= 1 ? handler : handler | HANDLER_BIT;
}

static unsigned long decode(unsigned long handler)
{
	return handler <= 1 ? handler : handler & ~HANDLER_BIT;
}

static inline uintptr_t stack_pointer(void)
{
	uintptr_t sp;
	__asm__ volatile(".globaltype __stack_pointer, i32\n"
	                 "global.get __stack_pointer\n"
	                 "local.set %0\n" : "=r"(sp));
	return sp;
}

static inline void set_stack_pointer(uintptr_t sp)
{
	__asm__ volatile(".globaltype __stack_pointer, i32\n"
	                 "local.get %0\n"
	                 "global.set __stack_pointer\n" : : "r"(sp));
}

#ifdef _REENTRANT
void __wasm_init_tls(void *);

/* fork の子の TLS を、呼んだスレッドの区画に当て直す。
 *
 * fork(2) の子に残るのは呼んだスレッドで、カーネルはそれを子の主スレッドとして新しいインスタンスで巻き直す。
 * 巻き直しでは関数の頭が飛ばされるので、インスタンスごとに持つ 2 つが起動のときのままになる。
 *
 * - __tls_base。主スレッド以外から fork した子では、主スレッドの区画を指している
 * - TLS の番地を差す GOT.data エントリ（__tls_base + offset への再配置）。wasm32-linux-musl はスレッドローカル変数の
 *   番地をここから読むが、当てるのは __wasm_init_tls だけで、起動のとき（__init_tls.c の static_init_tls）に走る。
 *   当て直さないと、子のスレッドローカル変数（__pthread_self() や errno）はどれも 0 番地の近くを指す
 *
 * __wasm_init_tls は __tls_base を置き、GOT を当て直すが、区画を .tdata の初めの値で潰すので、親から写った中身を
 * 控えて戻す */
static void restore_tls(void *base)
{
	size_t size = __builtin_wasm_tls_size();
	unsigned char saved[size];
	memcpy(saved, base, size);
	__wasm_init_tls(base);
	memcpy(base, saved, size);
}
#endif

#ifndef __wasi__
/* cp syscall の中に居る間立つ印（→ src/thread/wasm32/syscall_cp.c） */
extern hidden _Thread_local int __browseros_cancel_cp;

/* やり直しを止める取り消しか: cp syscall の中で、処理されていない cancel が来ている。
 * cancel disable なら cp syscall はこの道を通らない（__syscall_cp_c が素通しにする）ので、
 * ここに来るときは enable。ハンドラの中で変えられているかもしれないので確かめ直す */
static int cancel_in_cp(void)
{
	pthread_t self = __pthread_self();
	return __browseros_cancel_cp && self->cancel
	    && self->canceldisable != PTHREAD_CANCEL_DISABLE;
}

/* Linux が SA_RESTART でやり直す syscall（signal(7)「Interruption of system calls」。
 * riscv32 の Linux の番号。poll・nanosleep・futex はやり直さないので入っていない） */
static int restartable(long n)
{
	switch (n) {
	case 63:  /* read */
	case 64:  /* write */
	case 65:  /* readv */
	case 66:  /* writev */
	case 29:  /* ioctl */
	case 56:  /* openat */
	case 95:  /* waitid */
	case 32:  /* flock */
	case 25:  /* fcntl64（F_SETLKW） */
	case 242: /* accept4 */
	case 207: /* recvfrom */
	case 212: /* recvmsg */
	case 206: /* sendto */
	case 211: /* sendmsg */
	case 116: /* syslog */
		return 1;
	}
	return 0;
}
#endif

static long call(long n, long a, long b, long c, long d, long e, long f)
{
	for (;;) {
		/* 数はどれも 32 ビットの long。カーネルは下の 32 ビットを読む */
		int64_t r = __browseros_linux_syscall(n, a, b, c, d, e, f);
#ifndef __wasi__
		/* シグナルが積まれているときは上の 32 ビットが立つ（→ spec.md の 9）。下の 32 ビットを結果として
		 * 返す前にハンドラを走らせる。syscall を呼ばずに回り続ける間は届かないので、既定の動作と
		 * SIGKILL・SIGSTOP はカーネルが届ける。
		 *
		 * 配る側（`__browseros_deliver_signals`）が呼ぶ browseros_sigdeliver と rt_sigreturn はこの検査を
		 * 外す。配るものがまだ残っているとこれらの戻り値にも上の 32 ビットが立つので、検査すると
		 * `__browseros_deliver_signals` が自分の syscall で再帰的に呼ばれ続け、ブロックされた保留がある間は
		 * 終わらない。 */
		if (n != 1024 /* SYS_browseros_sigdeliver */ && n != SYS_rt_sigreturn &&
		    (uint64_t)r >> 32) {
			int restart = __browseros_deliver_signals(0);
			/* -EINTR で終わり、走らせたハンドラがすべて SA_RESTART で、Linux がやり直す
			 * syscall ならやり直す（カーネルの ERESTARTSYS と同じ。Linux はハンドラから
			 * 戻ってからやり直すので、ハンドラは先に走っている）。ただし cp syscall の
			 * 中で cancel が来ているならやり直さない。やり直すと -EINTR が
			 * __syscall_cp_c に届かず、取り消しに進めない（Linux は PC を __cp_cancel へ
			 * 書き換えて再開を止めるが、wasm にはそれが無い）。カーネルがやり直さない印を立てた
			 * -EINTR（タイムアウトのあるソケットの待ち）もやり直さない */
			if ((long)r == -EINTR && !((uint64_t)r & NO_RESTART_BIT) && restart && restartable(n) && !cancel_in_cp())
				continue;
		}
#endif
		return (long)r;
	}
}

long __browseros_syscall(long n, long a, long b, long c, long d, long e, long f)
{
	if (n == SYS_rt_sigaction) {
		struct k_sigaction ksa, *old = (void *)c;
		if (b) {
			memcpy(&ksa, (void *)b, sizeof ksa);
			ksa.handler = (void (*)(int))encode((unsigned long)ksa.handler);
			b = (long)&ksa;
		}
		long r = call(n, a, b, c, d, e, f);
		if (r == 0 && old) old->handler = (void (*)(int))decode((unsigned long)old->handler);
		return r;
	}
	if (n == SYS_clone && !(a & CLONE_VM)) {
		void *data = __browseros_fork_data ? __browseros_fork_data() : 0;
		if (!data) return -ENOSYS;
		uintptr_t sp = stack_pointer();
#ifdef _REENTRANT
		void *tls = __builtin_wasm_tls_base();
#endif
		long r = call(n, a, b, c, (long)data, e, f);
		if (r == 0) {
			set_stack_pointer(sp);
#ifdef _REENTRANT
			restore_tls(tls);
#endif
		}
		return r;
	}
	return call(n, a, b, c, d, e, f);
}
