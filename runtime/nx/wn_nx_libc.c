/* glibc (x86-64) ABI on top of newlib/libnx: flag values, struct layouts, object sizes, static
 * initializers that the guest code has baked in. */
#ifdef __SWITCH__
#include <switch.h>
#else
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <sys/time.h>
#include <pthread.h>
#include <stdint.h>

/* ---------------------------------------------------------------- files */
#define G_O_WRONLY 01
#define G_O_RDWR 02
#define G_O_CREAT 0100
#define G_O_EXCL 0200
#define G_O_TRUNC 01000
#define G_O_APPEND 02000
#define G_O_NONBLOCK 04000
#ifndef __SWITCH__
#undef O_CREAT
#undef O_EXCL
#undef O_TRUNC
#undef O_APPEND
#define O_CREAT 0100
#define O_EXCL 0200
#define O_TRUNC 01000
#define O_APPEND 02000
#endif
static int oflags(int g) {
    int f = g & 3;     /* O_RDONLY/WRONLY/RDWR are the same */
    if (g & G_O_CREAT) f |= O_CREAT;
    if (g & G_O_EXCL) f |= O_EXCL;
    if (g & G_O_TRUNC) f |= O_TRUNC;
    if (g & G_O_APPEND) f |= O_APPEND;
    return f;
}
/* Folder listings kept in memory. To find a file whatever the case of its name, the game lists the folders on
 * its path every time (opendir/readdir of ".", "Modules", "Textures" with ~1500 files, ...: ~9000 listings for
 * the start and one battle). Linux keeps them cached; the Switch reads the card each time. Here every folder is
 * listed once; anything that can change a folder (creating, renaming, removing a file or folder) drops them all. */
typedef struct { char *path; int n; char *names; uint8_t *types; } dlist;
#define DC_N 1024
static dlist dcache[DC_N];
static pthread_mutex_t dc_mu = PTHREAD_MUTEX_INITIALIZER;
static unsigned long dc_hits, dc_miss, dc_drops, dc_missing;
static uint32_t dc_hash(const char *p) { uint32_t h = 2166136261u; while (*p) { h ^= (uint8_t)*p++; h *= 16777619u; } return h; }
void wnx_dc_drop(void);
static void dc_drop(void);
void wnx_dc_drop(void) { dc_drop(); }
/* one spelling per folder: no "sdmc:" in front, no "./" in front, no "/" at the end */
static void canon(const char *p, char *out, size_t n) {
    if (!strncmp(p, "sdmc:", 5)) p += 5;
    while (!strncmp(p, "./", 2)) p += 2;
    snprintf(out, n, "%s", p);
    size_t l = strlen(out);
    while (l > 1 && out[l - 1] == '/') out[--l] = 0;
}
static void dc_drop(void) {
    pthread_mutex_lock(&dc_mu);
    dc_drops++;
    for (int i = 0; i < DC_N; i++) { free(dcache[i].path); free(dcache[i].names); free(dcache[i].types); }
    memset(dcache, 0, sizeof dcache);
    pthread_mutex_unlock(&dc_mu);
}
/* all names of a folder, one after another with their NULs, and their glibc d_type; -1: no such folder */
static int list_dir(const char *p, char **out_names, uint8_t **out_types) {
    DIR *d = opendir(p);
    if (!d) return -1;
    size_t cap = 4096, len = 0; int n = 0, tcap = 64;
    char *names = malloc(cap); uint8_t *types = malloc((size_t)tcap);
    struct dirent *de;
    while ((de = readdir(d))) {
        size_t l = strlen(de->d_name) + 1;
        while (len + l > cap) names = realloc(names, cap *= 2);
        memcpy(names + len, de->d_name, l);
        len += l;
        if (n == tcap) types = realloc(types, (size_t)(tcap *= 2));
        types[n++] = de->d_type == DT_DIR ? 4 : de->d_type == DT_REG ? 8 : 0;
    }
    closedir(d);
    *out_names = names; *out_types = types;
    return n;
}
/* the listing of p, from the cache or read now (n < 0: no such folder; NULL: the cache is full); under dc_mu */
static dlist *dc_get(const char *p0) {
    char p[512];
    canon(p0, p, sizeof p);
    uint32_t h = dc_hash(p);
    for (int k = 0; k < DC_N; k++) {
        dlist *e = &dcache[(h + k) % DC_N];
        if (e->path && !strcmp(e->path, p)) {
            if (++dc_hits % 4096 == 0) fprintf(stderr, "[wn] folder listings: %lu read from the card, %lu from memory, %lu drops; %lu opens of missing files answered from memory\n", dc_miss, dc_hits, dc_drops, dc_missing);
            return e;
        }
        if (e->path) continue;
        char *names = NULL; uint8_t *types = NULL;
        int n = list_dir(p0, &names, &types);     /* -1: no such folder, kept too (the game looks for sounds and
                                                   * textures in module folders that do not exist) */
        dc_miss++;
        e->path = strdup(p); e->n = n; e->names = names; e->types = types;
        return e;
    }
    return NULL;     /* full: callers read the folder directly */
}

/* a file that is surely not there: its folder's listing is in memory and has no such name (the card's FAT is
 * case-insensitive, so neither is the comparison). The game looks for every texture first in the module's folder,
 * then in the common one: ~750 of the opens of a battle load failed, each a trip to the card. */
int wnx_dc_missing(const char *path) {
    const char *sl = strrchr(path, '/');
    if (!sl || sl == path || !sl[1]) return 0;
    char dir[512];
    size_t n = (size_t)(sl - path);
    if (n >= sizeof dir) return 0;
    memcpy(dir, path, n);
    dir[n] = 0;
    const char *name = sl + 1;
    pthread_mutex_lock(&dc_mu);
    dlist *e = dc_get(dir);     /* cached, or listed now: one listing instead of an open per file looked for */
    int missing = 0;
    if (e) {
        missing = 1;
        const char *q = e->names;
        for (int i = 0; i < e->n; i++, q += strlen(q) + 1) if (!strcasecmp(q, name)) { missing = 0; break; }
        if (missing) dc_missing++;
    }
    pthread_mutex_unlock(&dc_mu);
    return missing;
}
unsigned long wnx_dc_missing_count(void) { return dc_missing; }

/* a file or folder p is made, changed or removed: forget the listings of its folder, of p itself and of anything
 * under p (a folder renamed or removed), not all of them (the game writes rgl_log.txt all the time) */
static void dc_forget(const char *p0) {
    char p[512], dir[512];
    canon(p0, p, sizeof p);
    snprintf(dir, sizeof dir, "%s", p);
    char *sl = strrchr(dir, '/');
    if (sl) *sl = 0; else snprintf(dir, sizeof dir, ".");
    size_t pl = strlen(p);
    pthread_mutex_lock(&dc_mu);
    dc_drops++;
    int dropped = 0;
    for (int i = 0; i < DC_N; i++) {
        dlist *e = &dcache[i];
        if (!e->path) continue;
        if (!strcmp(e->path, dir) || !strcmp(e->path, p) || (!strncmp(e->path, p, pl) && e->path[pl] == '/') ||
            (!sl && !strcmp(e->path, ""))) {
            free(e->path); free(e->names); free(e->types);
            e->path = NULL; e->names = NULL; e->types = NULL;
            dropped = 1;
        }
    }
    /* open addressing: a freed slot would hide the ones after it; rebuild the table */
    if (dropped) {
        static dlist old[DC_N];     /* 32 KB: not on the stack (threads with small stacks open files too); dc_mu is held */
        memcpy(old, dcache, sizeof dcache);
        memset(dcache, 0, sizeof dcache);
        for (int i = 0; i < DC_N; i++) {
            if (!old[i].path) continue;
            uint32_t h = dc_hash(old[i].path);
            for (int k = 0; k < DC_N; k++) {
                dlist *e = &dcache[(h + k) % DC_N];
                if (!e->path) { *e = old[i]; break; }
            }
        }
    }
    pthread_mutex_unlock(&dc_mu);
}
void wnx_dc_forget(const char *p) { dc_forget(p); }

int wnx_open(const char *p, int flags, int mode) {
    if (flags & G_O_CREAT) dc_forget(p);
    else if (wnx_dc_missing(p)) { errno = ENOENT; return -1; }
    return open(p, oflags(flags), mode);
}
int wnx_fcntl(int fd, int cmd, long arg) { (void)fd; (void)cmd; (void)arg; return 0; }
/* stdio: files written get a bigger buffer, so a save goes to the card in 256 KB pieces, not newlib's 1 KB
 * (files read keep theirs: with seeks, a big buffer would read more) */
static FILE *rgl_log_fp;
void *wnx_fopen(const char *p, const char *m) {
    int w = strpbrk(m, "wa+") != NULL;
    if (w) dc_forget(p);
    else if (wnx_dc_missing(p)) { errno = ENOENT; return NULL; }
    FILE *f = fopen(p, m);
    if (f && w) setvbuf(f, NULL, _IOFBF, 256 << 10);
    if (f && w) {     /* the game's log: wnx_fflush below */
        size_t l = strlen(p);
        if (l >= 11 && !strcasecmp(p + l - 11, "rgl_log.txt")) rgl_log_fp = f;
    }
    return f;
}
/* The game flushes rgl_log.txt after every line it writes: 3.2 s of the 32 s start on the card (fsFileWrite, the
 * 12-12 tour's profile). Its flushes are kept to one a second; what it writes is the same, the file only trails
 * by up to a second (and everything is written at exit, or when the 256 KB buffer fills). Other files as asked. */
int wnx_fflush(void *fp) {
    if (fp && fp == rgl_log_fp) {
        static uint64_t last;
#ifdef __SWITCH__
        uint64_t now = armTicksToNs(armGetSystemTick()) / 1000000;
#else
        struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
        uint64_t now = (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
        if (now - last < 1000) return 0;
        last = now;
    }
    return fflush((FILE *)fp);
}
/* the tail the 1 s limit above left in the buffer (the log flusher, wn_nx_main.c) */
void wnx_rgl_log_flush(void) { if (rgl_log_fp) fflush((FILE *)rgl_log_fp); }
int wnx_mkdir(const char *p, int mode) { dc_forget(p); return mkdir(p, (mode_t)mode); }
int wnx_rename(const char *a, const char *b) { dc_forget(a); dc_forget(b); return rename(a, b); }
int wnx_remove(const char *p) { dc_forget(p); return remove(p); }
int wnx_unlink(const char *p) { dc_forget(p); return unlink(p); }

/* x86-64 glibc struct dirent: d_ino @0, d_off @8, d_reclen @16, d_type @18, d_name[256] @19 */
typedef struct { char *names; uint8_t *types; int n, i; size_t off; uint8_t ent[280]; } gdir;
void *wnx_opendir(const char *p) {
    pthread_mutex_lock(&dc_mu);
    dlist *e = dc_get(p);
    gdir *g = NULL;
    if (e && e->n < 0) { pthread_mutex_unlock(&dc_mu); errno = ENOENT; return NULL; }     /* no such folder */
    if (e) {     /* a copy: the cache can be dropped while the game reads */
        size_t len = 0;
        for (int i = 0; i < e->n; i++) len += strlen(e->names + len) + 1;
        g = calloc(1, sizeof *g);
        g->names = malloc(len ? len : 1); memcpy(g->names, e->names, len);
        g->types = malloc((size_t)(e->n ? e->n : 1)); memcpy(g->types, e->types, (size_t)e->n);
        g->n = e->n;
    }
    pthread_mutex_unlock(&dc_mu);
    if (g) return g;
    /* not cached (no such folder, or the cache is full) */
    char *names; uint8_t *types;
    int n = list_dir(p, &names, &types);
    if (n < 0) return NULL;
    g = calloc(1, sizeof *g);
    g->names = names; g->types = types; g->n = n;
    return g;
}
void *wnx_readdir(void *h) {
    gdir *g = h;
    if (g->i >= g->n) return NULL;
    const char *name = g->names + g->off;
    g->off += strlen(name) + 1;
    memset(g->ent, 0, sizeof g->ent);
    uint64_t ino = 1; uint16_t rl = 280;
    memcpy(g->ent, &ino, 8);
    memcpy(g->ent + 16, &rl, 2);
    g->ent[18] = g->types[g->i++];
    strncpy((char *)g->ent + 19, name, 255);
    return g->ent;
}
int wnx_closedir(void *h) { gdir *g = h; free(g->names); free(g->types); free(g); return 0; }

/* ---------------------------------------------------------------- time / system */
int wnx_det_time_us(int64_t *us, int epoch);     /* wn_nx_bench.c: deterministic mode */
long wnx_clock(void) {     /* CLOCKS_PER_SEC = 1e6 */
    int64_t us;
    if (wnx_det_time_us(&us, 0)) return (long)us;
#ifdef __SWITCH__
    return (long)(armTicksToNs(armGetSystemTick()) / 1000);
#else
    struct timespec t; clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t); return t.tv_sec * 1000000L + t.tv_nsec / 1000;
#endif
}
int wnx_gettimeofday(struct timeval *tv, void *tz) {
    (void)tz;
    int64_t us;
    if (wnx_det_time_us(&us, 1)) { tv->tv_sec = us / 1000000; tv->tv_usec = us % 1000000; return 0; }
    return gettimeofday(tv, NULL);
}
long wnx_sysconf(int name) {
    if (name == 84 || name == 83) return 3;     /* _SC_NPROCESSORS_ONLN/CONF: cores available to applications */
    if (name == 30) return 4096;                /* _SC_PAGESIZE */
    return -1;
}
int wnx_ioctl(int fd, unsigned long req, void *arg) { (void)fd; (void)req; (void)arg; errno = ENOSYS; return -1; }
int wnx_tcgetattr(int fd, void *t) { (void)fd; (void)t; errno = ENOTTY; return -1; }
int wnx_tcsetattr(int fd, int a, const void *t) { (void)fd; (void)a; (void)t; errno = ENOTTY; return -1; }
int wnx_prctl(int o, unsigned long a, unsigned long b, unsigned long c, unsigned long d) { (void)o; (void)a; (void)b; (void)c; (void)d; return 0; }
int *wnx_errno_location(void) { return &errno; }
void wnx_assert_fail(const char *e, const char *f, unsigned l, const char *fn) {
    fprintf(stderr, "[wn] assertion failed: %s (%s:%u %s)\n", e, f, l, fn ? fn : "");
    abort();
}
char *wnx_strcat_chk(char *d, const char *s, size_t n) { (void)n; return strcat(d, s); }
char *wnx_strcpy_chk(char *d, const char *s, size_t n) { (void)n; return strcpy(d, s); }
char *wnx_strncat_chk(char *d, const char *s, size_t k, size_t n) { (void)n; return strncat(d, s, k); }

/* ---------------------------------------------------------------- pthread objects
 * The guest allocates glibc-sized objects (mutex 40, cond 48, condattr 4) and statically initialises
 * them with zeros; the host object lives inside the guest object after a magic word and is created on
 * first use.  glibc keeps the mutex kind at offset 16 (PTHREAD_RECURSIVE_MUTEX_INITIALIZER_NP). */
#define MAGIC_M 0x584d4e57u     /* "WNMX" */
#define MAGIC_C 0x58434e57u     /* "WNCX" */
#ifdef __SWITCH__
_Static_assert(sizeof(pthread_mutex_t) + 8 <= 40, "host mutex does not fit");
_Static_assert(sizeof(pthread_cond_t) + 8 <= 48, "host cond does not fit");
#define HOST_M(g) ((pthread_mutex_t *)((char *)(g) + 8))
#define HOST_C(g) ((pthread_cond_t *)((char *)(g) + 8))
#define ALLOC_M(g) HOST_M(g)
#define ALLOC_C(g) HOST_C(g)
#else
/* test build on a glibc host: host objects do not fit, keep them out of line */
#define HOST_M(g) (*(pthread_mutex_t **)((char *)(g) + 8))
#define HOST_C(g) (*(pthread_cond_t **)((char *)(g) + 8))
#define ALLOC_M(g) (HOST_M(g) = malloc(sizeof(pthread_mutex_t)))
#define ALLOC_C(g) (HOST_C(g) = malloc(sizeof(pthread_cond_t)))
#endif
static pthread_mutex_t init_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t *hm(void *g, int kind) {
    uint32_t *m = g;
    if (__atomic_load_n(m, __ATOMIC_ACQUIRE) != MAGIC_M) {
        pthread_mutex_lock(&init_lock);
        if (*m != MAGIC_M) {
            int k = kind >= 0 ? kind : ((int32_t *)g)[4];
            pthread_mutexattr_t a;
            pthread_mutexattr_init(&a);
            pthread_mutexattr_settype(&a, k == 1 ? PTHREAD_MUTEX_RECURSIVE : PTHREAD_MUTEX_NORMAL);
            pthread_mutex_init(ALLOC_M(g), &a);
            pthread_mutexattr_destroy(&a);
            __atomic_store_n(m, MAGIC_M, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&init_lock);
    }
    return HOST_M(g);
}
static pthread_cond_t *hc(void *g) {
    uint32_t *c = g;
    if (__atomic_load_n(c, __ATOMIC_ACQUIRE) != MAGIC_C) {
        pthread_mutex_lock(&init_lock);
        if (*c != MAGIC_C) {
            pthread_cond_init(ALLOC_C(g), NULL);
            __atomic_store_n(c, MAGIC_C, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&init_lock);
    }
    return HOST_C(g);
}
int wnx_pthread_mutexattr_init(int *a) { *a = 0; return 0; }
int wnx_pthread_mutexattr_destroy(int *a) { (void)a; return 0; }
int wnx_pthread_mutexattr_settype(int *a, int t) { *a = t; return 0; }
int wnx_pthread_mutex_init(void *m, const int *a) { memset(m, 0, 40); hm(m, a ? *a : 0); return 0; }
int wnx_pthread_mutex_destroy(void *m) { if (*(uint32_t *)m == MAGIC_M) pthread_mutex_destroy(hm(m, 0)); memset(m, 0, 40); return 0; }
int wnx_pthread_mutex_lock(void *m) { return pthread_mutex_lock(hm(m, -1)); }
int wnx_pthread_mutex_trylock(void *m) { return pthread_mutex_trylock(hm(m, -1)) ? 16 /* glibc EBUSY */ : 0; }
int wnx_pthread_mutex_unlock(void *m) { return pthread_mutex_unlock(hm(m, -1)); }
int wnx_pthread_condattr_init(int *a) { *a = 0; return 0; }
int wnx_pthread_condattr_destroy(int *a) { (void)a; return 0; }
int wnx_pthread_cond_init(void *c, const int *a) { (void)a; memset(c, 0, 48); hc(c); return 0; }
int wnx_pthread_cond_destroy(void *c) { if (*(uint32_t *)c == MAGIC_C) pthread_cond_destroy(hc(c)); memset(c, 0, 48); return 0; }
int wnx_pthread_cond_wait(void *c, void *m) { return pthread_cond_wait(hc(c), hm(m, -1)); }
int wnx_pthread_cond_timedwait(void *c, void *m, const struct timespec *t) {
    int r = pthread_cond_timedwait(hc(c), hm(m, -1), t);
    return r == ETIMEDOUT ? 110 /* glibc ETIMEDOUT */ : r;
}
int wnx_pthread_cond_signal(void *c) { return pthread_cond_signal(hc(c)); }
int wnx_pthread_cond_broadcast(void *c) { return pthread_cond_broadcast(hc(c)); }
int wnx_pthread_attr_init(void *a) { memset(a, 0, 56); return pthread_attr_init((pthread_attr_t *)a); }
int wnx_pthread_attr_destroy(void *a) { return pthread_attr_destroy((pthread_attr_t *)a); }
int wnx_pthread_attr_setdetachstate(void *a, int s) {     /* glibc: 1 = detached */
    return pthread_attr_setdetachstate((pthread_attr_t *)a, s == 1 ? PTHREAD_CREATE_DETACHED : PTHREAD_CREATE_JOINABLE);
}

/* the lifted code's nanosleep (wn_platform.h); the Switch build's wn_nx_frametl.c shortens the waits of
 * wait_directx_operations, other builds (host) sleep as asked */
__attribute__((weak)) int wnx_nanosleep(const struct timespec *req, struct timespec *rem) { return nanosleep(req, rem); }
