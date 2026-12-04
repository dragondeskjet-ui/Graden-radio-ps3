#include <stdio.h>
#include <stdarg.h>
#include <ppu-lv2.h>
#include <sys/systime.h>
#include <sys/mutex.h>
#include <sys/file.h>
#include <string.h>
#include <sys/thread.h>
#include <unistd.h>
#include "log.h"
volatile int rg_stage = 0; volatile unsigned rg_wd_frame = 0;
#define LOG_FILE "/dev_hdd0/game/RGDN00001/USRDIR/debug.log"

/* lv2 syscall 352: sys_memory_get_user_memory_size */
struct MemInfo { u32 total; u32 avail; } __attribute__((aligned(8)));
static s32 mem_info(MemInfo *m) { lv2syscall1(352, (u64)m); return_to_user_prog(s32); }

static sys_mutex_t mtx; static int mtx_ok = 0;
static sys_ppu_thread_t wd_th; static int wd_started = 0; static volatile int wd_quit = 0;

void rg_log_reset()
{
	if (!mtx_ok) {
		sys_mutex_attr_t a; memset(&a, 0, sizeof a);
		a.attr_protocol = SYS_MUTEX_PROTOCOL_FIFO; a.attr_recursive = SYS_MUTEX_ATTR_NOT_RECURSIVE;
		a.attr_pshared = SYS_MUTEX_ATTR_NOT_PSHARED; a.attr_adaptive = SYS_MUTEX_ATTR_NOT_ADAPTIVE;
		mtx_ok = sysMutexCreate(&mtx, &a) == 0;
	}
	s32 fd = -1;
	if (sysLv2FsOpen(LOG_FILE, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_TRUNC, &fd, 0666, NULL, 0) == 0)
		sysLv2FsClose(fd);
}
void rg_log(const char *fmt, ...)
{
	if (mtx_ok) sysMutexLock(mtx, 0);
	static u64 t0 = 0; u64 s, ns; sysGetCurrentTime(&s, &ns); u64 ms = s * 1000 + ns / 1000000; if (!t0) t0 = ms;
	MemInfo mi = { 0, 0 }; mem_info(&mi);
	char buf[512];
	int pos = snprintf(buf, sizeof buf, "[%5u.%02us free %3uMB] ", (unsigned)((ms - t0) / 1000), (unsigned)((ms - t0) % 1000 / 10), (unsigned)(mi.avail >> 20));
	if (pos < 0) pos = 0;
	if (pos < (int)sizeof(buf) - 2) {
		va_list ap; va_start(ap, fmt);
		int n = vsnprintf(buf + pos, sizeof(buf) - pos - 1, fmt, ap);
		va_end(ap);
		if (n > 0) pos += (n < (int)sizeof(buf) - pos - 1) ? n : (int)sizeof(buf) - pos - 2;
	}
	if (pos >= (int)sizeof(buf) - 1) pos = (int)sizeof(buf) - 2;
	buf[pos++] = '\n';
	s32 fd = -1;
	if (sysLv2FsOpen(LOG_FILE, SYS_O_WRONLY | SYS_O_CREAT | SYS_O_APPEND, &fd, 0666, NULL, 0) == 0) {
		u64 wr = 0;
		sysLv2FsWrite(fd, buf, (u64)pos, &wr);
		sysLv2FsFsync(fd);
		sysLv2FsClose(fd);
	}
	if (mtx_ok) sysMutexUnlock(mtx);
}

static void wd_entry(void *)
{
	unsigned last = 0xFFFFFFFFu; int same = 0, ticks = 0;
	while (!wd_quit) {
		usleep(200000);
		if (wd_quit) break;
		if (++ticks < 5) continue;
		ticks = 0;
		unsigned f = rg_wd_frame;
		if (f == last) { if (++same <= 6 || same % 10 == 0) rg_log("WATCHDOG: main stuck %ds at stage %d (frame %u)", same, rg_stage, f); }
		else { if (same) rg_log("WATCHDOG: main resumed at stage %d", rg_stage); same = 0; }
		last = f;
	}
	sysThreadExit(0);
}
void rg_watchdog_start()
{
	wd_quit = 0;
	if (!wd_started && sysThreadCreate(&wd_th, wd_entry, NULL, 900, 0x4000, THREAD_JOINABLE, (char *)"rg_wd") == 0)
		wd_started = 1;
}
void rg_watchdog_stop()
{
	if (!wd_started) return;
	wd_quit = 1;
	u64 r = 0; sysThreadJoin(wd_th, &r);
	wd_started = 0;
}
