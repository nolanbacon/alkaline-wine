/*
 * alkaline-wine: runs 64-bit Windows console programs on AlkalineOS.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WIN __attribute__((ms_abi))     /* how Windows code calls and is called */
typedef __builtin_ms_va_list win_va;
typedef uint16_t wchar;                 /* -fshort-wchar makes L"" the same */
typedef void *HANDLE;
#define INVALID_HANDLE ((HANDLE)-1)

/* ---- AlkalineOS (sys.c). Failures are negative errno values. ------------- */

#define PATH_MAX 256
#define NAME_MAX 63
enum { ENOENT = 2, EIO = 5, EBADF = 9, ENOMEM = 12, EACCES = 13, EBUSY = 16, EEXIST = 17, ENOTDIR = 20, EISDIR = 21,
       EINVAL = 22, EMFILE = 24, ENOSPC = 28, ERANGE = 34, ENOTEMPTY = 39 };
enum { O_RDONLY = 0, O_WRONLY = 1, O_RDWR = 2, O_CREAT = 0x40, O_TRUNC = 0x200, O_APPEND = 0x400 };
enum { SEEK_SET, SEEK_CUR, SEEK_END };
enum { TYPE_FILE = 1, TYPE_DIR = 2 };

struct sys_stat { uint32_t type, size; };
struct sys_dirent { char name[NAME_MAX + 1]; uint32_t type, size; };
struct sys_time { uint32_t year, month, day, hour, minute, second; };

_Noreturn void sys_exit(int code);
int   sys_read(int fd, void *buf, size_t n);
int   sys_write(int fd, const void *buf, size_t n);
int   sys_open(const char *path, int flags);
int   sys_close(int fd);
int   sys_seek(int fd, int64_t offset, int whence);
int   sys_stat(const char *path, struct sys_stat *st);
int   sys_readdir(const char *path, uint32_t index, struct sys_dirent *d);     /* 1, or 0 at the end */
int   sys_mkdir(const char *path);
int   sys_unlink(const char *path);
int   sys_chdir(const char *path);
int   sys_getcwd(char *buf, size_t size);
int   sys_getpid(void);
void  sys_sleep(uint32_t ms);
uint32_t sys_uptime(void);
int   sys_time(struct sys_time *t);
void *sys_sbrk(intptr_t n);             /* NULL on failure */
int   sys_thread(void *base);
bool  sys_isatty(int fd);
int   sys_getkey(void);
bool  sys_kbhit(void);
void  sys_console_size(int *cols, int *rows);
bool  sys_meminfo(uint64_t *total, uint64_t *available);

/* ---- helpers (util.c) ---------------------------------------------------- */

void  *memcpy(void *d, const void *s, size_t n);
void  *memmove(void *d, const void *s, size_t n);
void  *memset(void *d, int c, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t str_len(const char *s);
int    str_cmp(const char *a, const char *b);
int    str_icmp(const char *a, const char *b);
size_t wstr_len(const wchar *s);
int    lower(int c);

/* Text goes in and out as UTF-8 and UTF-16. Both return how much there is, writing at most max. */
size_t to_utf8(char *out, size_t max, const wchar *s, size_t n);
size_t to_wide(wchar *out, size_t max, const char *s, size_t n);
char  *utf8_of(const wchar *s);         /* a new string; NULL stays NULL */
wchar *wide_of(const char *s);

void *mem_alloc(size_t n);              /* 16-byte aligned; NULL on failure */
void *mem_zalloc(size_t n);
void *mem_realloc(void *p, size_t n);
void  mem_free(void *p);
size_t mem_size(void *p);
void *pages_alloc(size_t n);            /* zeroed, 64 KiB aligned */
bool  pages_free(void *p);
bool  pages_find(void *p, uintptr_t *base, size_t *size);

/* A Windows path, as AlkalineOS knows it: C:\Dir\FILE -> /dir/file, whatever its case. */
bool  path_in(char out[PATH_MAX], const char *win);
/* The other way, always absolute: /dir/file -> C:\dir\file */
void  path_out(char *out, size_t max, const char *path);
bool  path_absolute(char out[PATH_MAX], const char *path);
bool  wildcard(const char *pattern, const char *name);
int   copy_file(const char *from, const char *to);

_Noreturn void die(const char *format, ...);    /* "wine: ..." and exit; knows %s, %x and %d */

/* ---- printf and scanf for Windows' argument lists (format.c) -------------- */

struct sink {
    void (*put)(struct sink *s, const char *text, size_t n);
    void  *to;
    size_t room, count;
};
enum { FMT_WIDE = 1, FMT_SHORT_EXP = 2 };       /* %s means wide text; e+05 rather than e+005 */
int format(struct sink *s, int flags, const char *f, win_va args);

struct source {
    int  (*get)(struct source *s);      /* -1 at the end */
    void (*unget)(struct source *s, int c);
    void  *from;
    int    count;
};
int scan(struct source *s, bool wide, const char *f, win_va args);
double parse_double(const char *s, char **end);

/* ---- the program being run (loader.c) ------------------------------------- */

struct module {
    uint8_t *base;
    size_t   size;
    uint64_t entry;
    char     path[PATH_MAX];            /* the way AlkalineOS writes it */
};
extern struct module program;
extern int     arg_count;
extern char  **arg_values;
extern wchar **warg_values;
extern char   *command_line;
extern wchar  *wcommand_line;
extern uint64_t stack_low, stack_high;

struct function { const char *name; const void *address; };
extern const struct function kernel32_functions[], crt_functions[], math_functions[];   /* end with a NULL name */
const void *find_function(const char *name);
bool is_builtin_dll(const char *name);

/* Thread data, where Windows programs look for it: GS points here. */
struct teb {
    void    *exception_list, *stack_base, *stack_limit, *subsystem, *fiber, *user;
    struct teb *self;                   /* 0x30 */
    void    *environment;
    uint64_t process_id, thread_id;     /* 0x40 */
    void    *rpc;
    void   **tls;                       /* 0x58: __declspec(thread) */
    void    *peb;                       /* 0x60 */
    uint32_t last_error;                /* 0x68 */
    uint8_t  rest[0x1480 - 0x6C];
    void    *tls_slots[64];             /* 0x1480 */
    uint8_t  more[0x800];
};
extern struct teb teb;
#define last_error (teb.last_error)
void set_error(int err);                /* from an errno value */
_Noreturn void quit(int code);          /* flush, run exit handlers, tell the program, exit */
void crt_flush_all(void);

/* environment (kernel32.c), "NAME=value" */
extern char **environment;
extern int    environment_count;
const char *env_get(const char *name);
bool env_set(const char *name, const char *value);      /* NULL removes it */

/* setjmp.S */
WIN int  win_setjmp(void *buffer, void *frame);
WIN _Noreturn void win_longjmp(void *buffer, int value);
