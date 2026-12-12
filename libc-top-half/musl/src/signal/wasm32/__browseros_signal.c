/* BrowserOS: シグナルの配り手。Linux のカーネルは syscall から戻るところでハンドラのフレームを積んで飛ばすが、
 * wasm の積み重なりはカーネルから触れない。そこで積まれたシグナルがあると分かったところで
 * （→ src/internal/wasm32/syscall.c の戻り値の上の 32 ビット）、カーネルの browseros_sigdeliver
 * （この OS が足した 1024 番）で配るシグナルとハンドラのあいだのマスクを受け取ってハンドラを呼び、
 * rt_sigreturn(2) でマスクを戻す。既定の動作（終わる・止まる）と無視はカーネルが済ませる。
 * 古いプログラムの道では、ランタイムが syscall から戻るところで __browseros_signal の export を呼ぶ
 * （→ @progate/browser-wasi の signals.ts）。その呼び出し口は __wasi__ の組にだけ残す */

#include <signal.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>
#include "syscall.h"

#define SYS_browseros_sigdeliver 1024
#define HANDLER_BIT 0x80000000U

/* browseros_sigdeliver が書くフレーム（→ browser-os の src/wasi/linux/signals.ts）。3 つ目の引数にフレームの
 * 大きさを渡したときだけ、カーネルは後ろの欄まで書く。小さいフレームを渡す古い libc の後ろを上書きしないためである */
struct frame {
	int32_t sig;
	uint32_t handler;
	int32_t flags;
	int32_t code;
	int32_t pid;
	uint32_t uid;
	uint64_t oldmask;
	int32_t status;
	int32_t pad;
	int32_t si_errno;
	int32_t pad2;
	/* sigaltstack(2) で登録した領域。alt_use は SA_ONSTACK のハンドラなら 1。alt_flags はいまの SP から見た
	 * SS_ONSTACK / SS_DISABLE で、カーネルは第 4 引数の __stack_pointer から決める */
	uint32_t alt_sp;
	uint32_t alt_size;
	int32_t alt_flags;
	int32_t alt_use;
	/* SA_SIGINFO の ucontext.uc_stack.ss_flags。配信用の alt_flags（SS_ONSTACK の動的な判定）ではなく、
	 * Linux が ucontext に残す sigaltstack(2) へ入れた登録時の旗 */
	int32_t uc_flags;
	int32_t pad3;
};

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

/* ハンドラを呼ぶ直前に linear memory のスタックを差し替える。wasm の制御の積み重なりは linear memory に無いので、
 * 戻り先はこの関数に残る。noinline は、差し替えと呼び出しが配り手の大きなフレームへ畳み込まれないようにするため */
__attribute__((noinline))
static void invoke_handler(uintptr_t target, int use_siginfo, uintptr_t handler, int sig, siginfo_t *info, ucontext_t *uc)
{
	uintptr_t old = stack_pointer();
	if (target) set_stack_pointer(target);
	if (use_siginfo) ((void (*)(int, siginfo_t *, void *))handler)(sig, info, uc);
	else ((void (*)(int))handler)(sig);
	if (target) set_stack_pointer(old);
}

/* ハンドラをどの linear memory のスタックで呼ぶか。Linux の sigsp は、SA_ONSTACK で代わりのスタックの外に居るときだけ
 * 登録した頭へ移し、それ以外はいまの SP をそのまま使う。したがって代わりのスタックの上で SA_ONSTACK でないシグナルを
 * 受けた入れ子のハンドラも代わりのスタックに積まれ、そこから SA_ONSTACK のものを呼んでも頭へは戻らない */
static uintptr_t handler_stack(const struct frame *frame)
{
	if (frame->alt_use && !(frame->alt_flags & SS_ONSTACK))
		return (uintptr_t)(frame->alt_sp + frame->alt_size) & ~(uintptr_t)15;
	return 0;
}

/* 戻り値は、EINTR で終わった syscall をやり直してよいか（走らせたハンドラがすべて SA_RESTART を持っていたか）。
 * libc.so の道ではカーネルがハンドラの動作を持っているので、この返り値は古い道だけが読む */
__attribute__((__visibility__("hidden")))
int __browseros_deliver_signals(int hint)
{
	int saved = errno;
	int restart = 1;
	struct frame frame;
	for (;;) {
		memset(&frame, 0, sizeof frame);
		if (__syscall(SYS_browseros_sigdeliver, hint, &frame, sizeof frame, stack_pointer()) <= 0) break;
		hint = 0;
		uintptr_t handler = frame.handler & ~HANDLER_BIT;
		siginfo_t info;
		ucontext_t uc;
		memset(&info, 0, sizeof info);
		memset(&uc, 0, sizeof uc);
		info.si_signo = frame.sig;
		info.si_errno = frame.si_errno;
		info.si_code = frame.code;
		info.si_pid = frame.pid;
		info.si_uid = frame.uid;
		info.si_status = frame.status;
		memcpy(&uc.uc_sigmask, &frame.oldmask, sizeof frame.oldmask);
		uc.uc_stack.ss_sp = (void *)(uintptr_t)frame.alt_sp;
		uc.uc_stack.ss_size = frame.alt_size;
		uc.uc_stack.ss_flags = frame.uc_flags;
		uintptr_t target = handler_stack(&frame);
		invoke_handler(target, frame.flags & SA_SIGINFO, handler, frame.sig, &info, &uc);
		if (!(frame.flags & SA_RESTART)) restart = 0;
		__syscall(SYS_rt_sigreturn, &frame);
	}
	errno = saved;
	return restart;
}

#ifdef __wasi__
/* 古いプログラムの道の受け口（→ 頭のコメント）。どのプログラムにも残す */
__attribute__((__export_name__("__browseros_signal")))
int __browseros_signal(int hint)
{
	return __browseros_deliver_signals(hint);
}
#endif
