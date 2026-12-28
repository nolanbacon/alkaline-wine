/*
 * Loads a Windows .exe (PE32+), connects it to our functions and runs it.
 * SPDX-License-Identifier: LGPL-2.1-or-later
 */
#include "wine.h"

struct module program;
int     arg_count;
char  **arg_values;
wchar **warg_values;
char   *command_line;
wchar  *wcommand_line;
uint64_t stack_low, stack_high;
struct teb teb __attribute__((aligned(16)));
static uint64_t peb[256];
static uint8_t  loader_data[64], parameters[1024];

int run_on(const void *function, void *stack_top);

struct section {
    char     name[8];
    uint32_t vsize, vaddr, raw_size, raw_at;
    uint32_t unused[4];
};

static uint8_t *image;
static size_t   image_size;

/* A pointer to n bytes of the image, or give up: these numbers come from the file. */
static void *at(uint32_t rva, size_t n)
{
    if (rva > image_size || n > image_size - rva)
        die("%s is damaged", program.path);
    return image + rva;
}

/* The same for a full address */
static void *at_address(uint64_t address, size_t n)
{
    uint64_t rva = address - (uint64_t)image;
    return at(rva > UINT32_MAX ? UINT32_MAX : rva, n);
}

static const char *text_at(uint32_t rva)
{
    for (uint32_t i = rva;; i++)
        if (!*(char *)at(i, 1))
            return (char *)image + rva;
}

const void *find_function(const char *name)
{
    static const struct function *const tables[] = { kernel32_functions, crt_functions, math_functions };
    for (int t = 0; t < 3; t++)
        for (const struct function *f = tables[t]; f->name; f++)
            if (!str_cmp(f->name, name))
                return f->address;
    return NULL;
}

bool is_builtin_dll(const char *name)
{
    static const char *const known[] = { "kernel32*", "kernelbase*", "ntdll*", "msvcrt*", "ucrtbase*", "vcruntime140*",
                                         "api-ms-win-*" };
    for (unsigned i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (wildcard(known[i], name))
            return true;
    return false;
}

static WIN void missing(const char *what)
{
    die("%s needs %s, which isn't supported yet", program.path, what);
}

/* A bit of code that says which function is missing, if the program ever calls it. */
static void *missing_function(const char *dll, const char *name)
{
    size_t a = str_len(dll), b = str_len(name);
    char *what = mem_alloc(a + b + 4);
    static uint8_t *code;
    static size_t left;
    if (left < 32) {
        code = mem_alloc(left = 4096);
        if (!code)
            die("out of memory");
    }
    if (!what)
        die("out of memory");
    memcpy(what, name, b);
    memcpy(what + b, " (", 2);
    memcpy(what + b + 2, dll, a);
    memcpy(what + b + 2 + a, ")", 2);
    uint8_t *c = code;
    code += 32;
    left -= 32;
    uint64_t arg = (uint64_t)what, to = (uint64_t)missing;
    memcpy(c, "\x48\xB9", 2);           /* mov rcx, what */
    memcpy(c + 2, &arg, 8);
    memcpy(c + 10, "\x48\xB8", 2);      /* mov rax, missing */
    memcpy(c + 12, &to, 8);
    memcpy(c + 20, "\xFF\xE0", 2);      /* jmp rax */
    return c;
}

static uint8_t *read_file(const char *path, size_t *size)
{
    struct sys_stat st;
    int fd = sys_open(path, O_RDONLY);
    if (fd < 0 || sys_stat(path, &st) < 0 || st.type != TYPE_FILE)
        die("can't open %s", path);
    uint8_t *data = mem_alloc((size_t)st.size + 1);
    if (!data)
        die("not enough memory for %s", path);
    size_t n = 0;
    int r;
    while (n < st.size && (r = sys_read(fd, data + n, st.size - n)) > 0)
        n += r;
    sys_close(fd);
    if (n != st.size)
        die("can't read %s", path);
    *size = n;
    return data;
}

#define READ(type, p) (*(const type __attribute__((aligned(1), may_alias)) *)(p))

static void relocate(uint32_t rva, uint32_t size, uint64_t shift)
{
    uint32_t done = 0;
    while (size - done >= 8) {
        const uint8_t *block = at(rva + done, 8);
        uint32_t page = READ(uint32_t, block), n = READ(uint32_t, block + 4);
        if (!n)
            break;
        if (n < 8 || n > size - done)
            die("%s is damaged", program.path);
        at(rva + done, n);
        for (uint32_t i = 8; i + 2 <= n; i += 2) {
            uint16_t e = READ(uint16_t, block + i);
            if (e >> 12 == 10) {
                uint64_t *to = at(page + (e & 0xFFF), 8), v;
                memcpy(&v, to, 8);
                v += shift;
                memcpy(to, &v, 8);
            } else if (e >> 12) {
                die("%s has an unknown kind of relocation", program.path);
            }
        }
        done += n;
    }
}

static void connect(uint32_t rva)
{
    for (;; rva += 20) {
        const uint32_t *d = at(rva, 20);
        if (!d[3] || !d[4])
            break;
        const char *dll = text_at(d[3]);
        bool known = is_builtin_dll(dll);
        uint32_t names = d[0] ? d[0] : d[4], slots = d[4];
        for (;; names += 8, slots += 8) {
            uint64_t name = READ(uint64_t, at(names, 8));
            uint64_t *slot = at(slots, 8);
            if (!name)
                break;
            const void *f = NULL;
            const char *text = "a function without a name";
            if (!(name >> 63)) {
                if (name > UINT32_MAX - 2)
                    die("%s is damaged", program.path);
                text = text_at((uint32_t)name + 2);
                f = known ? find_function(text) : NULL;
            }
            if (!f)
                f = missing_function(dll, text);
            memcpy(slot, &f, 8);
        }
    }
}

typedef WIN void (*tls_callback)(void *module, uint32_t reason, void *reserved);
static uint64_t tls_callbacks;

void call_tls(uint32_t reason)
{
    if (!tls_callbacks)
        return;
    for (uint64_t list = tls_callbacks;; list += 8) {
        tls_callback f = (tls_callback)READ(uint64_t, at_address(list, 8));
        if (!f)
            break;
        f(image, reason, NULL);
    }
}

static void set_up_tls(uint32_t rva)
{
    const uint64_t *d = at(rva, 40);    /* start, end, address of index, callbacks; then two sizes */
    static void *blocks[1];
    uint64_t size = d[1] - d[0], zeros = READ(uint32_t, d + 4);
    if (size)
        at_address(d[0], size);
    blocks[0] = mem_zalloc(size + zeros + 16);
    if (!blocks[0])
        die("out of memory");
    memcpy(blocks[0], (void *)d[0], size);
    teb.tls = blocks;
    if (d[2])
        *(uint32_t *)at_address(d[2], 4) = 0;
    tls_callbacks = d[3];
}

static void load(void)
{
    size_t size;
    uint8_t *file = read_file(program.path, &size);
    uint32_t pe = size >= 64 ? READ(uint32_t, file + 60) : 0;
    if (size < 64 || file[0] != 'M' || file[1] != 'Z' || pe > size || size - pe < 24 + 240 || memcmp(file + pe, "PE\0\0", 4))
        die("%s isn't a Windows program", program.path);
    const uint8_t *head = file + pe + 24;       /* the "optional" header */
    uint16_t machine = READ(uint16_t, file + pe + 4), sections = READ(uint16_t, file + pe + 6);
    uint16_t head_size = READ(uint16_t, file + pe + 20), flags = READ(uint16_t, file + pe + 22);
    if (machine == 0x14C)
        die("%s is a 32-bit program; only 64-bit ones work", program.path);
    if (machine != 0x8664 || READ(uint16_t, head) != 0x20B)
        die("%s is for another kind of processor", program.path);
    if (flags & 0x2000)
        die("%s is a DLL, not a program", program.path);
    image_size = READ(uint32_t, head + 56);
    uint32_t header_bytes = READ(uint32_t, head + 60), entry = READ(uint32_t, head + 16);
    uint32_t directories = READ(uint32_t, head + 108);
    if (!image_size || image_size > 512u << 20 || header_bytes > size || header_bytes > image_size || !entry ||
        directories < 10 || directories > 16 || size - pe - 24 < head_size + sections * 40ul)
        die("%s is damaged", program.path);

    image = pages_alloc(image_size);
    if (!image)
        die("not enough memory for %s", program.path);
    memcpy(image, file, header_bytes);
    const struct section *s = (const struct section *)(head + head_size);
    for (int i = 0; i < sections; i++) {
        struct section one;
        memcpy(&one, s + i, sizeof(one));
        uint32_t n = one.vsize && one.raw_size > one.vsize ? one.vsize : one.raw_size;
        if (!n)
            continue;
        if (one.raw_at > size || n > size - one.raw_at)
            die("%s is cut short", program.path);
        memcpy(at(one.vaddr, n), file + one.raw_at, n);
    }

    uint32_t dir[32];
    memset(dir, 0, sizeof(dir));
    memcpy(dir, head + 112, directories * 8);
    mem_free(file);
    if (dir[28])
        die("%s is a .NET program, which isn't supported", program.path);
    uint64_t wanted;
    memcpy(&wanted, image + pe + 24 + 24, 8);
    if (wanted != (uint64_t)image) {
        bool movable = READ(uint16_t, image + pe + 24 + 70) & 0x40;     /* maybe with nothing to adjust */
        if (flags & 1 || (!dir[10] && !movable))
            die("%s can't be moved to where AlkalineOS has room", program.path);
        if (dir[10])
            relocate(dir[10], dir[11], (uint64_t)image - wanted);
        wanted = (uint64_t)image;
        memcpy(image + pe + 24 + 24, &wanted, 8);
    }
    if (dir[2])
        connect(dir[2]);
    if (dir[18])
        set_up_tls(dir[18]);
    at(entry, 1);
    program.base = image;
    program.size = image_size;
    program.entry = (uint64_t)image + entry;
}

/* The arguments as one line, quoted the way Windows programs take it apart again */
static void make_command_line(void)
{
    size_t n = 1;
    for (int i = 0; i < arg_count; i++)
        n += 2 * str_len(arg_values[i]) + 3;
    char *out = command_line = mem_alloc(n);
    if (!out)
        die("out of memory");
    for (int i = 0; i < arg_count; i++) {
        const char *s = arg_values[i];
        bool quote = !*s;
        for (const char *t = s; *t; t++)
            quote |= *t == ' ' || *t == '\t' || *t == '"';
        if (i)
            *out++ = ' ';
        if (quote)
            *out++ = '"';
        int slashes = 0;
        for (; *s; s++) {
            if (*s == '"')
                for (slashes++; slashes; slashes--)
                    *out++ = '\\';
            slashes = *s == '\\' ? slashes + 1 : 0;
            *out++ = *s;
        }
        if (quote) {
            while (slashes--)
                *out++ = '\\';
            *out++ = '"';
        }
    }
    *out = '\0';
    wcommand_line = wide_of(command_line);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        static const char usage[] = "usage: wine program.exe [arguments]\n";
        sys_write(2, usage, sizeof(usage) - 1);
        return 1;
    }
    char given[PATH_MAX];
    if (!path_in(given, argv[1]) || !path_absolute(program.path, given))
        die("that path is too long");

    memset(&teb, 0, sizeof(teb));
    teb.self = &teb;
    teb.process_id = sys_getpid();
    teb.thread_id = teb.process_id;
    teb.peb = peb;
    load();
    peb[2] = (uint64_t)image;           /* 0x10 */
    peb[3] = (uint64_t)loader_data;
    peb[4] = (uint64_t)parameters;
    ((uint32_t *)peb)[0x118 / 4] = 10;  /* Windows 10 */
    ((uint32_t *)peb)[0x120 / 4] = 19045;

    arg_count = argc - 1;
    arg_values = mem_zalloc((arg_count + 1) * sizeof(char *));
    warg_values = mem_zalloc((arg_count + 1) * sizeof(wchar *));
    char *name = mem_alloc(PATH_MAX + 8);
    if (!arg_values || !warg_values || !name)
        die("out of memory");
    path_out(name, PATH_MAX + 8, program.path);
    arg_values[0] = name;
    for (int i = 1; i < arg_count; i++)
        arg_values[i] = argv[i + 1];
    for (int i = 0; i < arg_count; i++)
        warg_values[i] = wide_of(arg_values[i]);
    make_command_line();

    /* AlkalineOS gives programs 64 KiB of stack; Windows ones expect at least 1 MiB. */
    uint64_t size;
    uint32_t pe = READ(uint32_t, image + 60);
    memcpy(&size, image + pe + 24 + 72, 8);
    size = size < 1 << 20 ? 1 << 20 : size > 16 << 20 ? 16 << 20 : size;
    uint8_t *stack = pages_alloc(size);
    if (!stack)
        die("not enough memory for the program's stack");
    size = (size + 0xFFFF) & ~0xFFFFull;
    stack_low = (uint64_t)stack;
    stack_high = stack_low + size;
    teb.stack_base = stack + size;
    teb.stack_limit = stack;
    int r = sys_thread(&teb);
    if (r < 0)
        die("this AlkalineOS is too old: it needs at least 1.13");
    call_tls(1);
    quit(run_on((void *)program.entry, stack + size - 64));
}
