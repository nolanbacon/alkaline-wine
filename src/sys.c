/*
 * System calls: number in rax, arguments in rdi, rsi, rdx, then int $0x80.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "wine.h"

enum { EXIT = 0, READ = 1, WRITE = 2, OPEN = 3, CLOSE = 4, SLEEP = 5, GETPID = 6, SBRK = 7, UPTIME = 8, CHDIR = 12,
       GETCWD = 13, STAT = 14, READDIR = 15, MKDIR = 16, UNLINK = 17, MEMINFO = 20, CONSOLE = 22, TIME = 26, SEEK = 33,
       THREAD = 34 };
enum { CONSOLE_GETKEY = 5, CONSOLE_GET_SIZE = 7, CONSOLE_POLLEVENT = 9, CONSOLE_ISATTY = 10 };

static long call(long n, long a, long b, long c)
{
    long r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c) : "memory");
    return r;
}

_Noreturn void sys_exit(int code) { for (;;) call(EXIT, code, 0, 0); }
int sys_read(int fd, void *buf, size_t n) { return call(READ, fd, (long)buf, n); }
int sys_open(const char *path, int flags) { return call(OPEN, (long)path, flags, 0); }
int sys_close(int fd) { return call(CLOSE, fd, 0, 0); }
int sys_seek(int fd, int64_t offset, int whence) { return call(SEEK, fd, offset, whence); }
int sys_stat(const char *path, struct sys_stat *st) { return call(STAT, (long)path, (long)st, 0); }
int sys_readdir(const char *path, uint32_t i, struct sys_dirent *d) { return call(READDIR, (long)path, i, (long)d); }
int sys_mkdir(const char *path) { return call(MKDIR, (long)path, 0, 0); }
int sys_unlink(const char *path) { return call(UNLINK, (long)path, 0, 0); }
int sys_chdir(const char *path) { return call(CHDIR, (long)path, 0, 0); }
int sys_getcwd(char *buf, size_t size) { return call(GETCWD, (long)buf, size, 0); }
int sys_getpid(void) { return call(GETPID, 0, 0, 0); }
void sys_sleep(uint32_t ms) { call(SLEEP, ms, 0, 0); }
uint32_t sys_uptime(void) { return call(UPTIME, 0, 0, 0); }
int sys_time(struct sys_time *t) { return call(TIME, (long)t, 0, 0); }
int sys_thread(void *base) { return call(THREAD, (long)base, 0, 0); }
bool sys_isatty(int fd) { return call(CONSOLE, CONSOLE_ISATTY, fd, 0) == 1; }

int sys_write(int fd, const void *buf, size_t n)
{
    size_t done = 0;
    while (done < n) {
        int r = call(WRITE, fd, (long)((const char *)buf + done), n - done);
        if (r <= 0)
            return done ? (int)done : r;
        done += r;
    }
    return done;
}

void *sys_sbrk(intptr_t n)
{
    long r = call(SBRK, n, 0, 0);
    return r < 0 && r >= -4095 ? NULL : (void *)r;
}

struct event { uint32_t type, key; int32_t x, y, dx, dy; uint32_t buttons; };
static int waiting_key;                 /* one that sys_kbhit found */

bool sys_kbhit(void)
{
    struct event e;
    while (!waiting_key && call(CONSOLE, CONSOLE_POLLEVENT, (long)&e, 0) == 1)
        if (e.type == 1)
            waiting_key = e.key;
    return waiting_key;
}

int sys_getkey(void)
{
    int k = waiting_key;
    waiting_key = 0;
    return k ? k : (int)call(CONSOLE, CONSOLE_GETKEY, 0, 0);
}

void sys_console_size(int *cols, int *rows)
{
    int r = call(CONSOLE, CONSOLE_GET_SIZE, 0, 0);
    *cols = r > 0 ? r & 0xFFFF : 80;
    *rows = r > 0 ? r >> 16 : 25;
}

bool sys_meminfo(uint64_t *total, uint64_t *available)
{
    struct { uint32_t total, available; uint64_t kernel[2]; uint32_t heap[6]; } m;     /* in 4 KiB frames */
    if (call(MEMINFO, (long)&m, 0, 0) < 0)
        return false;
    *total = m.total * 4096ull;
    *available = m.available * 4096ull;
    return true;
}
