// Crash diagnostics for the PS4 build: on a fatal signal, write a backtrace to
// /data/streamio-probe/crash.log and the kernel log, then exit.
// Turn the addresses into source lines with:
//   addr2line -e build/probe-ps4/probe -f -p -C -a <addresses>
// Based on borealis' lib/platforms/ps4/crashlog.c, which credits
// https://gist.github.com/john-tornblom/943dc2e995f0fa0c9d2dc2f9d985daeb
// borealis is licensed under the Apache License 2.0; see LICENSE-borealis in this folder.
//
// The OpenOrbis signal headers carry Linux numbers (SIGBUS 7, SA_ONSTACK
// 0x08000000, a Linux stack_t), but the kernel is FreeBSD, so everything here uses
// FreeBSD values directly. Every thread gets an alternate signal stack (via
// --wrap=pthread_create) so a stack overflow can still be reported.

#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <orbis/libkernel.h>

#define MAX_FRAMES 32
#define ALT_STACK_SIZE (64 * 1024)

/* FreeBSD <sys/signal.h> */
#define BSD_SIGILL 4
#define BSD_SIGTRAP 5
#define BSD_SIGABRT 6
#define BSD_SIGEMT 7
#define BSD_SIGFPE 8
#define BSD_SIGBUS 10
#define BSD_SIGSEGV 11
#define BSD_SIGSYS 12
#define BSD_SIGPIPE 13
#define BSD_SA_ONSTACK 0x0001
#define BSD_SA_RESETHAND 0x0004
#define BSD_SA_SIGINFO 0x0040

struct bsd_stack
{
	void* ss_sp;
	size_t ss_size;
	int ss_flags;
};

typedef struct
{
	void* sp;
	void* pc;
} callframe_t;

/* SIGPIPE: writing to a socket the peer already closed. Asio can't suppress it on
 * PS4 (libc++'s __config undefines __FreeBSD__, so Asio skips SO_NOSIGPIPE, and
 * musl's MSG_NOSIGNAL is Linux's 0x4000, FreeBSD MSG_NBIO), and its default action
 * kills the process with nothing logged. Count it instead; the send gets EPIPE. */
volatile int streamio_sigpipe_count = 0;

static void on_sigpipe(int sig)
{
	(void)sig;
	streamio_sigpipe_count++;
}

/* set by the app to get thread-creation notes in its own log */
void (*streamio_crashlog_note)(char const* msg) = 0;

static void write_all(int fd, char const* s)
{
	size_t len = strlen(s);
	while (len > 0)
	{
		ssize_t const n = write(fd, s, len);
		if (n <= 0) return;
		s += n;
		len -= (size_t)n;
	}
}

static void fatal_signal(int sig, void* info, void* uctx)
{
	static char buf[4096];
	char line[160];
	callframe_t frames[MAX_FRAMES];
	unsigned int nb_frames = 0;
	(void)uctx;

	/* FreeBSD siginfo: si_signo, si_errno, si_code, si_pid, si_uid, si_status, si_addr */
	int const code = info ? ((int*)info)[2] : 0;
	void* const addr = info ? *(void**)((char*)info + 24) : 0;
	int on_stack = 0;

	memset(frames, 0, sizeof(frames));
	snprintf(buf, sizeof(buf), "[crashlog] fatal signal %d code %d fault address %p, handler stack near %p\n"
		"[crashlog] backtrace (module, offset):\n", sig, code, addr, (void*)&on_stack);
	sceKernelBacktraceSelf(frames, sizeof(frames), &nb_frames, 0);
	for (unsigned int i = 0; i < nb_frames; i++)
	{
		OrbisKernelVirtualQueryInfo vq;
		memset(&vq, 0, sizeof(vq));
		sceKernelVirtualQuery(frames[i].pc, 0, &vq, sizeof(vq));
		snprintf(line, sizeof(line), "[crashlog]  #%02u %32s 0x%lx  sp %p\n", i + 1, vq.name,
			(unsigned long)((char*)frames[i].pc - (char*)vq.unk01 - 1), frames[i].sp);
		strncat(buf, line, sizeof(buf) - strlen(buf) - 1);
	}

	sceKernelDebugOutText(0, buf);
	int const fd = open("/data/streamio-probe/crash.log", O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0)
	{
		write_all(fd, buf);
		close(fd);
	}
	_exit(1);
}

static void install_alt_stack(void)
{
	struct bsd_stack ss;
	ss.ss_sp = malloc(ALT_STACK_SIZE);
	ss.ss_size = ALT_STACK_SIZE;
	ss.ss_flags = 0;
	if (ss.ss_sp) sigaltstack((stack_t const*)&ss, 0);
}

static void __attribute__((constructor)) install_crash_handlers(void)
{
	static int const sigs[] = {BSD_SIGILL, BSD_SIGTRAP, BSD_SIGABRT, BSD_SIGEMT, BSD_SIGFPE,
		BSD_SIGBUS, BSD_SIGSEGV, BSD_SIGSYS};
	install_alt_stack();
	for (unsigned i = 0; i < sizeof(sigs) / sizeof(sigs[0]); i++)
	{
		struct sigaction sa;
		memset(&sa, 0, sizeof(sa));
		/* the header's union member is sa_handler; the kernel calls it with siginfo */
		sa.sa_handler = (void (*)(int))fatal_signal;
		sa.sa_flags = BSD_SA_ONSTACK | BSD_SA_RESETHAND | BSD_SA_SIGINFO;
		sigaction(sigs[i], &sa, 0);
	}

	struct sigaction pipe_sa;
	memset(&pipe_sa, 0, sizeof(pipe_sa));
	pipe_sa.sa_handler = on_sigpipe;
	pipe_sa.sa_flags = BSD_SA_ONSTACK;
	sigaction(BSD_SIGPIPE, &pipe_sa, 0);
}

/* ---- every new thread gets an alternate signal stack ---- */

int __real_pthread_create(pthread_t* t, pthread_attr_t const* attr, void* (*fn)(void*), void* arg);

struct start_info
{
	void* (*fn)(void*);
	void* arg;
};

static void* thread_trampoline(void* p)
{
	struct start_info si = *(struct start_info*)p;
	free(p);
	install_alt_stack();
	return si.fn(si.arg);
}

int __wrap_pthread_create(pthread_t* t, pthread_attr_t const* attr, void* (*fn)(void*), void* arg)
{
	size_t stack = 0;
	if (attr)
		pthread_attr_getstacksize(attr, &stack);
	else
	{
		pthread_attr_t a;
		if (pthread_attr_init(&a) == 0)
		{
			pthread_attr_getstacksize(&a, &stack);
			pthread_attr_destroy(&a);
		}
	}

	struct start_info* si = malloc(sizeof(*si));
	if (!si) return __real_pthread_create(t, attr, fn, arg);
	si->fn = fn;
	si->arg = arg;
	int const r = __real_pthread_create(t, attr, thread_trampoline, si);
	if (r != 0) free(si);

	if (streamio_crashlog_note)
	{
		char msg[128];
		snprintf(msg, sizeof(msg), "thread created (%s attr), stack %zu KB, result %d",
			attr ? "custom" : "default", stack / 1024, r);
		streamio_crashlog_note(msg);
	}
	return r;
}
