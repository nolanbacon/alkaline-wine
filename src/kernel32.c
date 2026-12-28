/*
 * What Windows programs get from kernel32.dll: files, memory, the console,
 * time and the odds and ends that C libraries ask for as they start.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "wine.h"

typedef int BOOL;
typedef uint32_t DWORD;

enum { E_FILE = 2, E_PATH = 3, E_HANDLES = 4, E_ACCESS = 5, E_HANDLE = 6, E_MEMORY = 8, E_NO_MORE = 18, E_UNSUPPORTED = 50,
       E_EXISTS = 80, E_PARAMETER = 87, E_BUFFER = 122, E_NAME = 123, E_MODULE = 126, E_PROC = 127, E_NOT_EMPTY = 145,
       E_ALREADY = 183, E_ENVVAR = 203, E_DATA = 234, E_FULL = 112, E_TRANSLATION = 1113 };

void set_error(int err)
{
    err = err < 0 ? -err : err;
    last_error = err == ENOENT ? E_FILE : err == ENOTDIR ? E_PATH : err == EMFILE ? E_HANDLES : err == EACCES || err == EISDIR ||
                 err == EBUSY ? E_ACCESS : err == EBADF ? E_HANDLE : err == ENOMEM ? E_MEMORY : err == EEXIST ? E_ALREADY :
                 err == ENOTEMPTY ? E_NOT_EMPTY : err == ENOSPC ? E_FULL : err == EINVAL ? E_PARAMETER : 31;
}

static BOOL fail(DWORD e) { last_error = e; return 0; }
static BOOL result(int r) { if (r < 0) set_error(r); return r >= 0; }

/* Copy text out the way most of these functions do: the length, or the size it needs. */
static DWORD give(char *out, DWORD max, const char *s)
{
    size_t n = str_len(s);
    if (n + 1 > max) {
        last_error = E_BUFFER;
        return n + 1;
    }
    memcpy(out, s, n + 1);
    return n;
}

static DWORD give_wide(wchar *out, DWORD max, const char *s)
{
    size_t n = to_wide(NULL, 0, s, str_len(s));
    if (n + 1 > max) {
        last_error = E_BUFFER;
        return n + 1;
    }
    to_wide(out, n, s, str_len(s));
    out[n] = 0;
    return n;
}

/* Run something that takes char * on a wide string. */
#define WITH(name, wide, call) ({ char *name = utf8_of(wide); __auto_type r_ = (call); mem_free(name); r_; })

/* ---- handles ------------------------------------------------------------- */

enum kind { FREE, FILE_H, NOTHING_H, FIND_H, HEAP_H };
static struct handle {
    enum kind kind;
    int       fd;
    uint32_t  next;                     /* FIND_H */
    char      path[PATH_MAX], pattern[NAME_MAX + 1];
    bool      append, delete;
} handles[64] = { { .kind = FILE_H, .fd = 0 }, { .kind = FILE_H, .fd = 1 }, { .kind = FILE_H, .fd = 2 } };
#define HANDLES (int)(sizeof(handles) / sizeof(handles[0]))
static HANDLE std[3] = { (HANDLE)0x100, (HANDLE)0x104, (HANDLE)0x108 };

static HANDLE handle_of(struct handle *h) { return (HANDLE)(0x100 + 4 * (h - handles)); }

static struct handle *lookup(HANDLE v, enum kind kind)
{
    uintptr_t i = ((uintptr_t)v - 0x100) / 4;
    struct handle *h = (uintptr_t)v % 4 == 0 && i < (uintptr_t)HANDLES ? &handles[i] : NULL;
    if (h && (h->kind == kind || (kind == FILE_H && h->kind == NOTHING_H)))
        return h;
    last_error = E_HANDLE;
    return NULL;
}

static struct handle *new_handle(enum kind kind)
{
    for (int i = 3; i < HANDLES; i++) {
        if (handles[i].kind == FREE) {
            memset(&handles[i], 0, sizeof(handles[i]));
            handles[i].kind = kind;
            return &handles[i];
        }
    }
    last_error = E_HANDLES;
    return NULL;
}

/* For the C library: a handle for a file descriptor, and back */
HANDLE handle_for_fd(int fd)
{
    for (int i = 0; i < HANDLES; i++)
        if (handles[i].kind == FILE_H && handles[i].fd == fd)
            return handle_of(&handles[i]);
    struct handle *h = new_handle(FILE_H);
    if (!h)
        return INVALID_HANDLE;
    h->fd = fd;
    return handle_of(h);
}

int fd_of_handle(HANDLE v)
{
    struct handle *h = lookup(v, FILE_H);
    return h && h->kind == FILE_H ? h->fd : -1;
}

void forget_fd(int fd)
{
    for (int i = 3; i < HANDLES; i++)
        if (handles[i].kind == FILE_H && handles[i].fd == fd)
            handles[i].kind = FREE;
}

static WIN BOOL CloseHandle(HANDLE v)
{
    if (v == (HANDLE)-1 || v == (HANDLE)-2)
        return 1;
    struct handle *h = lookup(v, FILE_H);
    if (!h)
        return 0;
    if (h - handles >= 3) {
        if (h->kind == FILE_H)
            sys_close(h->fd);
        if (h->delete)
            sys_unlink(h->path);
        h->kind = FREE;
    }
    return 1;
}

static WIN HANDLE GetStdHandle(DWORD which)
{
    unsigned i = -10 - (int)which;
    return i < 3 ? std[i] : (fail(E_HANDLE), INVALID_HANDLE);
}

static WIN BOOL SetStdHandle(DWORD which, HANDLE h)
{
    unsigned i = -10 - (int)which;
    if (i >= 3)
        return fail(E_HANDLE);
    std[i] = h;
    return 1;
}

static WIN DWORD GetFileType(HANDLE v)
{
    struct handle *h = lookup(v, FILE_H);
    if (!h)
        return 0;
    last_error = 0;
    return h->kind == NOTHING_H || sys_isatty(h->fd) ? 2 : sys_seek(h->fd, 0, SEEK_CUR) >= 0 ? 1 : 3;  /* console, disk, pipe */
}

static WIN BOOL DuplicateHandle(HANDLE p, HANDLE h, HANDLE q, HANDLE *out, DWORD a, BOOL b, DWORD c)
{
    (void)p; (void)q; (void)a; (void)b; (void)c;
    if (!lookup(h, FILE_H) || (uintptr_t)h > 0x108)
        return fail(E_UNSUPPORTED);
    *out = h;
    return 1;
}

/* ---- files --------------------------------------------------------------- */

static HANDLE open_file(const char *name, DWORD access, DWORD how, DWORD flags)
{
    char path[PATH_MAX];
    if (!name || !path_in(path, name)) {
        fail(E_PATH);
        return INVALID_HANDLE;
    }
    bool nothing = !str_icmp(name, "NUL");
    if (!str_icmp(name, "CONOUT$") || !str_icmp(name, "CON") || !str_icmp(name, "CONIN$"))
        return access & 0x40000000 && str_icmp(name, "CONIN$") ? handle_of(&handles[1]) : handle_of(&handles[0]);
    struct handle *h = new_handle(nothing ? NOTHING_H : FILE_H);
    if (!h)
        return INVALID_HANDLE;
    if (nothing)
        return handle_of(h);
    struct sys_stat st;
    bool there = sys_stat(path, &st) == 0;
    h->kind = FREE;
    if (there && how == 1) {            /* CREATE_NEW */
        fail(E_EXISTS);
        return INVALID_HANDLE;
    }
    bool rd = access & 0x80000000 || access & 0x10000000 || access & 1;
    bool wr = access & 0x40000000 || access & 0x10000000 || access & 6;
    int mode = wr ? rd ? O_RDWR : O_WRONLY : O_RDONLY;
    if (how == 1 || how == 2 || how == 4)
        mode |= O_CREAT;
    if (there && (how == 2 || how == 5)) {      /* start it empty, whatever we may do with it */
        int fd = sys_open(path, O_WRONLY | O_TRUNC);
        if (fd >= 0)
            sys_close(fd);
    }
    int fd = sys_open(path, mode);
    if (fd < 0) {
        set_error(fd);
        return INVALID_HANDLE;
    }
    h->kind = FILE_H;
    h->fd = fd;
    h->append = (access & 6) == 4 && !(access & 0x50000000);
    h->delete = flags & 0x04000000;
    memcpy(h->path, path, sizeof(path));
    last_error = there && (how == 2 || how == 4) ? E_ALREADY : 0;
    return handle_of(h);
}

static WIN HANDLE CreateFileA(const char *name, DWORD access, DWORD share, void *sec, DWORD how, DWORD flags, HANDLE like)
{
    (void)share; (void)sec; (void)like;
    return open_file(name, access, how, flags);
}

static WIN HANDLE CreateFileW(const wchar *name, DWORD access, DWORD share, void *sec, DWORD how, DWORD flags, HANDLE like)
{
    (void)share; (void)sec; (void)like;
    return WITH(n, name, open_file(n, access, how, flags));
}

static WIN BOOL ReadFile(HANDLE v, void *buf, DWORD n, DWORD *got, void *overlapped)
{
    struct handle *h = lookup(v, FILE_H);
    if (got)
        *got = 0;
    if (!h)
        return 0;
    if (overlapped)
        return fail(E_UNSUPPORTED);
    int r = h->kind == NOTHING_H ? 0 : sys_read(h->fd, buf, n);
    if (r > 0 && got)
        *got = r;
    return result(r);
}

static WIN BOOL WriteFile(HANDLE v, const void *buf, DWORD n, DWORD *put, void *overlapped)
{
    struct handle *h = lookup(v, FILE_H);
    if (put)
        *put = 0;
    if (!h)
        return 0;
    if (overlapped)
        return fail(E_UNSUPPORTED);
    if (h->append)
        sys_seek(h->fd, 0, SEEK_END);
    int r = h->kind == NOTHING_H ? (int)n : sys_write(h->fd, buf, n);
    if (r > 0 && put)
        *put = r;
    return result(r);
}

static WIN BOOL SetFilePointerEx(HANDLE v, int64_t by, int64_t *now, DWORD whence)
{
    struct handle *h = lookup(v, FILE_H);
    if (!h)
        return 0;
    int r = h->kind == NOTHING_H ? 0 : sys_seek(h->fd, by, whence);
    if (r >= 0 && now)
        *now = r;
    return result(r);
}

static WIN DWORD SetFilePointer(HANDLE v, int32_t low, int32_t *high, DWORD whence)
{
    int64_t by = high ? (int64_t)((uint64_t)(uint32_t)*high << 32 | (uint32_t)low) : low, now = 0;
    if (!SetFilePointerEx(v, by, &now, whence))
        return ~0u;
    if (high)
        *high = now >> 32;
    last_error = 0;
    return now;
}

static WIN BOOL GetFileSizeEx(HANDLE v, int64_t *size)
{
    struct handle *h = lookup(v, FILE_H);
    if (!h)
        return 0;
    int here = sys_seek(h->fd, 0, SEEK_CUR), end = here < 0 ? here : sys_seek(h->fd, 0, SEEK_END);
    if (end < 0)
        return result(end);
    sys_seek(h->fd, here, SEEK_SET);
    *size = end;
    return 1;
}

static WIN DWORD GetFileSize(HANDLE v, DWORD *high)
{
    int64_t n;
    if (!GetFileSizeEx(v, &n))
        return ~0u;
    if (high)
        *high = n >> 32;
    return n;
}

static WIN BOOL FlushFileBuffers(HANDLE v) { return lookup(v, FILE_H) != NULL; }

static int attributes(const char *name, struct sys_stat *st)
{
    char path[PATH_MAX];
    if (!name || !path_in(path, name))
        return -ENOENT;
    int r = sys_stat(path, st);
    return r < 0 ? r : st->type == TYPE_DIR ? 0x10 : 0x80;
}

static WIN DWORD GetFileAttributesA(const char *name)
{
    struct sys_stat st;
    int r = attributes(name, &st);
    return result(r) ? (DWORD)r : ~0u;
}
static WIN DWORD GetFileAttributesW(const wchar *name) { return WITH(n, name, GetFileAttributesA(n)); }
static WIN BOOL SetFileAttributesA(const char *name, DWORD a) { (void)a; return GetFileAttributesA(name) != ~0u; }
static WIN BOOL SetFileAttributesW(const wchar *name, DWORD a) { return WITH(n, name, SetFileAttributesA(n, a)); }

/* AlkalineOS doesn't record when files change; say 1 January 2026. */
#define SOME_TIME 134116992000000000ull

static WIN BOOL GetFileAttributesExA(const char *name, int level, void *out)
{
    struct { DWORD attributes; DWORD times[6]; DWORD high, low; } d;
    struct sys_stat st;
    int r = attributes(name, &st);
    (void)level;
    if (r < 0)
        return result(r);
    d.attributes = r;
    for (int i = 0; i < 6; i++)
        d.times[i] = i % 2 ? SOME_TIME >> 32 : (DWORD)SOME_TIME;
    d.high = 0;
    d.low = st.type == TYPE_FILE ? st.size : 0;
    memcpy(out, &d, sizeof(d));
    return 1;
}
static WIN BOOL GetFileAttributesExW(const wchar *name, int level, void *out) { return WITH(n, name, GetFileAttributesExA(n, level, out)); }

static WIN BOOL GetFileTime(HANDLE v, uint64_t *a, uint64_t *b, uint64_t *c)
{
    if (!lookup(v, FILE_H))
        return 0;
    if (a) *a = SOME_TIME;
    if (b) *b = SOME_TIME;
    if (c) *c = SOME_TIME;
    return 1;
}

static WIN BOOL GetFileInformationByHandle(HANDLE v, DWORD *out)
{
    int64_t size;
    if (!GetFileSizeEx(v, &size))
        return 0;
    memset(out, 0, 52);
    out[0] = 0x80;
    for (int i = 1; i < 7; i++)
        out[i] = i % 2 ? (DWORD)SOME_TIME : SOME_TIME >> 32;
    out[9] = size;
    out[10] = 1;
    return 1;
}

static BOOL on_path(const char *name, int (*f)(const char *), int type)
{
    char path[PATH_MAX];
    struct sys_stat st;
    if (!name || !path_in(path, name))
        return fail(E_PATH);
    int r = 0;
    if (type && (r = sys_stat(path, &st)) == 0 && (int)st.type != type)
        return fail(type == TYPE_DIR ? 267 : E_ACCESS);
    return result(r < 0 ? r : f(path));
}

static WIN BOOL DeleteFileA(const char *n) { return on_path(n, sys_unlink, TYPE_FILE); }
static WIN BOOL DeleteFileW(const wchar *w) { return WITH(n, w, DeleteFileA(n)); }
static WIN BOOL RemoveDirectoryA(const char *n) { return on_path(n, sys_unlink, TYPE_DIR); }
static WIN BOOL RemoveDirectoryW(const wchar *w) { return WITH(n, w, RemoveDirectoryA(n)); }
static WIN BOOL CreateDirectoryA(const char *n, void *s) { (void)s; return on_path(n, sys_mkdir, 0); }
static WIN BOOL CreateDirectoryW(const wchar *w, void *s) { return WITH(n, w, CreateDirectoryA(n, s)); }
static WIN BOOL SetCurrentDirectoryA(const char *n) { return on_path(n, sys_chdir, 0); }
static WIN BOOL SetCurrentDirectoryW(const wchar *w) { return WITH(n, w, SetCurrentDirectoryA(n)); }

static BOOL copy(const char *a, const char *b, bool replace, bool move)
{
    char from[PATH_MAX], to[PATH_MAX];
    struct sys_stat st;
    if (!a || !b || !path_in(from, a) || !path_in(to, b))
        return fail(E_PATH);
    int r = sys_stat(from, &st);
    if (r < 0)
        return result(r);
    if (st.type != TYPE_FILE)
        return fail(E_ACCESS);
    char x[PATH_MAX], y[PATH_MAX];
    if (path_absolute(x, from) && path_absolute(y, to) && !str_cmp(x, y))
        return move ? 1 : fail(32);     /* onto itself: opening it for writing would empty it */
    if (!replace && sys_stat(to, &st) == 0)
        return fail(move ? E_ALREADY : E_EXISTS);
    r = copy_file(from, to);
    if (r >= 0 && move)
        r = sys_unlink(from);
    return result(r);
}

static WIN BOOL CopyFileA(const char *a, const char *b, BOOL keep) { return copy(a, b, !keep, false); }
static WIN BOOL CopyFileW(const wchar *a, const wchar *b, BOOL keep) { return WITH(x, a, WITH(y, b, copy(x, y, !keep, false))); }
static WIN BOOL MoveFileA(const char *a, const char *b) { return copy(a, b, false, true); }
static WIN BOOL MoveFileW(const wchar *a, const wchar *b) { return WITH(x, a, WITH(y, b, copy(x, y, false, true))); }
static WIN BOOL MoveFileExA(const char *a, const char *b, DWORD f) { return copy(a, b, f & 1, true); }
static WIN BOOL MoveFileExW(const wchar *a, const wchar *b, DWORD f) { return WITH(x, a, WITH(y, b, copy(x, y, f & 1, true))); }

static WIN DWORD GetCurrentDirectoryA(DWORD max, char *out) { char p[PATH_MAX + 8]; path_out(p, sizeof(p), "."); return give(out, max, p); }
static WIN DWORD GetCurrentDirectoryW(DWORD max, wchar *out) { char p[PATH_MAX + 8]; path_out(p, sizeof(p), "."); return give_wide(out, max, p); }

static bool full_path(char out[PATH_MAX + 8], const char *name)
{
    char path[PATH_MAX];
    if (!name || !*name || !path_in(path, name))
        return fail(E_NAME);
    path_out(out, PATH_MAX + 8, path);
    return true;
}

static WIN DWORD GetFullPathNameA(const char *name, DWORD max, char *out, char **file)
{
    char p[PATH_MAX + 8];
    if (!full_path(p, name))
        return 0;
    DWORD n = give(out, max, p);
    if (file && n < max) {
        *file = out + n;
        while (*file > out && (*file)[-1] != '\\')
            --*file;
        *file = **file ? *file : NULL;
    }
    return n;
}

static WIN DWORD GetFullPathNameW(const wchar *name, DWORD max, wchar *out, wchar **file)
{
    char p[PATH_MAX + 8];
    if (!WITH(n, name, full_path(p, n)))
        return 0;
    DWORD n = give_wide(out, max, p);
    if (file && n < max) {
        *file = out + n;
        while (*file > out && (*file)[-1] != '\\')
            --*file;
        *file = **file ? *file : NULL;
    }
    return n;
}

static WIN DWORD GetTempPathA(DWORD max, char *out) { return give(out, max, "C:\\tmp\\"); }
static WIN DWORD GetTempPathW(DWORD max, wchar *out) { return give_wide(out, max, "C:\\tmp\\"); }
static WIN DWORD GetSystemDirectoryA(char *out, DWORD max) { return give(out, max, "C:\\bin"); }
static WIN DWORD GetSystemDirectoryW(wchar *out, DWORD max) { return give_wide(out, max, "C:\\bin"); }
static WIN DWORD GetWindowsDirectoryA(char *out, DWORD max) { return give(out, max, "C:\\windows"); }
static WIN DWORD GetWindowsDirectoryW(wchar *out, DWORD max) { return give_wide(out, max, "C:\\windows"); }
static WIN DWORD GetDriveTypeA(const char *p) { (void)p; return 3; }
static WIN DWORD GetDriveTypeW(const wchar *p) { (void)p; return 3; }
static WIN DWORD GetLogicalDrives(void) { return 4; }

/* WIN32_FIND_DATA; the name is where the two versions differ. */
struct found { DWORD attributes, times[6], size_high, size, reserved[2]; };

static bool find_next(struct handle *h, struct found *f, struct sys_dirent *d)
{
    for (;;) {
        uint32_t i = h->next++;
        bool dots = i < 2 && str_cmp(h->path, "/");
        if (dots) {
            memcpy(d->name, "..", 3);
            d->name[i + 1] = '\0';
            d->type = TYPE_DIR;
            d->size = 0;
        } else if (i < 2) {
            continue;
        } else if (sys_readdir(h->path, i - 2, d) != 1) {
            return fail(E_NO_MORE);
        }
        if (!wildcard(h->pattern, d->name))
            continue;
        memset(f, 0, sizeof(*f));
        f->attributes = d->type == TYPE_DIR ? 0x10 : 0x80;
        f->size = d->type == TYPE_DIR ? 0 : d->size;
        for (int k = 0; k < 6; k++)
            f->times[k] = k % 2 ? SOME_TIME >> 32 : (DWORD)SOME_TIME;
        return true;
    }
}

static struct handle *find_first(const char *what)
{
    char path[PATH_MAX];
    size_t cut = 0;
    if (!what || !path_in(path, what)) {
        fail(E_PATH);
        return NULL;
    }
    for (size_t i = 0; path[i]; i++)
        if (path[i] == '/')
            cut = i + 1;
    struct handle *h = new_handle(FIND_H);
    if (!h)
        return NULL;
    struct sys_stat st;
    if (str_len(path + cut) > NAME_MAX || !path[cut])
        goto bad;
    memcpy(h->pattern, path + cut, str_len(path + cut) + 1);
    path[cut > 1 ? cut - 1 : cut] = '\0';
    if (!path_absolute(h->path, cut ? path : ".") || sys_stat(h->path, &st) < 0 || st.type != TYPE_DIR)
        goto bad;
    return h;
bad:
    h->kind = FREE;
    fail(E_PATH);
    return NULL;
}

static bool give_found(struct handle *h, uint8_t *out, bool wide)
{
    struct found f;
    struct sys_dirent d;
    if (!find_next(h, &f, &d))
        return false;
    memset(out, 0, wide ? 592 : 320);
    memcpy(out, &f, sizeof(f));
    if (wide)
        to_wide((wchar *)(out + 44), 259, d.name, str_len(d.name));
    else
        memcpy(out + 44, d.name, str_len(d.name));
    return true;
}

static HANDLE find_start(const char *what, void *out, bool wide)
{
    struct handle *h = find_first(what);
    if (h && !give_found(h, out, wide)) {
        h->kind = FREE;
        fail(E_FILE);
        h = NULL;
    }
    return h ? handle_of(h) : INVALID_HANDLE;
}

static WIN HANDLE FindFirstFileA(const char *what, void *out) { return find_start(what, out, false); }
static WIN HANDLE FindFirstFileW(const wchar *what, void *out) { return WITH(n, what, find_start(n, out, true)); }
static WIN HANDLE FindFirstFileExA(const char *what, int l, void *out, int o, void *f, DWORD g)
{ (void)l; (void)o; (void)f; (void)g; return find_start(what, out, false); }
static WIN HANDLE FindFirstFileExW(const wchar *what, int l, void *out, int o, void *f, DWORD g)
{ (void)l; (void)o; (void)f; (void)g; return FindFirstFileW(what, out); }
static WIN BOOL FindNextFileA(HANDLE v, void *out) { struct handle *h = lookup(v, FIND_H); return h && give_found(h, out, false); }
static WIN BOOL FindNextFileW(HANDLE v, void *out) { struct handle *h = lookup(v, FIND_H); return h && give_found(h, out, true); }
static WIN BOOL FindClose(HANDLE v)
{
    struct handle *h = lookup(v, FIND_H);
    if (h)
        h->kind = FREE;
    return h != NULL;
}

/* ---- the console --------------------------------------------------------- */

static DWORD console_mode[2] = { 0x1F7, 3 };
static uint16_t color = 7;
static int cursor_x, cursor_y;          /* where we last put it: AlkalineOS doesn't tell */

static struct handle *console(HANDLE v)
{
    struct handle *h = lookup(v, FILE_H);
    return h && h->kind == FILE_H && sys_isatty(h->fd) ? h : (fail(E_HANDLE), NULL);
}

static void escape(int fd, const char *f, int a, int b)
{
    char text[32];
    size_t n = 0;
    text[n++] = 27;
    for (; *f; f++) {
        if (*f == '#') {
            int v = a;
            a = b;
            if (v >= 100) text[n++] = '0' + v / 100 % 10;
            if (v >= 10) text[n++] = '0' + v / 10 % 10;
            text[n++] = '0' + v % 10;
        } else {
            text[n++] = *f;
        }
    }
    sys_write(fd, text, n);
}

static WIN BOOL GetConsoleMode(HANDLE v, DWORD *mode)
{
    struct handle *h = console(v);
    if (h)
        *mode = console_mode[h->fd != 0];
    return h != NULL;
}
static WIN BOOL SetConsoleMode(HANDLE v, DWORD mode)
{
    struct handle *h = console(v);
    if (h)
        console_mode[h->fd != 0] = mode;
    return h != NULL;
}

static WIN BOOL WriteConsoleA(HANDLE v, const void *text, DWORD n, DWORD *put, void *r)
{
    (void)r;
    return console(v) ? WriteFile(v, text, n, put, NULL) : 0;
}

static WIN BOOL WriteConsoleW(HANDLE v, const wchar *text, DWORD n, DWORD *put, void *r)
{
    struct handle *h = console(v);
    (void)r;
    if (!h)
        return 0;
    for (DWORD i = 0; i < n; i += 256) {
        char out[256 * 3];
        size_t len = to_utf8(out, sizeof(out), text + i, n - i < 256 ? n - i : 256);
        sys_write(h->fd, out, len);
    }
    if (put)
        *put = n;
    return 1;
}

static WIN BOOL ReadConsoleA(HANDLE v, void *buf, DWORD n, DWORD *got, void *c) { (void)c; return console(v) ? ReadFile(v, buf, n, got, NULL) : 0; }
static WIN BOOL ReadConsoleW(HANDLE v, wchar *buf, DWORD n, DWORD *got, void *c)
{
    char line[512];
    DWORD r = 0;
    (void)c;
    if (!console(v) || !ReadFile(v, line, n < sizeof(line) ? n : sizeof(line), &r, NULL))
        return 0;
    *got = to_wide(buf, n, line, r);
    return 1;
}

static WIN BOOL SetConsoleTextAttribute(HANDLE v, uint16_t a)
{
    static const char to_ansi[8] = { 0, 4, 2, 6, 1, 5, 3, 7 };  /* Windows counts blue first */
    struct handle *h = console(v);
    if (!h)
        return 0;
    color = a;
    crt_flush_all();
    escape(h->fd, "[#;#m", (a & 8 ? 90 : 30) + to_ansi[a & 7], (a & 0x70 ? 40 : 49) + (a & 0x70 ? to_ansi[a >> 4 & 7] : 0));
    return 1;
}

static WIN BOOL SetConsoleCursorPosition(HANDLE v, uint32_t at)
{
    struct handle *h = console(v);
    if (!h)
        return 0;
    cursor_x = at & 0xFFFF;
    cursor_y = at >> 16;
    crt_flush_all();
    escape(h->fd, "[#;#H", cursor_y + 1, cursor_x + 1);
    return 1;
}

static WIN BOOL GetConsoleScreenBufferInfo(HANDLE v, uint16_t *out)
{
    int cols, rows;
    if (!console(v))
        return 0;
    sys_console_size(&cols, &rows);
    uint16_t info[11] = { cols, rows, cursor_x, cursor_y, color, 0, 0, cols - 1, rows - 1, cols, rows };
    memcpy(out, info, sizeof(info));
    return 1;
}

static BOOL fill(HANDLE v, char c, DWORD n, uint32_t at, DWORD *done)
{
    struct handle *h = console(v);
    int cols, rows;
    if (!h)
        return 0;
    sys_console_size(&cols, &rows);
    int x = at & 0xFFFF, y = at >> 16;
    if (done)
        *done = n;
    if (c == ' ' && !x && !y && n >= (DWORD)(cols * rows)) {
        escape(h->fd, "[2J", 0, 0);
    } else {
        escape(h->fd, "[#;#H", y + 1, x + 1);
        DWORD room = y < rows ? (rows - y) * cols - x : 0;
        for (n = n < room ? n : room; n; n--)
            sys_write(h->fd, &c, 1);
    }
    escape(h->fd, "[#;#H", cursor_y + 1, cursor_x + 1);
    return 1;
}
static WIN BOOL FillConsoleOutputCharacterA(HANDLE v, char c, DWORD n, uint32_t at, DWORD *done) { return fill(v, c, n, at, done); }
static WIN BOOL FillConsoleOutputCharacterW(HANDLE v, wchar c, DWORD n, uint32_t at, DWORD *done) { return fill(v, c < 127 ? c : '?', n, at, done); }
static WIN BOOL FillConsoleOutputAttribute(HANDLE v, uint16_t a, DWORD n, uint32_t at, DWORD *done)
{ (void)a; (void)at; if (done) *done = n; return console(v) != NULL; }
static WIN BOOL SetConsoleTitleA(const char *t) { (void)t; return 1; }
static WIN BOOL SetConsoleTitleW(const wchar *t) { (void)t; return 1; }
static WIN BOOL SetConsoleCtrlHandler(void *f, BOOL add) { (void)f; (void)add; return 1; }     /* Ctrl+C just stops us */
static WIN DWORD GetConsoleCP(void) { return 65001; }
static WIN BOOL SetConsoleCP(DWORD cp) { (void)cp; return 1; }
static WIN BOOL GetConsoleCursorInfo(HANDLE v, DWORD *i) { i[0] = 25; i[1] = 1; return console(v) != NULL; }
static WIN BOOL SetConsoleCursorInfo(HANDLE v, const DWORD *i) { (void)i; return console(v) != NULL; }
static WIN HANDLE GetConsoleWindow(void) { return NULL; }
static WIN BOOL Beep(DWORD f, DWORD ms) { (void)f; sys_sleep(ms); return 1; }

/* ---- memory -------------------------------------------------------------- */

#define PROCESS_HEAP ((HANDLE)0x50000)
static WIN HANDLE GetProcessHeap(void) { return PROCESS_HEAP; }
static WIN HANDLE HeapCreate(DWORD f, size_t a, size_t b) { (void)f; (void)a; (void)b; return PROCESS_HEAP; }
static WIN BOOL HeapDestroy(HANDLE h) { (void)h; return 1; }
static WIN BOOL HeapSetInformation(HANDLE h, int c, void *p, size_t n) { (void)h; (void)c; (void)p; (void)n; return 1; }
static WIN BOOL HeapValidate(HANDLE h, DWORD f, void *p) { (void)h; (void)f; (void)p; return 1; }
static void *checked(void *p) { if (!p) last_error = E_MEMORY; return p; }
static WIN void *HeapAlloc(HANDLE h, DWORD flags, size_t n) { (void)h; return checked(flags & 8 ? mem_zalloc(n) : mem_alloc(n)); }
static WIN BOOL HeapFree(HANDLE h, DWORD f, void *p) { (void)h; (void)f; mem_free(p); return 1; }
static WIN size_t HeapSize(HANDLE h, DWORD f, void *p) { (void)h; (void)f; return mem_size(p); }
static WIN void *HeapReAlloc(HANDLE h, DWORD flags, void *p, size_t n)
{
    size_t old = mem_size(p);
    (void)h;
    void *q = checked(mem_realloc(p, n));
    if (q && flags & 8 && n > old)
        memset((char *)q + old, 0, n - old);
    return q;
}
static WIN void *LocalAlloc(DWORD flags, size_t n) { return checked(flags & 0x40 ? mem_zalloc(n) : mem_alloc(n)); }
static WIN void *LocalReAlloc(void *p, size_t n, DWORD f) { return HeapReAlloc(NULL, f & 0x40 ? 8 : 0, p, n); }
static WIN void *LocalFree(void *p) { mem_free(p); return NULL; }
static WIN void *GlobalLock(void *p) { return p; }
static WIN BOOL GlobalUnlock(void *p) { (void)p; return 1; }
static WIN size_t GlobalSize(void *p) { return mem_size(p); }

static WIN void *VirtualAlloc(void *where, size_t n, DWORD type, DWORD protect)
{
    uintptr_t base;
    size_t size;
    (void)protect;
    if (where && pages_find(where, &base, &size)) {     /* reserved before; it is all there already */
        if ((uintptr_t)where + n <= base + size && type & 0x1000)
            return (void *)((uintptr_t)where & ~0xFFFul);
        last_error = 487;
        return NULL;
    }
    if (where) {
        last_error = 487;
        return NULL;
    }
    return checked(pages_alloc(n));
}
static WIN BOOL VirtualFree(void *p, size_t n, DWORD type) { (void)n; return type & 0x8000 ? pages_free(p) || fail(487) : 1; }
static WIN BOOL VirtualProtect(void *p, size_t n, DWORD protect, DWORD *old) { (void)p; (void)n; (void)protect; if (old) *old = 0x40; return 1; }

static WIN size_t VirtualQuery(const void *p, void *out, size_t n)
{
    struct { uint64_t base, allocation; DWORD protect, pad; uint64_t size; DWORD state, now, type, pad2; } i;
    uintptr_t base;
    size_t size;
    if (n < sizeof(i))
        return fail(24);
    memset(&i, 0, sizeof(i));
    i.base = (uintptr_t)p & ~0xFFFull;
    if (pages_find((void *)p, &base, &size)) {
        i.allocation = base;
        i.protect = i.now = 0x40;       /* read, write and run: AlkalineOS has no finer control */
        i.size = base + size - i.base;
        i.state = 0x1000;
        i.type = base == (uintptr_t)program.base ? 0x1000000 : 0x20000;
    } else {
        i.size = 0x1000;
        i.state = 0x10000;
        i.now = 1;
    }
    memcpy(out, &i, sizeof(i));
    return sizeof(i);
}

static WIN BOOL GlobalMemoryStatusEx(void *out)
{
    struct { DWORD size, load; uint64_t v[7]; } *m = out;
    uint64_t total, available;
    if (!sys_meminfo(&total, &available))
        return fail(E_UNSUPPORTED);
    m->load = total ? 100 - available * 100 / total : 0;
    uint64_t v[7] = { total, available, total, available, 0x50000000, 0x50000000, 0 };
    memcpy(m->v, v, sizeof(v));
    return 1;
}

/* ---- modules ------------------------------------------------------------- */

static uint16_t builtin[32] = { 0x5A4D };       /* stands for all of our DLLs */

static void *module_named(const char *name)
{
    const char *file = name, *own = program.path;
    if (!name)
        return program.base;
    for (const char *s = name; *s; s++)
        if (*s == '\\' || *s == '/')
            file = s + 1;
    for (const char *s = program.path; *s; s++)
        if (*s == '/')
            own = s + 1;
    if (!str_icmp(file, own))
        return program.base;
    if (is_builtin_dll(file))
        return builtin;
    last_error = E_MODULE;
    return NULL;
}
static WIN void *GetModuleHandleA(const char *name) { return module_named(name); }
static WIN void *GetModuleHandleW(const wchar *name) { return WITH(n, name, module_named(n)); }
static WIN BOOL GetModuleHandleExA(DWORD f, const char *name, void **out) { *out = f & 4 ? program.base : module_named(name); return *out != NULL; }
static WIN BOOL GetModuleHandleExW(DWORD f, const wchar *name, void **out) { *out = f & 4 ? program.base : GetModuleHandleW(name); return *out != NULL; }
static WIN void *LoadLibraryA(const char *name) { return name ? module_named(name) : NULL; }
static WIN void *LoadLibraryW(const wchar *name) { return name ? GetModuleHandleW(name) : NULL; }
static WIN void *LoadLibraryExA(const char *name, HANDLE h, DWORD f) { (void)h; (void)f; return LoadLibraryA(name); }
static WIN void *LoadLibraryExW(const wchar *name, HANDLE h, DWORD f) { (void)h; (void)f; return LoadLibraryW(name); }
static WIN BOOL FreeLibrary(void *m) { (void)m; return 1; }
static WIN BOOL DisableThreadLibraryCalls(void *m) { (void)m; return 1; }
static WIN const void *GetProcAddress(void *m, const char *name)
{
    const void *f = m == builtin && (uintptr_t)name > 0xFFFF ? find_function(name) : NULL;
    if (!f)
        last_error = E_PROC;
    return f;
}
static WIN DWORD GetModuleFileNameA(void *m, char *out, DWORD max)
{
    if (m && m != program.base)
        return fail(E_MODULE);
    DWORD n = give(out, max, arg_values[0]);
    return n > max ? max : n;
}
static WIN DWORD GetModuleFileNameW(void *m, wchar *out, DWORD max)
{
    if (m && m != program.base)
        return fail(E_MODULE);
    DWORD n = give_wide(out, max, arg_values[0]);
    return n > max ? max : n;
}

/* ---- the process --------------------------------------------------------- */

static WIN char *GetCommandLineA(void) { return command_line; }
static WIN wchar *GetCommandLineW(void) { return wcommand_line; }
static WIN HANDLE GetCurrentProcess(void) { return (HANDLE)-1; }
static WIN HANDLE GetCurrentThread(void) { return (HANDLE)-2; }
static WIN DWORD GetCurrentProcessId(void) { return teb.process_id; }
static WIN DWORD GetCurrentThreadId(void) { return teb.thread_id; }
static WIN void ExitProcess(DWORD code) { quit(code); }
static WIN BOOL TerminateProcess(HANDLE p, DWORD code) { (void)p; crt_flush_all(); sys_exit(code); }
static WIN BOOL IsWow64Process(HANDLE p, BOOL *is) { (void)p; *is = 0; return 1; }
static WIN DWORD GetLastError(void) { return last_error; }
static WIN void SetLastError(DWORD e) { last_error = e; }
static WIN DWORD SetErrorMode(DWORD m) { (void)m; return 0; }
static WIN BOOL IsDebuggerPresent(void) { return 0; }
static WIN void OutputDebugStringA(const char *s) { (void)s; }
static WIN void OutputDebugStringW(const wchar *s) { (void)s; }
static WIN void *SetUnhandledExceptionFilter(void *f) { (void)f; return NULL; }
static WIN int32_t UnhandledExceptionFilter(void *i) { (void)i; return 0; }
static WIN void RaiseException(DWORD code, DWORD f, DWORD n, void *a)
{
    (void)f; (void)n; (void)a;
    die("%s threw an exception (0x%x), which isn't supported yet", program.path, code);
}
static WIN void *RtlLookupFunctionEntry(uint64_t pc, uint64_t *base, void *h) { (void)pc; (void)h; if (base) *base = (uint64_t)program.base; return NULL; }
static WIN void *RtlPcToFileHeader(void *pc, void **base)
{
    return *base = (uint8_t *)pc >= program.base && (uint8_t *)pc < program.base + program.size ? program.base : NULL;
}
static WIN void RtlCaptureContext(void *c) { memset(c, 0, 1232); }
static WIN void *EncodePointer(void *p) { return p; }

static void startup(void *out)
{
    struct { DWORD size, pad; void *p[3]; DWORD v[8]; uint16_t s[2]; DWORD pad2; void *r; HANDLE h[3]; } *i = out;
    memset(i, 0, 104);
    i->size = 104;
    i->v[7] = 0x100;                    /* the standard handles are set */
    memcpy(i->h, std, sizeof(std));
}
static WIN void GetStartupInfoA(void *out) { startup(out); }
static WIN void GetStartupInfoW(void *out) { startup(out); }

static WIN void GetSystemInfo(void *out)
{
    struct { DWORD arch, page; uint64_t low, high, mask; DWORD count, type, granularity; uint16_t level, revision; } i =
        { 9, 4096, 0x40000000, 0xBFFFFFFF, 1, 1, 8664, 65536, 6, 0 };
    memcpy(out, &i, sizeof(i));
}
static WIN DWORD GetVersion(void) { return 10 | 19045u << 16; }
static BOOL version(DWORD *o, bool wide)
{
    DWORD size = o[0];
    memset(o + 1, 0, wide ? 272 : 144);
    if (size >= (wide ? 284u : 156u))
        ((uint8_t *)o)[wide ? 282 : 154] = 1;   /* a workstation */
    o[1] = 10;
    o[3] = 19045;
    o[4] = 2;
    return 1;
}
static WIN BOOL GetVersionExA(DWORD *o) { return version(o, false); }
static WIN BOOL GetVersionExW(DWORD *o) { return version(o, true); }
static WIN BOOL VerifyVersionInfoW(void *a, DWORD b, uint64_t c) { (void)a; (void)b; (void)c; return 1; }
static WIN uint64_t VerSetConditionMask(uint64_t m, DWORD t, uint8_t c) { (void)t; (void)c; return m; }
static WIN BOOL IsProcessorFeaturePresent(DWORD f) { return f == 3 || f == 6 || f == 8 || f == 10; }    /* MMX, SSE, TSC, SSE2 */
static WIN BOOL give_name(char *out, DWORD *n) { DWORD r = give(out, *n, "ALKALINE"); bool ok = r < *n; *n = r; return ok; }
static WIN BOOL give_wname(wchar *out, DWORD *n) { DWORD r = give_wide(out, *n, "ALKALINE"); bool ok = r < *n; *n = r; return ok; }

static WIN DWORD FormatMessageA(DWORD flags, void *src, DWORD id, DWORD lang, char *out, DWORD max, void *args);
static const char *message(DWORD e)
{
    static const struct { uint16_t code; const char *text; } m[] = {
        { 0, "The operation completed successfully." }, { 2, "The system cannot find the file specified." },
        { 3, "The system cannot find the path specified." }, { 4, "The system cannot open the file." },
        { 5, "Access is denied." }, { 6, "The handle is invalid." }, { 8, "Not enough memory." },
        { 18, "There are no more files." }, { 50, "The request is not supported." }, { 80, "The file exists." },
        { 87, "The parameter is incorrect." }, { 112, "There is not enough space on the disk." },
        { 126, "The specified module could not be found." }, { 127, "The specified procedure could not be found." },
        { 145, "The directory is not empty." }, { 183, "Cannot create a file when that file already exists." },
        { 267, "The directory name is invalid." },
    };
    for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++)
        if (m[i].code == e)
            return m[i].text;
    return "Unknown error.";
}
static WIN DWORD FormatMessageA(DWORD flags, void *src, DWORD id, DWORD lang, char *out, DWORD max, void *args)
{
    (void)lang; (void)args;
    const char *s = flags & 0x400 ? src : message(id);
    char text[512];
    size_t n = str_len(s);
    n = n > sizeof(text) - 3 ? sizeof(text) - 3 : n;
    memcpy(text, s, n);
    memcpy(text + n, flags & 0x400 ? "\0\0" : "\r\n", 3);
    if (flags & 0x100) {
        char *p = mem_alloc(str_len(text) + 1);
        if (!p)
            return fail(E_MEMORY);
        *(char **)out = p;
        return give(p, sizeof(text), text);
    }
    DWORD r = give(out, max, text);
    return r >= max ? 0 : r;
}
static WIN DWORD FormatMessageW(DWORD flags, void *src, DWORD id, DWORD lang, wchar *out, DWORD max, void *args)
{
    char text[512], *own = flags & 0x400 ? utf8_of(src) : NULL;
    FormatMessageA(flags & ~0x100u, own, id, lang, text, sizeof(text), args);
    mem_free(own);
    if (flags & 0x100) {
        *(wchar **)out = wide_of(text);
        return wstr_len(*(wchar **)out);
    }
    DWORD r = give_wide(out, max, text);
    return r >= max ? 0 : r;
}

/* ---- environment --------------------------------------------------------- */

static char *start_environment[128] = { "HOMEDRIVE=C:", "HOMEPATH=\\home", "OS=Windows_NT", "PATH=C:\\bin;C:\\windows",
    "PATHEXT=.EXE", "SystemDrive=C:", "SystemRoot=C:\\windows", "TEMP=C:\\tmp", "TMP=C:\\tmp", "USERPROFILE=C:\\home" };
char **environment = start_environment;
int environment_count = 10;

static int env_find(const char *name)
{
    size_t n = str_len(name);
    for (int i = 0; n && i < environment_count; i++) {
        size_t k = 0;
        while (k < n && lower(environment[i][k]) == lower(name[k]))
            k++;
        if (k == n && environment[i][n] == '=')
            return i;
    }
    return -1;
}

const char *env_get(const char *name)
{
    int i = env_find(name);
    return i < 0 ? NULL : environment[i] + str_len(name) + 1;
}

bool env_set(const char *name, const char *value)
{
    int i = env_find(name);
    if (!value) {
        if (i >= 0) {
            environment[i] = environment[--environment_count];
            environment[environment_count] = NULL;
        }
        return true;
    }
    size_t a = str_len(name), b = str_len(value);
    char *s = mem_alloc(a + b + 2);
    if (!s || !a || (i < 0 && environment_count >= 126))
        return false;
    memcpy(s, name, a);
    s[a] = '=';
    memcpy(s + a + 1, value, b + 1);
    environment[i < 0 ? environment_count++ : i] = s;   /* the old one may still be in use somewhere */
    return true;
}

static WIN DWORD GetEnvironmentVariableA(const char *name, char *out, DWORD max)
{
    const char *v = env_get(name);
    return v ? (last_error = 0, give(out, max, v)) : (DWORD)fail(E_ENVVAR);
}
static WIN DWORD GetEnvironmentVariableW(const wchar *name, wchar *out, DWORD max)
{
    const char *v = WITH(n, name, env_get(n));
    return v ? (last_error = 0, give_wide(out, max, v)) : (DWORD)fail(E_ENVVAR);
}
static WIN BOOL SetEnvironmentVariableA(const char *n, const char *v) { return env_set(n, v) || fail(E_PARAMETER); }
static WIN BOOL SetEnvironmentVariableW(const wchar *n, const wchar *v) { return WITH(a, n, WITH(b, v, SetEnvironmentVariableA(a, b))); }

static char *environment_block(size_t *size)
{
    size_t n = 2, k = 0;
    for (int i = 0; i < environment_count; i++)
        n += str_len(environment[i]) + 1;
    char *out = mem_zalloc(n);
    for (int i = 0; out && i < environment_count; i++) {
        memcpy(out + k, environment[i], str_len(environment[i]));
        k += str_len(environment[i]) + 1;
    }
    *size = k + 1;
    return out;
}
static WIN char *GetEnvironmentStrings(void) { size_t n; return environment_block(&n); }
static WIN wchar *GetEnvironmentStringsW(void)
{
    size_t n;
    char *s = environment_block(&n);
    wchar *w = s ? mem_alloc(n * 2 + 2) : NULL;
    if (w)
        to_wide(w, n, s, n);
    mem_free(s);
    return w;
}
static WIN BOOL FreeEnvironmentStrings(void *p) { mem_free(p); return 1; }

/* ---- time ---------------------------------------------------------------- */

static int64_t days_from(int y, int m, int d)   /* since 1 January 1601 */
{
    y -= m <= 2;
    int era = y / 400, yoe = y - era * 400, doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    return (int64_t)era * 146097 + yoe * 365 + yoe / 4 - yoe / 100 + doy - 584694;
}

static void date_from(int64_t days, int *y, int *m, int *d)
{
    int64_t z = days + 584694;
    int era = z / 146097, doe = z - (int64_t)era * 146097;
    int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    *d = doy - (153 * mp + 2) / 5 + 1;
    *m = mp < 10 ? mp + 3 : mp - 9;
    *y = yoe + era * 400 + (*m <= 2);
}

uint64_t now_filetime(void)             /* 100 ns since 1601; the clock's hour is taken as it is */
{
    static uint64_t base;
    static uint32_t started;
    if (!base) {
        struct sys_time t;
        if (sys_time(&t) < 0)
            return SOME_TIME;
        started = sys_uptime();
        base = (days_from(t.year, t.month, t.day) * 86400 + t.hour * 3600 + t.minute * 60 + t.second) * 10000000ull;
    }
    return base + (uint64_t)(sys_uptime() - started) * 10000;
}

static WIN BOOL FileTimeToSystemTime(const uint64_t *ft, uint16_t *out)
{
    uint64_t t;
    memcpy(&t, ft, 8);
    if (t >> 63)
        return fail(E_PARAMETER);
    int64_t s = t / 10000000, days = s / 86400;
    int y, m, d;
    date_from(days, &y, &m, &d);
    uint16_t v[8] = { y, m, (days + 1) % 7, d, s / 3600 % 24, s / 60 % 60, s % 60, t / 10000 % 1000 };
    memcpy(out, v, sizeof(v));
    return 1;
}
static WIN BOOL SystemTimeToFileTime(const uint16_t *s, uint64_t *out)
{
    if (s[0] < 1601 || s[1] < 1 || s[1] > 12 || s[3] < 1 || s[3] > 31 || s[4] > 23 || s[5] > 59 || s[6] > 59 || s[7] > 999)
        return fail(E_PARAMETER);
    uint64_t t = (days_from(s[0], s[1], s[3]) * 86400 + s[4] * 3600 + s[5] * 60 + s[6]) * 10000000ull + s[7] * 10000;
    memcpy(out, &t, 8);
    return 1;
}
static WIN void GetSystemTime(uint16_t *out) { uint64_t t = now_filetime(); FileTimeToSystemTime(&t, out); }
static WIN void GetSystemTimeAsFileTime(uint64_t *out) { uint64_t t = now_filetime(); memcpy(out, &t, 8); }
static WIN BOOL FileTimeToLocalFileTime(const uint64_t *a, uint64_t *b) { memcpy(b, a, 8); return 1; }
static WIN DWORD GetTimeZoneInformation(void *out) { memset(out, 0, 172); return 0; }
static WIN DWORD GetTickCount(void) { return sys_uptime(); }
static WIN uint64_t GetTickCount64(void) { return sys_uptime(); }
static WIN BOOL QueryPerformanceFrequency(int64_t *f) { *f = 1000000; return 1; }
static WIN BOOL QueryPerformanceCounter(int64_t *c) { *c = sys_uptime() * 1000ll; return 1; }
static WIN void Sleep(DWORD ms) { crt_flush_all(); if (ms) sys_sleep(ms == ~0u ? 0x7FFFFFFF : ms); }
static WIN DWORD SleepEx(DWORD ms, BOOL a) { (void)a; Sleep(ms); return 0; }
static WIN BOOL GetProcessTimes(HANDLE p, uint64_t *a, uint64_t *b, uint64_t *c, uint64_t *d)
{ (void)p; *a = now_filetime(); *b = 0; *c = 0; *d = sys_uptime() * 10000ull; return 1; }

/* ---- threads: there is only one, so nobody ever has to wait --------------- */

struct critical { void *debug; int32_t locks, depth; HANDLE owner; HANDLE semaphore; uint64_t spin; };
static WIN void InitializeCriticalSection(struct critical *c) { memset(c, 0, sizeof(*c)); c->locks = -1; }
static WIN BOOL InitializeCriticalSectionAndSpinCount(struct critical *c, DWORD n) { (void)n; InitializeCriticalSection(c); return 1; }
static WIN BOOL InitializeCriticalSectionEx(struct critical *c, DWORD n, DWORD f) { (void)n; (void)f; InitializeCriticalSection(c); return 1; }
static WIN void EnterCriticalSection(struct critical *c) { c->depth++; c->owner = (HANDLE)teb.thread_id; }
static WIN BOOL TryEnterCriticalSection(struct critical *c) { EnterCriticalSection(c); return 1; }
static WIN void LeaveCriticalSection(struct critical *c) { if (--c->depth <= 0) c->owner = NULL; }
static WIN void DeleteCriticalSection(struct critical *c) { memset(c, 0, sizeof(*c)); }
static WIN void lock_nothing(void *l) { (void)l; }
static WIN void clear_lock(uint64_t *l) { *l = 0; }
static WIN uint8_t try_nothing(void *l) { (void)l; return 1; }
static WIN BOOL SwitchToThread(void) { return 0; }
static WIN void InitializeSListHead(uint64_t *l) { l[0] = l[1] = 0; }
static WIN void *InterlockedFlushSList(uint64_t *l) { void *p = (void *)l[1]; l[0] = l[1] = 0; return p; }

static WIN BOOL InitOnceExecuteOnce(uint64_t *once, WIN BOOL (*f)(void *, void *, void **), void *arg, void **context)
{
    void *c = NULL;
    if (!*once) {
        if (!f(once, arg, &c))
            return 0;
        *once = 2;
    }
    if (context)
        *context = c;
    return 1;
}

static uint8_t slot_used[128];
static void *slot[128];
static WIN DWORD TlsAlloc(void)
{
    for (DWORD i = 0; i < 128; i++) {
        if (!slot_used[i]) {
            slot_used[i] = 1;
            slot[i] = NULL;
            return i;
        }
    }
    last_error = E_MEMORY;
    return ~0u;
}
static WIN DWORD FlsAlloc(void *f) { (void)f; return TlsAlloc(); }
static WIN BOOL TlsFree(DWORD i) { if (i >= 128 || !slot_used[i]) return fail(E_PARAMETER); slot_used[i] = 0; return 1; }
static WIN void *TlsGetValue(DWORD i) { last_error = i < 128 ? 0 : E_PARAMETER; return i < 128 ? slot[i] : NULL; }
static WIN BOOL TlsSetValue(DWORD i, void *v) { if (i >= 128) return fail(E_PARAMETER); slot[i] = v; return 1; }

/* ---- text ---------------------------------------------------------------- */

static WIN int MultiByteToWideChar(DWORD cp, DWORD flags, const char *s, int n, wchar *out, int max)
{
    (void)cp;
    if (!s || !n || n < -1 || max < 0)
        return fail(E_PARAMETER);
    size_t len = n < 0 ? str_len(s) + 1 : (size_t)n, need = to_wide(NULL, 0, s, len);
    if (flags & 8) {                    /* refuse what isn't text */
        wchar *check = mem_alloc(need * 2);
        size_t bad = 0;
        if (check) {
            to_wide(check, need, s, len);
            for (size_t i = 0; i < need; i++)
                bad += check[i] == 0xFFFD;
        }
        mem_free(check);
        if (bad)
            return fail(E_TRANSLATION);
    }
    if (!max)
        return need;
    if (need > (size_t)max)
        return fail(E_BUFFER);
    return to_wide(out, max, s, len);
}

static WIN int WideCharToMultiByte(DWORD cp, DWORD flags, const wchar *s, int n, char *out, int max, const char *d, BOOL *used)
{
    (void)cp; (void)flags; (void)d;
    if (!s || !n || n < -1 || max < 0)
        return fail(E_PARAMETER);
    if (used)
        *used = 0;
    size_t len = n < 0 ? wstr_len(s) + 1 : (size_t)n, need = to_utf8(NULL, 0, s, len);
    if (!max)
        return need;
    if (need > (size_t)max)
        return fail(E_BUFFER);
    return to_utf8(out, max, s, len);
}

static WIN DWORD GetACP(void) { return 65001; }
static WIN BOOL IsValidCodePage(DWORD cp) { return cp == 65001 || cp == 1252 || cp == 437; }
static WIN BOOL GetCPInfo(DWORD cp, void *out)
{
    memset(out, 0, 20);
    *(uint32_t *)out = cp == 1252 || cp == 437 ? 1 : 4;
    ((uint8_t *)out)[4] = '?';
    return 1;
}
static WIN BOOL IsDBCSLeadByteEx(DWORD cp, uint8_t c) { (void)cp; (void)c; return 0; }
static WIN BOOL GetStringTypeW(DWORD type, const wchar *s, int n, uint16_t *out)
{
    n = n < 0 ? (int)wstr_len(s) + 1 : n;
    for (int i = 0; i < n; i++) {
        int c = s[i], v = 0;
        if (type == 1) {
            v |= c >= 'A' && c <= 'Z' ? 0x101 : c >= 'a' && c <= 'z' ? 0x102 : c >= '0' && c <= '9' ? 4 : 0;
            v |= (c >= 9 && c <= 13) || c == ' ' ? 8 : 0;
            v |= c > 32 && c < 127 && !v ? 0x10 : 0;
            v |= c < 32 || c == 127 ? 0x20 : 0;
            v |= c == ' ' || c == 9 ? 0x40 : 0;
            v |= (c >= '0' && c <= '9') || (lower(c) >= 'a' && lower(c) <= 'f') ? 0x80 : 0;
        }
        out[i] = v;
    }
    return 1;
}
static WIN int LCMapStringW(DWORD l, DWORD flags, const wchar *s, int n, wchar *out, int max)
{
    (void)l;
    n = n < 0 ? (int)wstr_len(s) + 1 : n;
    if (!max)
        return n;
    if (n > max)
        return fail(E_BUFFER);
    for (int i = 0; i < n; i++)
        out[i] = flags & 0x100 ? lower(s[i]) : flags & 0x200 && s[i] >= 'a' && s[i] <= 'z' ? s[i] - 32 : s[i];
    return n;
}
static WIN int LCMapStringEx(const wchar *l, DWORD f, const wchar *s, int n, wchar *out, int max, void *a, void *b, void *c)
{ (void)l; (void)a; (void)b; (void)c; return LCMapStringW(0, f, s, n, out, max); }
static int compare(const wchar *a, int n, const wchar *b, int m, bool fold)
{
    n = n < 0 ? (int)wstr_len(a) : n;
    m = m < 0 ? (int)wstr_len(b) : m;
    for (int i = 0; i < n && i < m; i++) {
        int x = fold ? lower(a[i]) : a[i], y = fold ? lower(b[i]) : b[i];
        if (x != y)
            return x < y ? 1 : 3;
    }
    return n < m ? 1 : n > m ? 3 : 2;
}
static WIN int CompareStringW(DWORD l, DWORD f, const wchar *a, int n, const wchar *b, int m) { (void)l; return compare(a, n, b, m, f & 1); }
static WIN int CompareStringOrdinal(const wchar *a, int n, const wchar *b, int m, BOOL fold) { return compare(a, n, b, m, fold); }
static WIN DWORD GetUserDefaultLCID(void) { return 0x409; }
static WIN int GetLocaleInfoW(DWORD l, DWORD t, wchar *out, int n) { (void)l; (void)t; if (n) *out = 0; return 1; }
static WIN BOOL IsValidLocale(DWORD l, DWORD f) { (void)f; return l == 0x409; }

static WIN int lstrlenA(const char *s) { return s ? str_len(s) : 0; }
static WIN int lstrlenW(const wchar *s) { return s ? wstr_len(s) : 0; }
static WIN int lstrcmpA(const char *a, const char *b) { return str_cmp(a, b); }
static WIN int lstrcmpiA(const char *a, const char *b) { return str_icmp(a, b); }
static WIN char *lstrcpyA(char *d, const char *s) { return memcpy(d, s, str_len(s) + 1); }
static WIN char *lstrcatA(char *d, const char *s) { memcpy(d + str_len(d), s, str_len(s) + 1); return d; }
static WIN wchar *lstrcpyW(wchar *d, const wchar *s) { return memcpy(d, s, 2 * wstr_len(s) + 2); }

#define F(name) { #name, name }
#define BOTH(name) F(name##A), F(name##W)
const struct function kernel32_functions[] = {
    F(CloseHandle), F(GetStdHandle), F(SetStdHandle), F(GetFileType), F(DuplicateHandle), BOTH(CreateFile), F(ReadFile),
    F(WriteFile), F(SetFilePointer), F(SetFilePointerEx), F(GetFileSize), F(GetFileSizeEx), F(FlushFileBuffers),
    BOTH(GetFileAttributes), BOTH(SetFileAttributes), BOTH(GetFileAttributesEx), F(GetFileTime), F(GetFileInformationByHandle),
    BOTH(DeleteFile), BOTH(RemoveDirectory), BOTH(CreateDirectory), BOTH(SetCurrentDirectory), BOTH(GetCurrentDirectory),
    BOTH(CopyFile), BOTH(MoveFile), BOTH(MoveFileEx), BOTH(GetFullPathName), BOTH(GetTempPath), BOTH(GetSystemDirectory),
    BOTH(GetWindowsDirectory), BOTH(GetDriveType), F(GetLogicalDrives), BOTH(FindFirstFile), BOTH(FindFirstFileEx),
    BOTH(FindNextFile), F(FindClose),
    F(GetConsoleMode), F(SetConsoleMode), BOTH(WriteConsole), BOTH(ReadConsole), F(SetConsoleTextAttribute),
    F(SetConsoleCursorPosition), F(GetConsoleScreenBufferInfo), BOTH(FillConsoleOutputCharacter), F(FillConsoleOutputAttribute),
    BOTH(SetConsoleTitle), F(SetConsoleCtrlHandler), F(GetConsoleCP), { "GetConsoleOutputCP", GetConsoleCP }, F(SetConsoleCP),
    { "SetConsoleOutputCP", SetConsoleCP }, F(GetConsoleCursorInfo), F(SetConsoleCursorInfo), F(GetConsoleWindow), F(Beep),
    F(GetProcessHeap), F(HeapCreate), F(HeapDestroy), F(HeapSetInformation), F(HeapValidate), F(HeapAlloc), F(HeapFree),
    F(HeapSize), F(HeapReAlloc), F(LocalAlloc), F(LocalReAlloc), F(LocalFree), { "GlobalAlloc", LocalAlloc },
    { "GlobalReAlloc", LocalReAlloc }, { "GlobalFree", LocalFree }, F(GlobalLock), F(GlobalUnlock), F(GlobalSize),
    F(VirtualAlloc), F(VirtualFree), F(VirtualProtect), F(VirtualQuery), F(GlobalMemoryStatusEx),
    BOTH(GetModuleHandle), BOTH(GetModuleHandleEx), BOTH(LoadLibrary), BOTH(LoadLibraryEx), F(FreeLibrary),
    F(DisableThreadLibraryCalls), F(GetProcAddress), BOTH(GetModuleFileName),
    BOTH(GetCommandLine), F(GetCurrentProcess), F(GetCurrentThread), F(GetCurrentProcessId), F(GetCurrentThreadId),
    F(ExitProcess), F(TerminateProcess), F(IsWow64Process), F(GetLastError), F(SetLastError), F(SetErrorMode),
    F(IsDebuggerPresent), BOTH(OutputDebugString), F(SetUnhandledExceptionFilter), F(UnhandledExceptionFilter),
    F(RaiseException), F(RtlLookupFunctionEntry), F(RtlPcToFileHeader), F(RtlCaptureContext), F(EncodePointer),
    { "DecodePointer", EncodePointer }, BOTH(GetStartupInfo), F(GetSystemInfo), { "GetNativeSystemInfo", GetSystemInfo },
    F(GetVersion), BOTH(GetVersionEx), F(VerifyVersionInfoW), F(VerSetConditionMask), F(IsProcessorFeaturePresent),
    { "GetComputerNameA", give_name }, { "GetComputerNameW", give_wname }, BOTH(FormatMessage),
    BOTH(GetEnvironmentVariable), BOTH(SetEnvironmentVariable), F(GetEnvironmentStrings),
    { "GetEnvironmentStringsA", GetEnvironmentStrings }, F(GetEnvironmentStringsW),
    { "FreeEnvironmentStringsA", FreeEnvironmentStrings }, { "FreeEnvironmentStringsW", FreeEnvironmentStrings },
    F(FileTimeToSystemTime), F(SystemTimeToFileTime), F(GetSystemTime), { "GetLocalTime", GetSystemTime },
    F(GetSystemTimeAsFileTime), { "GetSystemTimePreciseAsFileTime", GetSystemTimeAsFileTime }, F(FileTimeToLocalFileTime),
    F(GetTimeZoneInformation), F(GetTickCount), F(GetTickCount64), F(QueryPerformanceFrequency), F(QueryPerformanceCounter),
    F(Sleep), F(SleepEx), F(GetProcessTimes),
    F(InitializeCriticalSection), F(InitializeCriticalSectionAndSpinCount), F(InitializeCriticalSectionEx),
    F(EnterCriticalSection), F(TryEnterCriticalSection), F(LeaveCriticalSection), F(DeleteCriticalSection),
    { "InitializeSRWLock", clear_lock }, { "AcquireSRWLockExclusive", lock_nothing },
    { "ReleaseSRWLockExclusive", lock_nothing }, { "AcquireSRWLockShared", lock_nothing }, { "ReleaseSRWLockShared", lock_nothing },
    { "TryAcquireSRWLockExclusive", try_nothing }, F(SwitchToThread), F(InitializeSListHead), F(InterlockedFlushSList),
    F(InitOnceExecuteOnce), F(TlsAlloc), F(TlsFree), F(TlsGetValue), F(TlsSetValue), F(FlsAlloc), { "FlsFree", TlsFree },
    { "FlsGetValue", TlsGetValue }, { "FlsSetValue", TlsSetValue },
    F(MultiByteToWideChar), F(WideCharToMultiByte), F(GetACP), { "GetOEMCP", GetACP }, F(IsValidCodePage), F(GetCPInfo),
    F(IsDBCSLeadByteEx), F(GetStringTypeW), F(LCMapStringW), F(LCMapStringEx), F(CompareStringW), F(CompareStringOrdinal),
    F(GetUserDefaultLCID), { "GetThreadLocale", GetUserDefaultLCID }, F(GetLocaleInfoW), F(IsValidLocale),
    F(lstrlenA), F(lstrlenW), F(lstrcmpA), F(lstrcmpiA), F(lstrcpyA), F(lstrcatA), F(lstrcpyW),
    { NULL, NULL },
};
