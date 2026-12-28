/*
 * The C library Windows programs use: msvcrt.dll, and its successor the
 * "universal" ucrtbase.dll with vcruntime140.dll.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "wine.h"

HANDLE handle_for_fd(int fd);
int    fd_of_handle(HANDLE v);
void   forget_fd(int fd);
uint64_t now_filetime(void);
void   call_tls(uint32_t reason);

static int w_errno;
static WIN int *w__errno(void) { return &w_errno; }
static int err(int r) { if (r < 0) { w_errno = -r; return -1; } return r; }

/* ---- streams ------------------------------------------------------------- */

/* Programs find stdin, stdout and stderr by the size of this, so it has to match Windows'. */
struct file { char *ptr; int count; char *base; int flag, fd, charbuf, bufsize; char *temp; };
static struct stream {
    bool open, text, append, eof, error, can_read, can_write, writing, unbuffered, lines, remove;
    int  pos, len, pushed;              /* buf[pos..len) is still to be read, or buf[0..len) to be written */
    char *buf;
    char path[PATH_MAX];
} streams[32];
static struct file files[32];
#define FILES 32
#define BUF 4096

static struct stream *stream_of(struct file *f)
{
    uintptr_t i = f - files;
    if (!f || i >= FILES || !streams[i].open) {
        w_errno = EINVAL;
        return NULL;
    }
    return &streams[i];
}

static bool flush(struct file *f, struct stream *s)
{
    if (s->writing && s->len) {
        int n = s->len;
        s->len = 0;
        if (s->append)
            sys_seek(f->fd, 0, SEEK_END);
        int r = sys_write(f->fd, s->buf, n);
        if (r != n) {
            s->error = true;
            err(r < 0 ? r : -ENOSPC);
            return false;
        }
    }
    return true;
}

void crt_flush_all(void)
{
    for (int i = 0; i < FILES; i++)
        if (streams[i].open)
            flush(&files[i], &streams[i]);
}

static struct file *open_stream(int fd, bool rd, bool wr, bool text)
{
    for (int i = 0; i < FILES; i++) {
        if (streams[i].open)
            continue;
        char *buf = streams[i].buf ? streams[i].buf : mem_alloc(BUF);
        if (!buf)
            break;
        memset(&streams[i], 0, sizeof(streams[i]));
        streams[i].open = true;
        streams[i].buf = buf;
        streams[i].pushed = -1;
        streams[i].can_read = rd;
        streams[i].can_write = wr;
        streams[i].text = text;
        memset(&files[i], 0, sizeof(files[i]));
        files[i].fd = fd;
        return &files[i];
    }
    w_errno = EMFILE;
    return NULL;
}

static void start_streams(void)
{
    if (streams[0].open)
        return;
    for (int fd = 0; fd < 3; fd++)
        open_stream(fd, fd == 0, fd != 0, false);
    streams[1].lines = sys_isatty(1);
    streams[2].unbuffered = true;
}

/* Text files end their lines with \r\n on Windows. (The standard streams stay plain, as AlkalineOS likes them.) */
static int put_raw(struct file *f, struct stream *s, char c)
{
    if (s->len == BUF && !flush(f, s))
        return -1;
    s->buf[s->len++] = c;
    return 0;
}

static bool start_writing(struct file *f, struct stream *s)
{
    if (!s->can_write) {
        s->error = true;
        w_errno = EBADF;
        return false;
    }
    if (!s->writing) {
        if (s->len > s->pos)
            sys_seek(f->fd, s->pos - s->len, SEEK_CUR);     /* give back what was read ahead */
        s->pos = s->len = 0;
        s->pushed = -1;
        s->writing = true;
    }
    return true;
}

static size_t put_bytes(struct file *f, struct stream *s, const char *p, size_t n)
{
    if (!start_writing(f, s))
        return 0;
    bool line = false;
    for (size_t i = 0; i < n; i++) {
        if ((s->text && p[i] == '\n' && put_raw(f, s, '\r') < 0) || put_raw(f, s, p[i]) < 0)
            return i;
        line |= p[i] == '\n';
    }
    if (s->unbuffered || (s->lines && line))
        flush(f, s);
    return n;
}

static int get_raw(struct file *f, struct stream *s)
{
    if (s->pos == s->len) {
        if (f->fd == 0)
            crt_flush_all();
        int r = sys_read(f->fd, s->buf, BUF);
        s->pos = s->len = 0;
        if (r <= 0) {
            s->eof |= r == 0;
            s->error |= r < 0;
            err(r);
            return -1;
        }
        s->len = r;
    }
    return (uint8_t)s->buf[s->pos++];
}

static int get_byte(struct file *f, struct stream *s)
{
    if (!s->can_read) {
        s->error = true;
        w_errno = EBADF;
        return -1;
    }
    if (s->writing) {
        flush(f, s);
        s->writing = false;
        s->pos = s->len = 0;
    }
    if (s->pushed >= 0) {
        int c = s->pushed;
        s->pushed = -1;
        return c;
    }
    int c = get_raw(f, s);
    if (s->text && c == '\r') {
        int d = get_raw(f, s);
        if (d == '\n')
            return d;
        if (d >= 0)
            s->pos--;
    }
    return s->text && c == 26 ? (s->eof = true, -1) : c;       /* Ctrl+Z ends a text file */
}

static WIN struct file *w___iob_func(void) { start_streams(); return files; }
static WIN struct file *w___acrt_iob_func(unsigned i) { start_streams(); return &files[i]; }

static int open_flags(const char *mode, bool *rd, bool *wr, bool *text)
{
    bool plus = false;
    *text = true;
    for (const char *m = mode + 1; *m && *m != ','; m++) {
        plus |= *m == '+';
        *text &= *m != 'b';
    }
    *rd = *mode == 'r' || plus;
    *wr = *mode != 'r' || plus;
    int flags = plus ? O_RDWR : *wr ? O_WRONLY : O_RDONLY;
    return *mode == 'r' ? flags : *mode == 'w' ? flags | O_CREAT | O_TRUNC : *mode == 'a' ? flags | O_CREAT : -1;
}

static struct file *reopen(const char *name, const char *mode, struct file *old)
{
    char path[PATH_MAX];
    bool rd, wr, text;
    while (*mode == ' ')
        mode++;
    int flags = open_flags(mode, &rd, &wr, &text);
    if (flags < 0 || !name || !path_in(path, name))
        return w_errno = flags < 0 ? EINVAL : ENOENT, NULL;
    int fd = !str_icmp(name, "NUL") ? sys_open("/tmp/nul", O_RDWR | O_CREAT | O_TRUNC) : sys_open(path, flags);
    if (err(fd) < 0)
        return NULL;
    if (old) {                          /* freopen keeps the FILE * */
        struct stream *s = &streams[old - files];
        char *buf = s->buf;
        memset(s, 0, sizeof(*s));
        *s = (struct stream){ .open = true, .buf = buf, .pushed = -1, .can_read = rd, .can_write = wr, .text = text };
        old->fd = fd;
    } else if (!(old = open_stream(fd, rd, wr, text))) {
        sys_close(fd);
        return NULL;
    }
    streams[old - files].append = *mode == 'a';
    return old;
}

static WIN struct file *w_fopen(const char *name, const char *mode) { start_streams(); return reopen(name, mode, NULL); }
static WIN int w_fopen_s(struct file **f, const char *name, const char *mode) { *f = w_fopen(name, mode); return *f ? 0 : w_errno; }
static WIN struct file *w__fsopen(const char *name, const char *mode, int share) { (void)share; return w_fopen(name, mode); }
static WIN struct file *w__wfopen(const wchar *name, const wchar *mode)
{
    char *n = utf8_of(name), *m = utf8_of(mode);
    struct file *f = w_fopen(n, m);
    mem_free(n);
    mem_free(m);
    return f;
}
static WIN int w__wfopen_s(struct file **f, const wchar *name, const wchar *mode) { *f = w__wfopen(name, mode); return *f ? 0 : w_errno; }
static WIN struct file *w__fdopen(int fd, const char *mode)
{
    bool rd, wr, text;
    start_streams();
    return open_flags(mode, &rd, &wr, &text) < 0 ? NULL : open_stream(fd, rd, wr, text);
}

static WIN int w_fflush(struct file *f)
{
    if (!f) {
        crt_flush_all();
        return 0;
    }
    struct stream *s = stream_of(f);
    return s && flush(f, s) ? 0 : -1;
}

static WIN int w_fclose(struct file *f)
{
    struct stream *s = stream_of(f);
    if (!s)
        return -1;
    bool ok = flush(f, s);
    forget_fd(f->fd);
    sys_close(f->fd);
    if (s->remove)
        sys_unlink(s->path);
    s->open = false;
    return ok ? 0 : -1;
}
static WIN struct file *w_freopen(const char *name, const char *mode, struct file *f) { w_fclose(f); return reopen(name, mode, f); }

static WIN size_t w_fwrite(const void *p, size_t size, size_t n, struct file *f)
{
    struct stream *s = stream_of(f);
    if (!s || !size || !n || n > SIZE_MAX / size)
        return 0;
    return put_bytes(f, s, p, size * n) / size;
}
static WIN size_t w_fread(void *p, size_t size, size_t n, struct file *f)
{
    struct stream *s = stream_of(f);
    if (!s || !size || !n || n > SIZE_MAX / size)
        return 0;
    size_t got = 0, all = size * n;
    int c;
    while (got < all) {
        if (!s->text && !s->writing && s->pushed < 0 && s->can_read && s->len > s->pos) {   /* the quick way */
            size_t k = s->len - s->pos;
            k = k < all - got ? k : all - got;
            memcpy((char *)p + got, s->buf + s->pos, k);
            s->pos += k;
            got += k;
        } else if ((c = get_byte(f, s)) >= 0) {
            ((char *)p)[got++] = c;
        } else {
            break;
        }
    }
    return got / size;
}
static WIN int w_fputc(int c, struct file *f) { struct stream *s = stream_of(f); char b = c; return s && put_bytes(f, s, &b, 1) == 1 ? (uint8_t)b : -1; }
static WIN int w_putchar(int c) { start_streams(); return w_fputc(c, &files[1]); }
static WIN int w_fputs(const char *t, struct file *f) { struct stream *s = stream_of(f); size_t n = str_len(t); return s && put_bytes(f, s, t, n) == n ? 0 : -1; }
static WIN int w_puts(const char *t) { start_streams(); return w_fputs(t, &files[1]) < 0 ? -1 : w_putchar('\n') < 0 ? -1 : 0; }
static WIN int w_fgetc(struct file *f) { struct stream *s = stream_of(f); return s ? get_byte(f, s) : -1; }
static WIN int w_getchar(void) { start_streams(); return w_fgetc(&files[0]); }
static WIN int w_ungetc(int c, struct file *f) { struct stream *s = stream_of(f); if (!s || c < 0 || s->pushed >= 0) return -1; s->eof = false; return s->pushed = (uint8_t)c; }
static WIN char *w_fgets(char *out, int max, struct file *f)
{
    struct stream *s = stream_of(f);
    int n = 0, c = 0;
    if (!s || max < 1)
        return NULL;
    while (n + 1 < max && c != '\n' && (c = get_byte(f, s)) >= 0)
        out[n++] = c;
    out[n] = '\0';
    return n || max == 1 ? out : NULL;
}
static WIN char *w_gets_s(char *out, size_t max)
{
    start_streams();
    char *r = w_fgets(out, max, &files[0]);
    size_t n = r ? str_len(r) : 0;
    if (n && r[n - 1] == '\n')
        r[n - 1] = '\0';
    return r;
}
static WIN char *w_gets(char *out) { return w_gets_s(out, 1 << 20); }
static WIN int w_fputwc(int c, struct file *f) { char b[4]; wchar w = c; struct stream *s = stream_of(f); return s && put_bytes(f, s, b, to_utf8(b, 4, &w, 1)) ? c : 0xFFFF; }
static WIN int w_putwchar(int c) { start_streams(); return w_fputwc(c, &files[1]); }
static WIN int w_fputws(const wchar *t, struct file *f) { char *u = utf8_of(t); int r = w_fputs(u, f); mem_free(u); return r; }
static WIN int w__putws(const wchar *t) { start_streams(); return w_fputws(t, &files[1]) < 0 ? -1 : w_putchar('\n'); }
static WIN int w_fgetwc(struct file *f) { int c = w_fgetc(f); return c < 0 ? 0xFFFF : c; }
static WIN wchar *w_fgetws(wchar *out, int max, struct file *f)
{
    char *line = mem_alloc(max);
    char *r = line && w_fgets(line, max, f) ? line : NULL;
    if (r)
        out[to_wide(out, max - 1, line, str_len(line))] = 0;
    mem_free(line);
    return r ? out : NULL;
}

static WIN int64_t w__ftelli64(struct file *f)
{
    struct stream *s = stream_of(f);
    if (!s)
        return -1;
    int at = sys_seek(f->fd, 0, s->append && s->writing ? SEEK_END : SEEK_CUR);
    return at < 0 ? err(at) : s->writing ? at + s->len : at - (s->len - s->pos) - (s->pushed >= 0);
}
static WIN int w__fseeki64(struct file *f, int64_t by, int whence)
{
    struct stream *s = stream_of(f);
    if (!s)
        return -1;
    if (whence == SEEK_CUR) {
        by += w__ftelli64(f);
        whence = SEEK_SET;
    }
    flush(f, s);
    s->pos = s->len = 0;
    s->pushed = -1;
    s->writing = s->eof = false;
    return err(sys_seek(f->fd, by, whence)) < 0 ? -1 : 0;
}
static WIN int32_t w_ftell(struct file *f) { return w__ftelli64(f); }
static WIN int w_fseek(struct file *f, int32_t by, int whence) { return w__fseeki64(f, by, whence); }
static WIN void w_rewind(struct file *f) { w_fseek(f, 0, SEEK_SET); if (stream_of(f)) stream_of(f)->error = false; }
static WIN int w_fgetpos(struct file *f, int64_t *at) { *at = w__ftelli64(f); return *at < 0 ? -1 : 0; }
static WIN int w_fsetpos(struct file *f, const int64_t *at) { return w__fseeki64(f, *at, SEEK_SET); }
static WIN int w_feof(struct file *f) { struct stream *s = stream_of(f); return s && s->eof && s->pushed < 0; }
static WIN int w_ferror(struct file *f) { struct stream *s = stream_of(f); return s && s->error; }
static WIN void w_clearerr(struct file *f) { struct stream *s = stream_of(f); if (s) s->eof = s->error = false; }
static WIN int w__fileno(struct file *f) { return stream_of(f) ? f->fd : -1; }
static WIN int w_setvbuf(struct file *f, char *b, int mode, size_t n)
{
    struct stream *s = stream_of(f);
    (void)b; (void)n;
    if (!s)
        return -1;
    s->unbuffered = mode == 4;
    s->lines = mode == 0x40;
    return 0;
}
static WIN void w_setbuf(struct file *f, char *b) { w_setvbuf(f, b, b ? 0 : 4, BUF); }

static WIN char *w_tmpnam(char *out)
{
    static char own[32];
    static int n;
    char *p = out ? out : own;
    memcpy(p, "C:\\tmp\\t00000000", 16);
    uint32_t v = (uint32_t)sys_getpid() * 4096 + n++;
    for (int i = 15; i > 7; i--, v >>= 4)
        p[i] = "0123456789abcdef"[v & 15];
    p[16] = '\0';
    return p;
}
static WIN struct file *w_tmpfile(void)
{
    char *name = w_tmpnam(NULL);
    struct file *f = w_fopen(name, "w+b");
    if (f) {
        streams[f - files].remove = true;
        path_in(streams[f - files].path, name);
    }
    return f;
}

static WIN int w_remove(const char *n)
{
    char p[PATH_MAX];
    struct sys_stat st;
    if (!path_in(p, n))
        return err(-ENOENT);
    int r = sys_stat(p, &st);
    return err(r < 0 ? r : st.type == TYPE_DIR ? -EACCES : sys_unlink(p));
}
static WIN int w_rename(const char *a, const char *b)
{
    WIN int (*move)(const char *, const char *) = find_function("MoveFileA");
    if (move(a, b))
        return 0;
    return err(last_error == 2 || last_error == 3 ? -ENOENT : last_error == 183 ? -EEXIST : -EACCES);
}
static WIN int w__mkdir(const char *n) { char p[PATH_MAX]; return err(path_in(p, n) ? sys_mkdir(p) : -ENOENT); }
static WIN int w__rmdir(const char *n)
{
    char p[PATH_MAX];
    struct sys_stat st;
    int r = path_in(p, n) ? sys_stat(p, &st) : -ENOENT;
    return err(r < 0 ? r : st.type != TYPE_DIR ? -ENOTDIR : sys_unlink(p));
}
static WIN int w__chdir(const char *n) { char p[PATH_MAX]; return err(path_in(p, n) ? sys_chdir(p) : -ENOENT); }
static WIN char *w__getcwd(char *out, int max)
{
    char p[PATH_MAX + 8];
    path_out(p, sizeof(p), ".");
    if (!out && !(out = mem_alloc(max = max > (int)sizeof(p) ? max : (int)sizeof(p))))
        return NULL;
    if ((int)str_len(p) >= max)
        return w_errno = ERANGE, NULL;
    return memcpy(out, p, str_len(p) + 1);
}
static WIN int w__access(const char *n, int mode)
{
    char p[PATH_MAX];
    struct sys_stat st;
    (void)mode;
    return err(path_in(p, n) ? sys_stat(p, &st) : -ENOENT) < 0 ? -1 : 0;
}
static WIN char *w__fullpath(char *out, const char *n, size_t max)
{
    char p[PATH_MAX], q[PATH_MAX + 8];
    if (!path_in(p, n && *n ? n : "."))
        return NULL;
    path_out(q, sizeof(q), p);
    if (!out && !(out = mem_alloc(max = sizeof(q))))
        return NULL;
    return str_len(q) < max ? memcpy(out, q, str_len(q) + 1) : (w_errno = ERANGE, NULL);
}

/* ---- file descriptors ---------------------------------------------------- */

static uint32_t text_fds;               /* the ones that translate line ends */
int w_fmode = 0x4000, w_commode;

static WIN int w__open(const char *name, int flags, ...)
{
    char path[PATH_MAX];
    struct sys_stat st;
    if (!path_in(path, name))
        return err(-ENOENT);
    if ((flags & 0x500) == 0x500 && sys_stat(path, &st) == 0)
        return err(-EEXIST);
    int fd = sys_open(path, (flags & 3) | (flags & 8 ? O_APPEND : 0) | (flags & 0x100 ? O_CREAT : 0) | (flags & 0x200 ? O_TRUNC : 0));
    if (fd >= 0)
        text_fds = (text_fds & ~(1u << fd)) | ((flags & 0x8000) || (!(flags & 0x4000) && w_fmode & 0x8000) ? 0 : 1u << fd);
    return err(fd);
}
static WIN int w__close(int fd) { forget_fd(fd); return err(sys_close(fd)); }
static WIN int w__read(int fd, void *buf, unsigned n)
{
    int r = err(sys_read(fd, buf, n)), k = 0;
    if (r <= 0 || fd < 0 || fd > 31 || !(text_fds >> fd & 1))
        return r;
    char *b = buf;
    for (int i = 0; i < r; i++)
        if (b[i] != '\r' || (i + 1 < r && b[i + 1] != '\n'))
            b[k++] = b[i];
    return k ? k : w__read(fd, buf, n);
}
static WIN int w__write(int fd, const void *buf, unsigned n)
{
    const char *p = buf;
    crt_flush_all();
    if (fd < 0 || fd > 31 || !(text_fds >> fd & 1))
        return err(sys_write(fd, buf, n));
    for (unsigned i = 0, from = 0; i <= n; i++) {
        if (i < n && p[i] != '\n')
            continue;
        if (i > from && err(sys_write(fd, p + from, i - from)) < 0)
            return -1;
        if (i < n && err(sys_write(fd, "\r\n", 2)) < 0)
            return -1;
        from = i + 1;
    }
    return n;
}
static WIN int64_t w__lseeki64(int fd, int64_t by, int whence) { return err(sys_seek(fd, by, whence)); }
static WIN int32_t w__lseek(int fd, int32_t by, int whence) { return err(sys_seek(fd, by, whence)); }
static WIN int w__isatty(int fd) { return sys_isatty(fd) ? 0x40 : 0; }
static WIN int w__setmode(int fd, int mode)
{
    if (fd < 0 || fd > 31)
        return err(-EBADF);
    int old = fd < 3 || text_fds >> fd & 1 ? 0x4000 : 0x8000;
    text_fds = (text_fds & ~(1u << fd)) | (fd > 2 && mode & 0x4000 ? 1u << fd : 0);
    for (int i = 3; i < FILES; i++)
        if (streams[i].open && files[i].fd == fd)
            streams[i].text = mode & 0x4000;
    return old;
}
static WIN HANDLE w__get_osfhandle(int fd) { return handle_for_fd(fd); }
static WIN int w__open_osfhandle(HANDLE h, int flags) { (void)flags; return fd_of_handle(h); }

/* struct _stat64: the 32-bit variants differ only in their times and size */
static int file_status(const char *name, int fd, uint8_t *out, bool time64, bool size64)
{
    char p[PATH_MAX];
    struct sys_stat st = { TYPE_FILE, 0 };
    if (name) {
        int r = path_in(p, name) ? sys_stat(p, &st) : -ENOENT;
        if (r < 0)
            return err(r);
    } else {
        int here = sys_seek(fd, 0, SEEK_CUR);
        if (here >= 0) {
            st.size = sys_seek(fd, 0, SEEK_END);
            sys_seek(fd, here, SEEK_SET);
        }
    }
    memset(out, 0, time64 ? size64 ? 56 : 48 : size64 ? 48 : 36);
    uint16_t mode = st.type == TYPE_DIR ? 0x41FF : name || sys_seek(fd, 0, SEEK_CUR) >= 0 ? 0x81FF : 0x2180, one = 1;
    memcpy(out + 6, &mode, 2);
    memcpy(out + 8, &one, 2);
    uint64_t size = st.type == TYPE_DIR ? 0 : st.size, when = 1767225600;       /* 1 January 2026: it isn't recorded */
    memcpy(out + (size64 ? 24 : 20), &size, size64 ? 8 : 4);
    for (int i = 0; i < 3; i++)
        memcpy(out + (size64 ? 32 : 24) + i * (time64 ? 8 : 4), &when, time64 ? 8 : 4);
    return 0;
}
static WIN int w__stat64(const char *n, void *o) { return file_status(n, 0, o, true, true); }
static WIN int w__stat64i32(const char *n, void *o) { return file_status(n, 0, o, true, false); }
static WIN int w__stat32(const char *n, void *o) { return file_status(n, 0, o, false, false); }
static WIN int w__fstat64(int fd, void *o) { return file_status(NULL, fd, o, true, true); }
static WIN int w__fstat64i32(int fd, void *o) { return file_status(NULL, fd, o, true, false); }
static WIN int w__fstat32(int fd, void *o) { return file_status(NULL, fd, o, false, false); }
static WIN int w__wstat64(const wchar *n, void *o) { char *u = utf8_of(n); int r = w__stat64(u, o); mem_free(u); return r; }

/* ---- printf and scanf ---------------------------------------------------- */

static void to_stream(struct sink *s, const char *t, size_t n) { struct file *f = s->to; put_bytes(f, &streams[f - files], t, n); }
static void to_buffer(struct sink *s, const char *t, size_t n)
{
    size_t left = s->count < s->room ? s->room - s->count : 0;
    memcpy((char *)s->to + s->count, t, n < left ? n : left);
}
static void to_growing(struct sink *s, const char *t, size_t n)
{
    if (s->count + n + 1 > s->room) {
        s->room = (s->count + n + 1) * 2;
        s->to = mem_realloc(s->to, s->room);
        if (!s->to)
            die("out of memory");
    }
    memcpy((char *)s->to + s->count, t, n);
}

static int print(struct file *f, int flags, const char *t, win_va ap)
{
    struct stream *st = stream_of(f);
    if (!st)
        return -1;
    bool whole = st->unbuffered;        /* one write for all of it */
    st->unbuffered = false;
    struct sink s = { to_stream, f, 0, 0 };
    int n = format(&s, flags, t, ap);
    st->unbuffered = whole;
    if (whole)
        flush(f, st);
    return st->error ? -1 : n;
}

/* Always counts everything; ends with a NUL if there is room. */
static int print_to(char *out, size_t max, int flags, const char *t, win_va ap)
{
    struct sink s = { to_buffer, out, out ? max : 0, 0 };
    int n = format(&s, flags, t, ap);
    if (out && (size_t)n < max)
        out[n] = '\0';
    return n;
}

static int print_wide(wchar *out, size_t max, int flags, const wchar *t, win_va ap)
{
    char *f = utf8_of(t);
    struct sink s = { to_growing, NULL, 0, 0 };
    int n = format(&s, flags | FMT_WIDE, f, ap);
    size_t units = to_wide(NULL, 0, s.to, n);
    wchar *all = mem_alloc(units * 2 + 2);
    if (!all)
        die("out of memory");
    to_wide(all, units, s.to, n);
    all[units] = 0;
    if (out && max)
        memcpy(out, all, (units + 1 < max ? units + 1 : max) * 2);
    mem_free(all);
    mem_free(s.to);
    mem_free(f);
    return units;
}

static int print_file_wide(struct file *f, int flags, const wchar *t, win_va ap)
{
    char *u = utf8_of(t);
    int n = print(f, flags | FMT_WIDE, u, ap);
    mem_free(u);
    return n;
}

/* CALL(result, last named argument, expression using ap) */
#define VARIADIC(last, expr) win_va ap; __builtin_ms_va_start(ap, last); int r = (expr); __builtin_ms_va_end(ap); return r

static WIN int w_vfprintf(struct file *f, const char *t, win_va ap) { return print(f, 0, t, ap); }
static WIN int w_vprintf(const char *t, win_va ap) { start_streams(); return print(&files[1], 0, t, ap); }
static WIN int w_fprintf(struct file *f, const char *t, ...) { VARIADIC(t, print(f, 0, t, ap)); }
static WIN int w_printf(const char *t, ...) { start_streams(); VARIADIC(t, print(&files[1], 0, t, ap)); }
static WIN int w_vsprintf(char *o, const char *t, win_va ap) { return print_to(o, INT32_MAX, 0, t, ap); }
static WIN int w_sprintf(char *o, const char *t, ...) { VARIADIC(t, print_to(o, INT32_MAX, 0, t, ap)); }
static int old_snprintf(char *o, size_t max, const char *t, win_va ap)     /* -1 when it doesn't fit, unlike C99's */
{
    int n = print_to(o, max, 0, t, ap);
    return o && (size_t)n > max ? -1 : n;
}
static WIN int w__vsnprintf(char *o, size_t max, const char *t, win_va ap) { return old_snprintf(o, max, t, ap); }
static WIN int w__snprintf(char *o, size_t max, const char *t, ...) { VARIADIC(t, old_snprintf(o, max, t, ap)); }
static int new_snprintf(char *o, size_t max, const char *t, win_va ap)
{
    int n = print_to(o, max, FMT_SHORT_EXP, t, ap);
    if (o && max && (size_t)n >= max)
        o[max - 1] = '\0';
    return n;
}
static WIN int w_vsnprintf(char *o, size_t max, const char *t, win_va ap) { return new_snprintf(o, max, t, ap); }
static WIN int w_snprintf(char *o, size_t max, const char *t, ...) { VARIADIC(t, new_snprintf(o, max, t, ap)); }
static WIN int w_sprintf_s(char *o, size_t max, const char *t, ...) { VARIADIC(t, new_snprintf(o, max, t, ap)); }
static WIN int w__scprintf(const char *t, ...) { VARIADIC(t, print_to(NULL, 0, 0, t, ap)); }
static WIN int w__vscprintf(const char *t, win_va ap) { return print_to(NULL, 0, 0, t, ap); }
static WIN int w_wprintf(const wchar *t, ...) { start_streams(); VARIADIC(t, print_file_wide(&files[1], 0, t, ap)); }
static WIN int w_fwprintf(struct file *f, const wchar *t, ...) { VARIADIC(t, print_file_wide(f, 0, t, ap)); }
static WIN int w_vfwprintf(struct file *f, const wchar *t, win_va ap) { return print_file_wide(f, 0, t, ap); }
static WIN int w_vwprintf(const wchar *t, win_va ap) { start_streams(); return print_file_wide(&files[1], 0, t, ap); }
static WIN int w_swprintf(wchar *o, const wchar *t, ...) { VARIADIC(t, print_wide(o, INT32_MAX, 0, t, ap)); }
static int old_snwprintf(wchar *o, size_t max, const wchar *t, win_va ap)
{
    int n = print_wide(o, max, 0, t, ap);
    return o && (size_t)n > max ? -1 : n;
}
static WIN int w__snwprintf(wchar *o, size_t max, const wchar *t, ...) { VARIADIC(t, old_snwprintf(o, max, t, ap)); }
static WIN int w__vsnwprintf(wchar *o, size_t max, const wchar *t, win_va ap) { return old_snwprintf(o, max, t, ap); }

/* ucrt funnels everything through these. Options: 1 = the old count, 2 = C99's */
static WIN int w___stdio_common_vfprintf(uint64_t o, struct file *f, const char *t, void *l, win_va ap) { (void)o; (void)l; return print(f, FMT_SHORT_EXP, t, ap); }
static WIN int w___stdio_common_vfwprintf(uint64_t o, struct file *f, const wchar *t, void *l, win_va ap) { (void)o; (void)l; return print_file_wide(f, FMT_SHORT_EXP, t, ap); }
static WIN int w___stdio_common_vsprintf(uint64_t o, char *out, size_t max, const char *t, void *l, win_va ap)
{
    (void)l;
    int n = print_to(out, max, FMT_SHORT_EXP, t, ap);
    if (!out || (size_t)n < max)
        return n;
    if (max && !(o & 1))
        out[max - 1] = '\0';
    return o & 2 || (o & 1 && (size_t)n == max) ? n : -1;
}
static WIN int w___stdio_common_vsprintf_s(uint64_t o, char *out, size_t max, const char *t, void *l, win_va ap) { (void)o; (void)l; return new_snprintf(out, max, t, ap); }
static WIN int w___stdio_common_vswprintf(uint64_t o, wchar *out, size_t max, const wchar *t, void *l, win_va ap)
{
    (void)l;
    int n = print_wide(out, max, FMT_SHORT_EXP, t, ap);
    if (!out || (size_t)n < max)
        return n;
    if (max)
        out[max - 1] = 0;
    return o & 2 ? n : -1;
}

static int stream_get(struct source *s) { struct file *f = s->from; return get_byte(f, &streams[f - files]); }
static void stream_unget(struct source *s, int c) { w_ungetc(c, s->from); }
static int text_get(struct source *s) { const char **p = (const char **)s->from; return **p ? (uint8_t)*(*p)++ : -1; }
static void text_unget(struct source *s, int c) { (void)c; --*(const char **)s->from; }
static int scan_file(struct file *f, const char *t, win_va ap)
{
    struct source s = { stream_get, stream_unget, f, 0 };
    return stream_of(f) ? scan(&s, false, t, ap) : -1;
}
static int scan_text(const char *text, const char *t, win_va ap)
{
    struct source s = { text_get, text_unget, &text, 0 };
    return scan(&s, false, t, ap);
}
static WIN int w_scanf(const char *t, ...) { start_streams(); VARIADIC(t, scan_file(&files[0], t, ap)); }
static WIN int w_fscanf(struct file *f, const char *t, ...) { VARIADIC(t, scan_file(f, t, ap)); }
static WIN int w_sscanf(const char *s, const char *t, ...) { VARIADIC(t, scan_text(s, t, ap)); }
static WIN int w_vsscanf(const char *s, const char *t, win_va ap) { return scan_text(s, t, ap); }
static WIN int w_vfscanf(struct file *f, const char *t, win_va ap) { return scan_file(f, t, ap); }
static WIN int w___stdio_common_vfscanf(uint64_t o, struct file *f, const char *t, void *l, win_va ap) { (void)o; (void)l; return scan_file(f, t, ap); }
static WIN int w___stdio_common_vsscanf(uint64_t o, const char *s, size_t n, const char *t, void *l, win_va ap) { (void)o; (void)n; (void)l; return scan_text(s, t, ap); }

/* ---- the keyboard, a key at a time --------------------------------------- */

static int second_half;
static WIN int w__getch(void)
{
    if (second_half) {
        int k = second_half;
        second_half = 0;
        return k;
    }
    crt_flush_all();
    int k = sys_getkey();
    static const uint8_t arrows[] = { 72, 80, 75, 77, 71, 79, 73, 81, 83 };     /* from 0x80, as AlkalineOS numbers them */
    if (k >= 0x80 && k < 0x80 + (int)sizeof(arrows)) {
        second_half = arrows[k - 0x80];
        return 0xE0;
    }
    return k == '\n' ? '\r' : k;
}
static WIN int w__putch(int c) { char b = c; crt_flush_all(); sys_write(1, &b, 1); return c; }
static WIN int w__getche(void) { int c = w__getch(); w__putch(c == '\r' ? '\n' : c); return c; }
static WIN int w__kbhit(void) { crt_flush_all(); return second_half || sys_kbhit(); }
static WIN int w__cputs(const char *s) { crt_flush_all(); sys_write(1, s, str_len(s)); return 0; }

/* ---- memory and strings -------------------------------------------------- */

static void *checked(void *p) { if (!p) w_errno = ENOMEM; return p; }
static WIN void *w_malloc(size_t n) { return checked(mem_alloc(n)); }
static WIN void *w_calloc(size_t a, size_t b) { return checked(b && a > SIZE_MAX / b ? NULL : mem_zalloc(a * b)); }
static WIN void *w_realloc(void *p, size_t n) { if (p && !n) { mem_free(p); return NULL; } return checked(mem_realloc(p, n)); }
static WIN void w_free(void *p) { mem_free(p); }
static WIN size_t w__msize(void *p) { return mem_size(p); }
static WIN void *w__aligned_malloc(size_t n, size_t align)
{
    align = align < 16 ? 16 : align;
    char *p = checked(mem_alloc(n + align + 16));
    if (!p)
        return NULL;
    char *q = (char *)(((uintptr_t)p + 16 + align - 1) & ~(align - 1));
    ((void **)q)[-1] = p;
    return q;
}
static WIN void w__aligned_free(void *p) { if (p) mem_free(((void **)p)[-1]); }

static WIN void *w_memcpy(void *d, const void *s, size_t n) { return memmove(d, s, n); }
static WIN void *w_memset(void *d, int c, size_t n) { return memset(d, c, n); }
static WIN int w_memcmp(const void *a, const void *b, size_t n) { return memcmp(a, b, n); }
static WIN void *w_memchr(const void *p, int c, size_t n) { for (const uint8_t *s = p; n--; s++) if (*s == (uint8_t)c) return (void *)s; return NULL; }
static WIN int w_memcpy_s(void *d, size_t max, const void *s, size_t n) { if (n > max) return ERANGE; memmove(d, s, n); return 0; }

static bool range(int c, int a, int b) { return c >= a && c <= b; }
static int upper(int c) { return range(c, 'a', 'z') ? c - 32 : c; }

/* Every string function twice, for char and for wide characters */
#define STRINGS(T, C, U, len_, cpy_, ncpy_, cat_, ncat_, cmp_, ncmp_, icmp_, nicmp_, chr_, rchr_, str_, spn_, cspn_, brk_, tok_s_, tok_, \
                dup_, lwr_, upr_, rev_, cpy_s_, cat_s_, nlen_, ncpy_s_, ncat_s_) \
static WIN size_t w_##len_(const T *s) { size_t n = 0; while (s[n]) n++; return n; } \
static WIN size_t w_##nlen_(const T *s, size_t max) { size_t n = 0; while (n < max && s[n]) n++; return n; } \
static WIN T *w_##cpy_(T *d, const T *s) { for (size_t i = 0; (d[i] = s[i]); i++) ; return d; } \
static WIN T *w_##ncpy_(T *d, const T *s, size_t n) { size_t i = 0; for (; i < n && s[i]; i++) d[i] = s[i]; for (; i < n; i++) d[i] = 0; return d; } \
static WIN T *w_##cat_(T *d, const T *s) { w_##cpy_(d + w_##len_(d), s); return d; } \
static WIN T *w_##ncat_(T *d, const T *s, size_t n) { T *e = d + w_##len_(d); while (n-- && *s) *e++ = *s++; *e = 0; return d; } \
static WIN int w_##ncmp_(const T *a, const T *b, size_t n) { for (; n; n--, a++, b++) if (*a != *b || !*a) return (int)(U)*a - (int)(U)*b; return 0; } \
static WIN int w_##cmp_(const T *a, const T *b) { int r = w_##ncmp_(a, b, SIZE_MAX); return (r > 0) - (r < 0); } \
static WIN int w_##nicmp_(const T *a, const T *b, size_t n) { for (; n; n--, a++, b++) if (lower((U)*a) != lower((U)*b) || !*a) return lower((U)*a) - lower((U)*b); return 0; } \
static WIN int w_##icmp_(const T *a, const T *b) { return w_##nicmp_(a, b, SIZE_MAX); } \
static WIN T *w_##chr_(const T *s, C c) { for (;; s++) { if (*s == (T)c) return (T *)s; if (!*s) return NULL; } } \
static WIN T *w_##rchr_(const T *s, C c) { const T *r = NULL; for (;; s++) { if (*s == (T)c) r = s; if (!*s) return (T *)r; } } \
static WIN T *w_##str_(const T *s, const T *f) { size_t n = w_##len_(f); for (;; s++) { if (!w_##ncmp_(s, f, n)) return (T *)s; if (!*s) return NULL; } } \
static WIN size_t w_##spn_(const T *s, const T *set) { size_t n = 0; while (s[n] && w_##chr_(set, s[n])) n++; return n; } \
static WIN size_t w_##cspn_(const T *s, const T *set) { size_t n = 0; while (s[n] && !w_##chr_(set, s[n])) n++; return n; } \
static WIN T *w_##brk_(const T *s, const T *set) { s += w_##cspn_(s, set); return *s ? (T *)s : NULL; } \
static WIN T *w_##tok_s_(T *s, const T *set, T **at) { \
    s = s ? s : *at; if (!s) return NULL; s += w_##spn_(s, set); if (!*s) { *at = s; return NULL; } \
    T *e = s + w_##cspn_(s, set); *at = *e ? e + 1 : e; *e = 0; return s; } \
static WIN T *w_##tok_(T *s, const T *set) { static T *at; return w_##tok_s_(s, set, &at); } \
static WIN T *w_##dup_(const T *s) { if (!s) return NULL; size_t n = (w_##len_(s) + 1) * sizeof(T); T *d = checked(mem_alloc(n)); return d ? memcpy(d, s, n) : NULL; } \
static WIN T *w_##lwr_(T *s) { for (T *p = s; *p; p++) *p = lower((U)*p); return s; } \
static WIN T *w_##upr_(T *s) { for (T *p = s; *p; p++) *p = upper((U)*p); return s; } \
static WIN T *w_##rev_(T *s) { for (size_t i = 0, n = w_##len_(s); i < n / 2; i++) { T t = s[i]; s[i] = s[n - 1 - i]; s[n - 1 - i] = t; } return s; } \
static WIN int w_##ncpy_s_(T *d, size_t max, const T *s, size_t n) { \
    if (!d || !max) { return EINVAL; } size_t k = s ? w_##nlen_(s, n) : 0; bool cut = n == SIZE_MAX && k >= max; k = cut ? max - 1 : k; \
    if (!s || k >= max) { *d = 0; return s ? ERANGE : EINVAL; } memcpy(d, s, k * sizeof(T)); d[k] = 0; return cut ? 80 : 0; } \
static WIN int w_##cpy_s_(T *d, size_t max, const T *s) { return w_##ncpy_s_(d, max, s, SIZE_MAX - 1); } \
static WIN int w_##ncat_s_(T *d, size_t max, const T *s, size_t n) { size_t k = d ? w_##nlen_(d, max) : 0; return !d || k == max ? EINVAL : w_##ncpy_s_(d + k, max - k, s, n); } \
static WIN int w_##cat_s_(T *d, size_t max, const T *s) { return w_##ncat_s_(d, max, s, SIZE_MAX - 1); }

STRINGS(char, int, uint8_t, strlen, strcpy, strncpy, strcat, strncat, strcmp, strncmp, _stricmp, _strnicmp, strchr, strrchr, strstr, strspn,
        strcspn, strpbrk, strtok_s, strtok, _strdup, _strlwr, _strupr, _strrev, strcpy_s, strcat_s, strnlen, strncpy_s, strncat_s)
STRINGS(wchar, wchar, uint16_t, wcslen, wcscpy, wcsncpy, wcscat, wcsncat, wcscmp, wcsncmp, _wcsicmp, _wcsnicmp, wcschr, wcsrchr, wcsstr, wcsspn,
        wcscspn, wcspbrk, wcstok_s, wcstok, _wcsdup, _wcslwr, _wcsupr, _wcsrev, wcscpy_s, wcscat_s, wcsnlen, wcsncpy_s, wcsncat_s)

static WIN int w_strcoll(const char *a, const char *b) { return w_strcmp(a, b); }
static WIN size_t w_strxfrm(char *d, const char *s, size_t n) { size_t k = str_len(s); if (n) w_strncpy(d, s, n); return k; }

#define CLASS(name, test) static WIN int w_##name(int c) { return test; }
CLASS(isdigit, range(c, '0', '9')) CLASS(isupper, range(c, 'A', 'Z')) CLASS(islower, range(c, 'a', 'z'))
CLASS(isalpha, range(lower(c), 'a', 'z')) CLASS(isalnum, range(lower(c), 'a', 'z') || range(c, '0', '9'))
CLASS(isxdigit, range(c, '0', '9') || range(lower(c), 'a', 'f')) CLASS(isspace, c == ' ' || range(c, 9, 13))
CLASS(isprint, range(c, 32, 126)) CLASS(isgraph, range(c, 33, 126)) CLASS(iscntrl, range(c, 0, 31) || c == 127)
CLASS(ispunct, range(c, 33, 126) && !range(lower(c), 'a', 'z') && !range(c, '0', '9')) CLASS(tolower, lower(c)) CLASS(toupper, upper(c))
CLASS(__isascii, range(c, 0, 127))

static uint64_t parse(const char *s, char **end, int base, bool *minus, bool *any, bool *over)
{
    const char *p = s;
    uint64_t v = 0;
    *any = *over = false;
    while (w_isspace((uint8_t)*p))
        p++;
    *minus = *p == '-';
    p += *p == '-' || *p == '+';
    if ((!base || base == 16) && p[0] == '0' && lower(p[1]) == 'x' && w_isxdigit((uint8_t)p[2])) {
        p += 2;
        base = 16;
    }
    base = base ? base : *p == '0' ? 8 : 10;
    for (;; p++) {
        int c = lower((uint8_t)*p), d = range(c, '0', '9') ? c - '0' : range(c, 'a', 'z') ? c - 'a' + 10 : 99;
        if (d >= base)
            break;
        *any = true;
        *over |= __builtin_mul_overflow(v, (uint64_t)base, &v) | __builtin_add_overflow(v, (uint64_t)d, &v);
    }
    if (end)
        *end = (char *)(*any ? p : s);
    return v;
}
static int64_t parse_signed(const char *s, char **end, int base, int64_t most)
{
    bool minus, any, over;
    uint64_t v = parse(s, end, base, &minus, &any, &over);
    if (over || v > (uint64_t)most + minus) {
        w_errno = ERANGE;
        return minus ? -most - 1 : most;
    }
    return minus ? -v : v;
}
static uint64_t parse_unsigned(const char *s, char **end, int base, uint64_t most)
{
    bool minus, any, over;
    uint64_t v = parse(s, end, base, &minus, &any, &over);
    if (over || v > most) {
        w_errno = ERANGE;
        return most;
    }
    return minus ? -v & most : v;
}
static WIN int32_t w_strtol(const char *s, char **e, int b) { return parse_signed(s, e, b, INT32_MAX); }
static WIN int64_t w_strtoll(const char *s, char **e, int b) { return parse_signed(s, e, b, INT64_MAX); }
static WIN uint32_t w_strtoul(const char *s, char **e, int b) { return parse_unsigned(s, e, b, UINT32_MAX); }
static WIN uint64_t w_strtoull(const char *s, char **e, int b) { return parse_unsigned(s, e, b, UINT64_MAX); }
static WIN double w_strtod(const char *s, char **e) { return parse_double(s, e); }
static WIN float w_strtof(const char *s, char **e) { return parse_double(s, e); }
static WIN int w_atoi(const char *s) { return w_strtol(s, NULL, 10); }
static WIN int64_t w_atoll(const char *s) { return w_strtoll(s, NULL, 10); }
static WIN double w_atof(const char *s) { return parse_double(s, NULL); }
static WIN int w__wtoi(const wchar *s) { char *u = utf8_of(s); int r = w_atoi(u); mem_free(u); return r; }
static WIN int32_t w_wcstol(const wchar *s, wchar **e, int b)
{
    char *u = utf8_of(s), *end;
    int32_t r = w_strtol(u, &end, b);
    if (e)
        *e = (wchar *)s + (end - u);
    mem_free(u);
    return r;
}
static char *digits(uint64_t v, bool minus, char *out, unsigned base)
{
    char t[65];
    int n = 0, k = 0;
    do
        t[n++] = "0123456789abcdefghijklmnopqrstuvwxyz"[v % base];
    while (v /= base);
    if (minus)
        out[k++] = '-';
    while (n)
        out[k++] = t[--n];
    out[k] = '\0';
    return out;
}
static WIN char *w__itoa(int v, char *o, int b) { return digits(b == 10 && v < 0 ? -(int64_t)v : (uint32_t)v, b == 10 && v < 0, o, b); }
static WIN char *w__ultoa(uint32_t v, char *o, int b) { return digits(v, false, o, b); }
static WIN char *w__i64toa(int64_t v, char *o, int b) { return digits(b == 10 && v < 0 ? -(uint64_t)v : (uint64_t)v, b == 10 && v < 0, o, b); }
static WIN char *w__ui64toa(uint64_t v, char *o, int b) { return digits(v, false, o, b); }

static WIN size_t w_mbstowcs(wchar *o, const char *s, size_t n)
{
    size_t len = str_len(s), need = to_wide(NULL, 0, s, len);
    if (!o)
        return need;
    size_t got = to_wide(o, n, s, len);
    if (got < n)
        o[got] = 0;
    return got < n ? got : n;
}
static WIN size_t w_wcstombs(char *o, const wchar *s, size_t n)
{
    size_t len = wstr_len(s), need = to_utf8(NULL, 0, s, len);
    if (!o)
        return need;
    size_t got = to_utf8(o, n, s, len);
    if (got < n)
        o[got] = '\0';
    return got < n ? got : n;
}
static WIN int w_mbtowc(wchar *o, const char *s, size_t n) { if (!s || !n) return 0; if (o) *o = (uint8_t)*s; return *s != 0; }
static WIN int w_wctomb(char *o, wchar c) { return o ? (int)to_utf8(o, 5, &c, 1) : 0; }

/* ---- odds and ends of the standard library ------------------------------- */

typedef WIN int (*comparer)(const void *, const void *);
static void swap(uint8_t *a, uint8_t *b, size_t n) { while (n--) { uint8_t t = *a; *a++ = *b; *b++ = t; } }
static WIN void w_qsort(void *base, size_t n, size_t size, comparer cmp)       /* heapsort: never slow, never deep */
{
    uint8_t *b = base;
    for (size_t start = n / 2, end = n; end > 1;) {
        if (start)
            start--;
        else
            swap(b, b + --end * size, size);
        for (size_t root = start, child; (child = 2 * root + 1) < end; root = child) {
            if (child + 1 < end && cmp(b + child * size, b + (child + 1) * size) < 0)
                child++;
            if (cmp(b + root * size, b + child * size) >= 0)
                break;
            swap(b + root * size, b + child * size, size);
        }
    }
}
static WIN void *w_bsearch(const void *key, const void *base, size_t n, size_t size, comparer cmp)
{
    const uint8_t *b = base;
    while (n) {
        const uint8_t *mid = b + n / 2 * size;
        int c = cmp(key, mid);
        if (!c)
            return (void *)mid;
        if (c > 0) {
            b = mid + size;
            n--;
        }
        n /= 2;
    }
    return NULL;
}

static uint32_t seed = 1;
static WIN void w_srand(unsigned s) { seed = s; }
static WIN int w_rand(void) { seed = seed * 214013 + 2531011; return seed >> 16 & 0x7FFF; }    /* the same numbers as on Windows */
static WIN int w_rand_s(unsigned *out)
{
    static uint64_t x;
    uint32_t a, d;
    __asm__ volatile("rdtsc" : "=a"(a), "=d"(d));
    x = (x ^ ((uint64_t)d << 32 | a)) * 0x9E3779B97F4A7C15ull;
    x ^= x >> 29;
    *out = x >> 16;
    return 0;
}
static WIN int w_abs(int v) { return v < 0 ? -v : v; }
static WIN int64_t w_llabs(int64_t v) { return v < 0 ? -v : v; }
static WIN uint64_t w_div(int a, int b) { return (uint32_t)(a / b) | (uint64_t)(uint32_t)(a % b) << 32; }

static WIN char *w_getenv(const char *n) { return (char *)env_get(n); }
static WIN int w__putenv(const char *s)
{
    char name[128];
    size_t n = 0;
    while (s[n] && s[n] != '=' && n < 127)
        name[n] = s[n], n++;
    name[n] = '\0';
    return s[n] == '=' && env_set(name, s[n + 1] ? s + n + 1 : NULL) ? 0 : -1;
}
static WIN int w__putenv_s(const char *n, const char *v) { return env_set(n, *v ? v : NULL) ? 0 : EINVAL; }

static WIN char *w_strerror(int e)
{
    static const char *const text[] = { [0] = "No error", [1] = "Operation not permitted", [2] = "No such file or directory",
        [5] = "Input/output error", [9] = "Bad file descriptor", [12] = "Not enough space", [13] = "Permission denied",
        [16] = "Resource device", [17] = "File exists", [20] = "Not a directory", [21] = "Is a directory", [22] = "Invalid argument",
        [24] = "Too many open files", [28] = "No space left on device", [33] = "Domain error", [34] = "Result too large" };
    return (char *)(e >= 0 && e < (int)(sizeof(text) / sizeof(text[0])) && text[e] ? text[e] : e == 41 || e == 39 ? "Directory not empty" : "Unknown error");
}
static WIN void w_perror(const char *s)
{
    int e = w_errno;
    start_streams();
    if (s && *s) {
        w_fputs(s, &files[2]);
        w_fputs(": ", &files[2]);
    }
    w_fputs(w_strerror(e), &files[2]);
    w_fputs("\n", &files[2]);
}
static WIN int w_strerror_s(char *o, size_t n, int e) { return w_strcpy_s(o, n, w_strerror(e)); }

/* ---- time ---------------------------------------------------------------- */

struct tm { int sec, min, hour, mday, mon, year, wday, yday, isdst; };
static WIN int64_t w__time64(int64_t *out) { int64_t t = now_filetime() / 10000000 - 11644473600; if (out) *out = t; return t; }
static WIN int32_t w__time32(int32_t *out) { int32_t t = w__time64(NULL); if (out) *out = t; return t; }
static WIN int32_t w_clock(void) { return sys_uptime(); }

static int days_before(int year, int month)     /* in that year */
{
    static const short before[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334, 365 };
    return before[month] + (month > 1 && ((year % 4 == 0 && year % 100) || year % 400 == 0));
}
static int64_t year_start(int64_t y) { y--; return y * 365 + y / 4 - y / 100 + y / 400 - 719162; }     /* days since 1970 */

static int split(int64_t t, struct tm *o)
{
    if (t < 0 || t > 32535215999)
        return w_errno = EINVAL;
    int64_t days = t / 86400, y = 1970 + days / 366;
    int s = t % 86400;
    while (year_start(y + 1) <= days)
        y++;
    int d = days - year_start(y), m = 0;
    while (days_before(y, m + 1) <= d)
        m++;
    *o = (struct tm){ s % 60, s / 60 % 60, s / 3600, d - days_before(y, m) + 1, m, y - 1900, (days + 4) % 7, d, 0 };
    return 0;
}
static struct tm shared_tm;
static WIN struct tm *w__gmtime64(const int64_t *t) { return split(*t, &shared_tm) ? NULL : &shared_tm; }
static WIN struct tm *w__gmtime32(const int32_t *t) { return split(*t, &shared_tm) ? NULL : &shared_tm; }
static WIN int w__gmtime64_s(struct tm *o, const int64_t *t) { return split(*t, o); }
static WIN int64_t w__mktime64(struct tm *t)
{
    int64_t y = t->year + 1900ll + t->mon / 12;
    int m = t->mon % 12;
    if (m < 0) {
        m += 12;
        y--;
    }
    int64_t v = (year_start(y) + days_before(y, m) + t->mday - 1) * 86400 + t->hour * 3600ll + t->min * 60ll + t->sec;
    return split(v, t) ? -1 : v;
}
static WIN double w__difftime64(int64_t a, int64_t b) { return a - b; }

static const char *const day_names[] = { "Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday" };
static const char *const month_names[] = { "January", "February", "March", "April", "May", "June", "July", "August", "September",
                                           "October", "November", "December" };
static WIN size_t w_strftime(char *out, size_t max, const char *f, const struct tm *t)
{
    size_t n = 0;
    for (; *f; f++) {
        char b[48];
        const char *s = b;
        int hour = t->hour % 12 ? t->hour % 12 : 12;
        b[0] = *f;
        b[1] = '\0';
        if (*f == '%') {
            f += f[1] == '#';
            switch (*++f) {
            case 'Y': w_sprintf(b, "%d", t->year + 1900); break;
            case 'y': w_sprintf(b, "%02d", t->year % 100); break;
            case 'm': w_sprintf(b, "%02d", t->mon + 1); break;
            case 'd': w_sprintf(b, "%02d", t->mday); break;
            case 'e': w_sprintf(b, "%2d", t->mday); break;
            case 'H': w_sprintf(b, "%02d", t->hour); break;
            case 'I': w_sprintf(b, "%02d", hour); break;
            case 'M': w_sprintf(b, "%02d", t->min); break;
            case 'S': w_sprintf(b, "%02d", t->sec); break;
            case 'j': w_sprintf(b, "%03d", t->yday + 1); break;
            case 'w': w_sprintf(b, "%d", t->wday); break;
            case 'p': s = t->hour < 12 ? "AM" : "PM"; break;
            case 'A': s = day_names[t->wday % 7]; break;
            case 'a': w_sprintf(b, "%.3s", day_names[t->wday % 7]); break;
            case 'B': s = month_names[t->mon % 12]; break;
            case 'b': case 'h': w_sprintf(b, "%.3s", month_names[t->mon % 12]); break;
            case 'F': w_sprintf(b, "%d-%02d-%02d", t->year + 1900, t->mon + 1, t->mday); break;
            case 'D': case 'x': w_sprintf(b, "%02d/%02d/%02d", t->mon + 1, t->mday, t->year % 100); break;
            case 'T': case 'X': w_sprintf(b, "%02d:%02d:%02d", t->hour, t->min, t->sec); break;
            case 'R': w_sprintf(b, "%02d:%02d", t->hour, t->min); break;
            case 'c': w_sprintf(b, "%.3s %.3s %2d %02d:%02d:%02d %d", day_names[t->wday % 7], month_names[t->mon % 12], t->mday,
                                t->hour, t->min, t->sec, t->year + 1900); break;
            case 'Z': s = "UTC"; break;
            case 'z': s = "+0000"; break;
            case 'n': s = "\n"; break;
            case 't': s = "\t"; break;
            case '%': s = "%"; break;
            case '\0': f--; s = ""; break;
            default: s = ""; break;
            }
        }
        size_t k = str_len(s);
        if (n + k >= max)
            return 0;
        memcpy(out + n, s, k);
        n += k;
    }
    if (max)
        out[n] = '\0';
    return n;
}
static WIN char *w_asctime(const struct tm *t) { static char b[32]; w_strftime(b, sizeof(b), "%a %b %d %H:%M:%S %Y\n", t); return b; }
static WIN char *w__ctime64(const int64_t *t) { struct tm x; return split(*t, &x) ? NULL : w_asctime(&x); }

/* ---- starting and stopping ----------------------------------------------- */

typedef WIN void (*callback)(void);
typedef WIN int (*int_callback)(void);
static callback *at_exit;
static int exits, exit_room;

static WIN callback w__onexit(callback f)
{
    if (exits == exit_room) {
        callback *more = mem_realloc(at_exit, (exit_room + 32) * sizeof(*more));
        if (!more)
            return NULL;
        at_exit = more;
        exit_room += 32;
    }
    return at_exit[exits++] = f;
}
static WIN int w_atexit(callback f) { return w__onexit(f) ? 0 : -1; }

static void run_exits(void)
{
    while (exits)
        at_exit[--exits]();
}
_Noreturn void quit(int code)
{
    static bool busy;
    if (!busy) {
        busy = true;
        run_exits();
        call_tls(0);
    }
    crt_flush_all();
    for (int i = 3; i < FILES; i++)
        if (streams[i].open && streams[i].remove)
            w_fclose(&files[i]);
    sys_exit(code & 0xFF);              /* AlkalineOS shows 0 - 255 */
}
static WIN void w_exit(int code) { quit(code); }
static WIN void w__exit(int code) { crt_flush_all(); sys_exit(code & 0xFF); }
static WIN void w__cexit(void) { run_exits(); crt_flush_all(); }
static WIN void nothing(void) { }
static WIN int zero(void) { return 0; }
static WIN int one(void) { return 1; }

typedef WIN void (*handler)(int);
static handler handlers[32];
static WIN void *w_signal(int s, void *f) { if (s < 0 || s >= 32) return (void *)-1; void *old = handlers[s]; handlers[s] = f; return old; }
static WIN int w_raise(int s)
{
    if (s < 0 || s >= 32)
        return -1;
    handler f = handlers[s];
    if ((uintptr_t)f == 1)
        return 0;
    if (!f) {
        crt_flush_all();
        sys_exit(3);
    }
    handlers[s] = NULL;
    f(s);
    return 0;
}
static WIN void w_abort(void) { w_raise(22); crt_flush_all(); sys_exit(3); }
static WIN void w__assert(const char *what, const char *file, unsigned line)
{ die("assertion failed: %s, file %s, line %d", what, file, line); }
static WIN void w__wassert(const wchar *what, const wchar *file, unsigned line) { w__assert(utf8_of(what), utf8_of(file), line); }
static WIN void w__amsg_exit(int code) { die("the program's C library gave up (error %d)", code); }
static WIN void w__purecall(void) { die("the program called a pure virtual function"); }
static WIN void w__invoke_watson(void *a, void *b, void *c, unsigned d, uintptr_t e) { (void)a; (void)b; (void)c; (void)d; (void)e; die("the program passed a bad argument to its C library"); }
static WIN void w___report_gsfailure(void) { die("the program overran a buffer on its stack"); }
static WIN int w_system(const char *c) { return c ? err(-ENOENT) : 0; }

static WIN void w__initterm(callback *f, callback *end) { for (; f < end; f++) if (*f) (*f)(); }
static WIN int w__initterm_e(int_callback *f, int_callback *end) { int r = 0; for (; f < end && !r; f++) if (*f) r = (*f)(); return r; }

static wchar **wide_environment(void)
{
    static wchar **w;
    if (!w && (w = mem_zalloc(130 * sizeof(*w))))
        for (int i = 0; i < environment_count; i++)
            w[i] = wide_of(environment[i]);
    return w;
}
static WIN int w___getmainargs(int *argc, char ***argv, char ***env, int wild, void *info)
{ (void)wild; (void)info; start_streams(); *argc = arg_count; *argv = arg_values; *env = environment; return 0; }
static WIN int w___wgetmainargs(int *argc, wchar ***argv, wchar ***env, int wild, void *info)
{ (void)wild; (void)info; start_streams(); *argc = arg_count; *argv = warg_values; *env = wide_environment(); return 0; }
static WIN char **initial_environment(void) { start_streams(); return environment; }
static WIN wchar **initial_wide_environment(void) { start_streams(); return wide_environment(); }
static WIN int *p_argc(void) { return &arg_count; }
static WIN char ***p_argv(void) { return &arg_values; }
static WIN wchar ***p_wargv(void) { return &warg_values; }
static WIN char ***p_environ(void) { return &environment; }
static WIN char **p_acmdln(void) { return &command_line; }
static WIN wchar **p_wcmdln(void) { return &wcommand_line; }
static WIN int *p_fmode(void) { return &w_fmode; }
static WIN int *p_commode(void) { return &w_commode; }
static WIN int w__set_fmode(int m) { w_fmode = m; return 0; }

/* ucrt's lists of functions to run at the end */
struct onexit_table { callback *first, *last, *end; };
static WIN int w__initialize_onexit_table(struct onexit_table *t) { t->first = t->last = t->end = NULL; return 0; }
static WIN int w__register_onexit_function(struct onexit_table *t, callback f)
{
    if (t->last == t->end) {
        size_t n = t->end - t->first;
        callback *more = mem_realloc(t->first, (n + 32) * sizeof(*more));
        if (!more)
            return -1;
        t->first = more;
        t->last = more + n;
        t->end = more + n + 32;
    }
    *t->last++ = f;
    return 0;
}
static WIN int w__execute_onexit_table(struct onexit_table *t) { while (t->last > t->first) (*--t->last)(); return 0; }

static WIN unsigned w__controlfp(unsigned v, unsigned mask) { (void)v; (void)mask; return 0x9001F; }
static WIN int w__controlfp_s(unsigned *now, unsigned v, unsigned mask) { (void)v; (void)mask; if (now) *now = 0x9001F; return 0; }
static WIN void w__fpreset(void) { uint32_t mx = 0x1F80; __asm__ volatile("fninit; ldmxcsr %0" : : "m"(mx)); }

static struct { char *point, *thousands, *grouping, *currency[7]; char numbers[8]; wchar *wide[8]; } locale =
    { ".", "", "", { "", "", "", "", "", "", "" }, { 127, 127, 127, 127, 127, 127, 127, 127 }, { L"." , L"", L"", L"", L"", L"", L"", L"" } };
static WIN void *w_localeconv(void) { return &locale; }
static WIN char *w_setlocale(int c, const char *l) { (void)c; return !l || !*l || !str_cmp(l, "C") || !str_cmp(l, "POSIX") || !str_cmp(l, ".UTF-8") || !str_cmp(l, ".utf8") ? "C" : NULL; }
static WIN unsigned w____lc_codepage_func(void) { return 65001; }
static WIN int w____mb_cur_max_func(void) { return 4; }

/* The start of exception handling: enough for programs that only prepare for it */
static WIN int w___C_specific_handler(void *a, void *b, void *c, void *d) { (void)a; (void)b; (void)c; (void)d; return 1; }
static WIN void w__CxxThrowException(void *o, void *t) { (void)o; (void)t; die("%s threw a C++ exception, which isn't supported yet", program.path); }

static char **narrow_env_data = NULL;
static int adjust_fdiv;

#define F(name) { #name, w_##name }
#define AS(name, other) { #name, w_##other }
const struct function crt_functions[] = {
    F(_errno), F(__iob_func), F(__acrt_iob_func), { "_iob", files }, F(fopen), F(fopen_s), F(_fsopen), F(_wfopen), F(_wfopen_s), F(_fdopen),
    AS(fdopen, _fdopen), F(freopen), F(fclose), F(fflush), F(fwrite), F(fread), F(fputc), AS(putc, fputc), F(putchar), F(fputs), F(puts), F(fgetc),
    AS(getc, fgetc), F(getchar), F(ungetc), F(fgets), F(gets), F(gets_s), F(fputwc), AS(putwc, fputwc), F(putwchar), F(fputws), F(_putws),
    F(fgetwc), AS(getwc, fgetwc), F(fgetws), F(_ftelli64), F(_fseeki64), F(ftell), F(fseek), F(rewind), F(fgetpos), F(fsetpos), F(feof),
    F(ferror), F(clearerr), F(_fileno), AS(fileno, _fileno), F(setvbuf), F(setbuf), F(tmpnam), F(tmpfile), F(remove), F(rename), F(_mkdir),
    F(_rmdir), F(_chdir), F(_getcwd), F(_access), F(_fullpath), AS(_unlink, remove), AS(unlink, remove), AS(mkdir, _mkdir), AS(rmdir, _rmdir),
    AS(chdir, _chdir), AS(getcwd, _getcwd), AS(access, _access),
    F(_open), F(_close), F(_read), F(_write), F(_lseek), F(_lseeki64), F(_isatty), F(_setmode), AS(open, _open), AS(close, _close), AS(read, _read),
    AS(write, _write), AS(lseek, _lseek), AS(isatty, _isatty), AS(setmode, _setmode), F(_get_osfhandle), F(_open_osfhandle),
    F(_stat64), F(_stat64i32), F(_stat32), AS(_stat, _stat64i32), AS(_stati64, _stat64), F(_fstat64), F(_fstat64i32), F(_fstat32),
    AS(_fstat, _fstat64i32), AS(_fstati64, _fstat64), F(_wstat64),
    F(vfprintf), F(vprintf), F(fprintf), F(printf), F(vsprintf), F(sprintf), F(_vsnprintf), F(_snprintf), F(vsnprintf), F(snprintf), F(sprintf_s),
    F(_scprintf), F(_vscprintf), F(wprintf), F(fwprintf), F(vfwprintf), F(vwprintf), F(swprintf), AS(_swprintf, swprintf), F(_snwprintf),
    F(_vsnwprintf), F(__stdio_common_vfprintf), F(__stdio_common_vfwprintf), F(__stdio_common_vsprintf), F(__stdio_common_vsprintf_s),
    F(__stdio_common_vswprintf), F(scanf), F(fscanf), F(sscanf), F(vsscanf), F(vfscanf), F(__stdio_common_vfscanf), F(__stdio_common_vsscanf),
    F(_getch), F(_getche), F(_putch), F(_kbhit), F(_cputs), AS(getch, _getch), AS(kbhit, _kbhit), AS(putch, _putch), AS(getche, _getche),
    F(malloc), F(calloc), F(realloc), F(free), F(_msize), F(_aligned_malloc), F(_aligned_free), F(memcpy), AS(memmove, memcpy), F(memset), F(memcmp),
    F(memchr), F(memcpy_s), AS(memmove_s, memcpy_s),
    F(strlen), F(strnlen), F(strcpy), F(strncpy), F(strcat), F(strncat), F(strcmp), F(strncmp), F(_stricmp), F(_strnicmp), F(strchr), F(strrchr),
    F(strstr), F(strspn), F(strcspn), F(strpbrk), F(strtok), F(strtok_s), F(_strdup), F(_strlwr), F(_strupr), F(_strrev), F(strcpy_s), F(strcat_s),
    F(strncpy_s), F(strncat_s), AS(stricmp, _stricmp), AS(strcasecmp, _stricmp), AS(strcmpi, _stricmp), AS(_strcmpi, _stricmp), AS(strnicmp, _strnicmp),
    AS(strdup, _strdup), AS(strlwr, _strlwr), AS(strupr, _strupr), AS(strrev, _strrev), F(strcoll), F(strxfrm),
    F(wcslen), F(wcsnlen), F(wcscpy), F(wcsncpy), F(wcscat), F(wcsncat), F(wcscmp), F(wcsncmp), F(_wcsicmp), F(_wcsnicmp), F(wcschr), F(wcsrchr),
    F(wcsstr), F(wcsspn), F(wcscspn), F(wcspbrk), F(wcstok), F(wcstok_s), F(_wcsdup), F(_wcslwr), F(_wcsupr), F(_wcsrev), F(wcscpy_s), F(wcscat_s),
    F(wcsncpy_s), F(wcsncat_s),
    F(isdigit), F(isupper), F(islower), F(isalpha), F(isalnum), F(isxdigit), F(isspace), F(isprint), F(isgraph), F(iscntrl), F(ispunct), F(tolower),
    F(toupper), F(__isascii), AS(iswdigit, isdigit), AS(iswupper, isupper), AS(iswlower, islower), AS(iswalpha, isalpha), AS(iswalnum, isalnum),
    AS(iswxdigit, isxdigit), AS(iswspace, isspace), AS(iswprint, isprint), AS(iswpunct, ispunct), AS(iswcntrl, iscntrl), AS(towlower, tolower),
    AS(towupper, toupper), AS(_tolower, tolower), AS(_toupper, toupper),
    F(strtol), F(strtoll), F(strtoul), F(strtoull), F(strtod), F(strtof), F(atoi), AS(atol, atoi), F(atoll), F(atof), F(_wtoi), AS(_atoi64, atoll),
    AS(_strtoi64, strtoll), AS(_strtoui64, strtoull), F(wcstol), F(_itoa), AS(itoa, _itoa), AS(_ltoa, _itoa), AS(ltoa, _itoa), F(_ultoa), F(_i64toa),
    F(_ui64toa), F(mbstowcs), F(wcstombs), F(mbtowc), F(wctomb),
    F(qsort), F(bsearch), F(srand), F(rand), F(rand_s), F(abs), AS(labs, abs), F(llabs), AS(_abs64, llabs), F(div), AS(ldiv, div), F(getenv), F(_putenv),
    F(_putenv_s), F(strerror), F(strerror_s), F(perror),
    F(_time64), F(_time32), AS(time, _time64), F(clock), F(_gmtime64), F(_gmtime32), AS(gmtime, _gmtime64), AS(_localtime64, _gmtime64),
    AS(_localtime32, _gmtime32), AS(localtime, _gmtime64), F(_gmtime64_s), AS(_localtime64_s, _gmtime64_s), F(_mktime64), AS(mktime, _mktime64),
    AS(_mkgmtime64, _mktime64), F(_difftime64), AS(difftime, _difftime64), F(strftime), F(asctime), F(_ctime64), AS(ctime, _ctime64),
    { "_tzset", nothing }, { "tzset", nothing },
    F(_onexit), F(atexit), AS(_crt_atexit, atexit), AS(_crt_at_quick_exit, atexit), F(exit), F(_exit), AS(_Exit, _exit), AS(quick_exit, exit), F(_cexit),
    { "_c_exit", nothing }, F(signal), F(raise), F(abort), AS(terminate, abort), F(_assert), F(_wassert), F(_amsg_exit), F(_purecall), F(_invoke_watson),
    F(__report_gsfailure), F(system), F(_initterm), F(_initterm_e), F(__getmainargs), F(__wgetmainargs),
    { "__set_app_type", nothing }, { "_set_app_type", nothing }, { "__setusermatherr", nothing }, { "_lock", nothing }, { "_unlock", nothing },
    { "_lock_file", nothing }, { "_unlock_file", nothing }, { "_set_invalid_parameter_handler", zero }, { "_set_new_mode", zero },
    { "_configthreadlocale", one }, { "_callnewh", zero }, { "_set_error_mode", zero }, { "_set_abort_behavior", zero },
    { "_configure_narrow_argv", zero }, { "_configure_wide_argv", zero }, { "_initialize_narrow_environment", zero },
    { "_initialize_wide_environment", zero }, { "_get_initial_narrow_environment", initial_environment },
    { "_get_initial_wide_environment", initial_wide_environment }, { "_register_thread_local_exe_atexit_callback", nothing },
    { "_seh_filter_exe", zero }, { "_XcptFilter", zero }, { "_crt_debugger_hook", nothing }, { "__p___argc", p_argc }, { "__p___argv", p_argv },
    { "__p___wargv", p_wargv }, { "__p__environ", p_environ }, { "__p__acmdln", p_acmdln }, { "__p__wcmdln", p_wcmdln }, { "__p__fmode", p_fmode },
    { "__p__commode", p_commode }, { "_fmode", &w_fmode }, { "_commode", &w_commode }, { "_acmdln", &command_line }, { "_wcmdln", &wcommand_line },
    { "__argc", &arg_count }, { "__argv", &arg_values }, { "__wargv", &warg_values }, { "_environ", &environment }, { "__initenv", &narrow_env_data },
    { "__winitenv", &narrow_env_data }, { "_adjust_fdiv", &adjust_fdiv }, F(_set_fmode), F(_initialize_onexit_table),
    F(_register_onexit_function), F(_execute_onexit_table), F(_controlfp), F(_controlfp_s), AS(_control87, _controlfp), AS(_clearfp, _controlfp),
    F(_fpreset), F(localeconv), F(setlocale), F(___lc_codepage_func), F(___mb_cur_max_func), F(__C_specific_handler), F(_CxxThrowException),
    { "_setjmp", win_setjmp }, { "_setjmpex", win_setjmp }, { "setjmp", win_setjmp }, { "__intrinsic_setjmp", win_setjmp },
    { "__intrinsic_setjmpex", win_setjmp }, { "longjmp", win_longjmp },
    { NULL, NULL },
};
