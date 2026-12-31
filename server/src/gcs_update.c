/** @file gcs_update.c
 *
 *  PhantomOS updates, see gcs_update.h.
 *
 *  The folder has what a phone reads (device/phantomos/ui/update.h in
 *  ngage-emu, and update.py --publish there, which writes the same):
 *    index.txt   "nglinux 1 <build>", then "<crc32> <length> <name>" for each file
 *    <crc32>-<n> the files in pieces of 64 KB
 *    patches.txt "<crc32> <crc32> <crc32> <length>" for each patch: the system
 *                that it is for, the one that it makes, and the patch, which
 *                is there in pieces as well
 *    etag        what GitHub calls the release that this is
 *
 *  Copyright (c) 2026, Michael Fitzmayer. All rights reserved.
 *  SPDX-License-Identifier: MIT
 *
 **/

/* sigaction, kill and friends */
#define _POSIX_C_SOURCE 200809L

#include "gcs_update.h"
#include "gcs_native.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32

gcs_update *gcs_update_create(const char *dir, const char *url, gcs_update_log_fn log, void *ctx)
{
    (void)dir;
    (void)url;
    (void)log;
    (void)ctx;
    return NULL;
}

void gcs_update_attach(gcs_update *u, struct gcs_native *n)
{
    (void)u;
    (void)n;
}

void gcs_update_poll(gcs_update *u, gc_u32 now)
{
    (void)u;
    (void)now;
}

void gcs_update_destroy(gcs_update *u)
{
    (void)u;
}

#else

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zlib.h>

#define LOOK_AGAIN_MS 60000  /* GitHub is not asked more often than this */
#define LOOK_MAX_MS   180000 /* the child is stopped then */
#define ZIP_MAX       (32u * 1024 * 1024)
#define FILE_MAX      (1u << 24) /* as the phone has it */
#define TOTAL_MAX     (64u * 1024 * 1024)
#define FILES_MAX     256
#define NAME_MAX_     74 /* the phone's UPDATE_NAME, without "/card/" */
#define PIECE         65536u
#define INDEX_MAX     65536u
#define IMAGE         "ngboot/image.bin"
#define ZIP_NAME      "nglinux.zip"
#define PATCHES_NAME  "nglinux-patches.zip" /* beside it */

/* how the child ended */
enum
{
    LOOK_NEW = 0,
    LOOK_SAME,
    LOOK_NO_CURL,
    LOOK_NO_DOWNLOAD,
    LOOK_BAD_ZIP,
    LOOK_NO_FOLDER
};

struct gcs_update
{
    char dir[256];
    char url[256];
    gcs_update_log_fn log;
    void *ctx;
    pid_t child; /* 0: none */
    gc_u32 now, started;
    int looked; /* started is valid */
};

static void ulog(gcs_update *u, int level, const char *fmt, ...)
{
    char line[600];
    va_list ap;
    if (!u->log) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    u->log(u->ctx, level, line);
}

/* ---- in the child: files ---- */

static int file_path(char *to, size_t cap, const char *dir, const char *name)
{
    int n = snprintf(to, cap, "%s/%s", dir, name);
    return n > 0 && (size_t)n < cap;
}

/* malloc'ed, with a 0 after it; NULL when missing or larger than max */
static unsigned char *read_all(const char *dir, const char *name, size_t max, size_t *len)
{
    char path[400];
    struct stat st;
    unsigned char *d = NULL;
    FILE *f = file_path(path, sizeof(path), dir, name) ? fopen(path, "rb") : NULL;
    if (!f) {
        return NULL;
    }
    if (fstat(fileno(f), &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0 && (size_t)st.st_size <= max) {
        *len = (size_t)st.st_size;
        d = (unsigned char *)malloc(*len + 1);
        if (d && fread(d, 1, *len, f) != *len) {
            free(d);
            d = NULL;
        }
        if (d) {
            d[*len] = 0;
        }
    }
    fclose(f);
    return d;
}

/* under another name first: a phone sees all of it or nothing */
static int write_all(const char *dir, const char *name, const void *d, size_t len)
{
    char tmp[400], path[400];
    FILE *f;
    int ok;
    if (!file_path(tmp, sizeof(tmp), dir, "tmp") || !file_path(path, sizeof(path), dir, name)) {
        return 0;
    }
    f = fopen(tmp, "wb");
    if (!f) {
        return 0;
    }
    ok = fwrite(d, 1, len, f) == len && fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(tmp, path) != 0) {
        remove(tmp);
        return 0;
    }
    return 1;
}

/* ---- in the child: the archive ---- */

typedef struct
{
    char name[NAME_MAX_ + 1];
    unsigned char *d;
    size_t len;
    unsigned long crc;
} zfile;

static unsigned le16(const unsigned char *p)
{
    return p[0] | (unsigned)p[1] << 8;
}

static unsigned long le32(const unsigned char *p)
{
    return le16(p) | (unsigned long)le16(p + 2) << 16;
}

/* what a phone accepts */
static int name_ok(const char *name, size_t len)
{
    static const char *const folders[] = { "System/", "ngboot/", "nglinux/" };
    size_t i;
    if (!len || len >= NAME_MAX_ || name[len - 1] == '/') {
        return 0;
    }
    for (i = 0; i < len; i++) {
        if (name[i] < ' ' || name[i] > '~' || name[i] == '\\' || name[i] == ':' ||
            (name[i] == '.' && i + 1 < len && name[i + 1] == '.')) {
            return 0;
        }
    }
    for (i = 0; i < sizeof(folders) / sizeof(folders[0]); i++) {
        if (len > strlen(folders[i]) && !memcmp(name, folders[i], strlen(folders[i]))) {
            return 1;
        }
    }
    return 0;
}

/* "<crc32>-<crc32>": from this system to that one */
static int patch_ok(const char *name, size_t len)
{
    static const char hex[] = "0123456789abcdef";
    size_t i, k;
    for (i = 0; i < len && name[i] && strchr(hex, name[i]); i++) {
    }
    for (k = i + 1; k < len && name[k] && strchr(hex, name[k]); k++) {
    }
    return i && i <= 8 && i < len && name[i] == '-' && k == len && k > i + 1 && k - i - 1 <= 8;
}

/* unpacks one file; c is its entry in the directory, which is complete */
static int unpack(const unsigned char *z, size_t cd, const unsigned char *c, zfile *f)
{
    unsigned flags = le16(c + 8), method = le16(c + 10);
    size_t csize = le32(c + 20), at = le32(c + 42);
    f->crc = le32(c + 16);
    f->len = le32(c + 24);
    if ((flags & 1) || (method != 0 && method != 8) || f->len > FILE_MAX || at > cd || cd - at < 30 ||
        le32(z + at) != 0x04034b50ul) {
        return 0;
    }
    at += 30u + le16(z + at + 26) + le16(z + at + 28);
    if (at > cd || csize > cd - at || (method == 0 && csize != f->len)) {
        return 0;
    }
    f->d = (unsigned char *)malloc(f->len + 1);
    if (!f->d) {
        return 0;
    }
    if (method == 0) {
        memcpy(f->d, z + at, f->len);
    } else {
        z_stream s;
        int r;
        memset(&s, 0, sizeof(s));
        if (inflateInit2(&s, -MAX_WBITS) != Z_OK) {
            return 0;
        }
        s.next_in = (Bytef *)(z + at);
        s.avail_in = (uInt)csize;
        s.next_out = f->d;
        s.avail_out = (uInt)f->len + 1; /* one more: too much is noticed */
        r = inflate(&s, Z_FINISH);
        inflateEnd(&s);
        if (r != Z_STREAM_END || s.total_out != f->len) {
            return 0;
        }
    }
    return crc32(0, f->d, (uInt)f->len) == f->crc;
}

/* all files, the system last, or all patches; returns how many, 0: this is something else */
static int unzip(const unsigned char *z, size_t len, zfile *files, int patches)
{
    size_t end, cd, pos, total = 0;
    int entries, i, n = 0, image = -1;
    if (len < 22) {
        return 0;
    }
    for (end = len - 22; le32(z + end) != 0x06054b50ul; end--) {
        if (!end || len - end > 22u + 65535u) {
            return 0;
        }
    }
    entries = (int)le16(z + end + 10);
    cd = pos = le32(z + end + 16);
    if (cd > end) {
        return 0;
    }
    for (i = 0; i < entries; i++) {
        const unsigned char *c = z + pos;
        size_t nl;
        if (end - pos < 46 || le32(c) != 0x02014b50ul) {
            return 0;
        }
        nl = le16(c + 28);
        if (end - pos - 46 < nl + le16(c + 30) + le16(c + 32)) {
            return 0;
        }
        pos += 46 + nl + le16(c + 30) + le16(c + 32);
        if (nl && c[46 + nl - 1] == '/') {
            continue; /* a folder */
        }
        if (n == FILES_MAX || !(patches ? patch_ok : name_ok)((const char *)c + 46, nl)) {
            return 0;
        }
        memcpy(files[n].name, c + 46, nl);
        files[n].name[nl] = 0;
        if (!unpack(z, cd, c, &files[n])) {
            return 0;
        }
        total += files[n].len;
        if (total > TOTAL_MAX) {
            return 0;
        }
        if (!strcmp(files[n].name, IMAGE)) {
            image = n;
        }
        n++;
    }
    if (patches) {
        return n;
    }
    if (image < 0) {
        return 0;
    }
    if (image != n - 1) {
        zfile f = files[image];
        files[image] = files[n - 1];
        files[n - 1] = f;
    }
    return n;
}

/* ---- in the child: the folder ---- */

/* "commit: 0123456789..." in nglinux/BUILD-INFO.txt */
static void build_name(const zfile *files, int n, char *to, size_t cap)
{
    int i, k;
    snprintf(to, cap, "Newest build");
    for (i = 0; i < n; i++) {
        const char *p;
        if (strcmp(files[i].name, "nglinux/BUILD-INFO.txt")) {
            continue;
        }
        files[i].d[files[i].len] = 0;
        p = strstr((const char *)files[i].d, "commit: ");
        if (p) {
            p += 8;
            for (k = 0; k < 7 && ((p[k] >= '0' && p[k] <= '9') || (p[k] >= 'a' && p[k] <= 'f')); k++) {
            }
            if (k == 7) {
                snprintf(to, cap, "Build %.7s", p);
            }
        }
    }
}

/* does an index have the file that a piece belongs to? */
static int in_index(const char *index, const char *piece)
{
    char line[16];
    size_t k = strcspn(piece, "-");
    if (!index || k > 8) {
        return 0;
    }
    snprintf(line, sizeof(line), "\n%.*s ", (int)k, piece);
    return strstr(index, line) != NULL;
}

/* or patches.txt? */
static int in_patches(const char *list, const char *piece)
{
    char word[16];
    size_t k = strcspn(piece, "-");
    if (!list || k > 8) {
        return 0;
    }
    snprintf(word, sizeof(word), " %.*s ", (int)k, piece);
    return strstr(list, word) != NULL;
}

static int write_pieces(const char *dir, const zfile *f)
{
    char name[40], path[400];
    size_t k;
    unsigned p;
    for (k = 0, p = 0; k < f->len; k += PIECE, p++) {
        size_t part = f->len - k < PIECE ? f->len - k : PIECE;
        struct stat st;
        snprintf(name, sizeof(name), "%lx-%u", f->crc, p);
        if (file_path(path, sizeof(path), dir, name) && stat(path, &st) == 0 && (size_t)st.st_size == part) {
            continue; /* the build before had the same file */
        }
        if (!write_all(dir, name, f->d + k, part)) {
            return 0;
        }
    }
    return 1;
}

static int publish(const char *dir, const zfile *files, int n, const zfile *patches, int n_patches)
{
    char path[400], build[40];
    char *index = (char *)malloc(INDEX_MAX), *list = (char *)malloc(INDEX_MAX), *old, *old_list;
    size_t at, len = 0;
    int i;
    DIR *d;
    struct dirent *e;
    if (!index || !list) {
        return 0;
    }
    list[0] = 0;
    for (i = 0, at = 0; i < n_patches; i++) {
        size_t k = strcspn(patches[i].name, "-");
        if (!write_pieces(dir, &patches[i]) || INDEX_MAX - at < 64) {
            return 0;
        }
        at += (size_t)snprintf(list + at, INDEX_MAX - at, "%.*s %s %lx %lu\n", (int)k, patches[i].name,
                               patches[i].name + k + 1, patches[i].crc, (unsigned long)patches[i].len);
    }
    old_list = (char *)read_all(dir, "patches.txt", INDEX_MAX, &len);
    if (!write_all(dir, "patches.txt", list, at)) { /* first: with the old index none of them fits */
        return 0;
    }
    build_name(files, n, build, sizeof(build));
    at = (size_t)snprintf(index, INDEX_MAX, "nglinux 1 %s\n", build);
    for (i = 0; i < n; i++) {
        if (!write_pieces(dir, &files[i])) {
            return 0;
        }
        if (INDEX_MAX - at < sizeof(files[i].name) + 24) {
            return 0;
        }
        at += (size_t)snprintf(index + at, INDEX_MAX - at, "%lx %lu %s\n", files[i].crc, (unsigned long)files[i].len,
                               files[i].name);
    }
    old = (char *)read_all(dir, "index.txt", INDEX_MAX, &len);
    if (!write_all(dir, "index.txt", index, at)) {
        return 0;
    }
    /* a phone may be getting the build before: only older ones go */
    d = opendir(dir);
    while (d && (e = readdir(d)) != NULL) {
        size_t k = strspn(e->d_name, "0123456789abcdef");
        if (k && k <= 8 && e->d_name[k] == '-' && e->d_name[k + 1] &&
            !e->d_name[k + 1 + strspn(e->d_name + k + 1, "0123456789")] && !in_index(index, e->d_name) &&
            !in_index(old, e->d_name) && !in_patches(list, e->d_name) && !in_patches(old_list, e->d_name) &&
            file_path(path, sizeof(path), dir, e->d_name)) {
            remove(path);
        }
    }
    if (d) {
        closedir(d);
    }
    return 1;
}

/* ---- in the child: the download ---- */

/* curl's exit code; 127 without curl. etag and etag_new can be NULL */
static int run_curl(const char *url, const char *zip, const char *etag, const char *etag_new)
{
    const char *proto = !strncmp(url, "https:", 6) ? "=https" : "=http,https";
    const char *argv[32];
    int n = 0, status;
    pid_t p;
    argv[n++] = "curl";
    argv[n++] = "-q"; /* nobody's settings */
    argv[n++] = "--silent";
    argv[n++] = "--fail";
    argv[n++] = "--location";
    argv[n++] = "--proto";
    argv[n++] = proto;
    argv[n++] = "--proto-redir";
    argv[n++] = proto;
    argv[n++] = "--connect-timeout";
    argv[n++] = "10";
    argv[n++] = "--max-time";
    argv[n++] = "150";
    argv[n++] = "--max-filesize";
    argv[n++] = "33554432";
    if (etag_new) {
        argv[n++] = "--etag-save";
        argv[n++] = etag_new;
    }
    if (etag) {
        argv[n++] = "--etag-compare";
        argv[n++] = etag;
    }
    argv[n++] = "--output";
    argv[n++] = zip;
    argv[n++] = "--url";
    argv[n++] = url;
    argv[n] = NULL;
    p = fork();
    if (p == 0) {
        execvp("curl", (char *const *)argv);
        _exit(127);
    }
    if (p < 0) {
        return 127;
    }
    while (waitpid(p, &status, 0) < 0) {
        if (errno != EINTR) {
            return 127;
        }
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1;
}

/* the patches of the same release, how many; without them phones get all of the system */
static int look_patches(const char *dir, const char *url, const char *zip, zfile *patches)
{
    char beside[sizeof(((gcs_update *)0)->url) + sizeof(PATCHES_NAME)];
    size_t len = strlen(url), end = strlen(ZIP_NAME);
    unsigned char *z;
    int n;
    if (len < end || strcmp(url + len - end, ZIP_NAME) != 0) {
        return 0;
    }
    snprintf(beside, sizeof(beside), "%.*s%s", (int)(len - end), url, PATCHES_NAME);
    n = run_curl(beside, zip, NULL, NULL);
    z = n == 0 ? read_all(dir, "new.zip", ZIP_MAX, &len) : NULL;
    remove(zip);
    n = z ? unzip(z, len, patches, 1) : 0;
    free(z);
    return n;
}

static int look(const char *dir, const char *url)
{
    static zfile files[FILES_MAX], patches[FILES_MAX];
    char zip[400], etag[400], etag_new[400], index[400];
    unsigned char *z;
    size_t len = 0;
    struct stat st;
    int r, n;
    if (mkdir(dir, 0755) != 0 && errno != EEXIST) {
        return LOOK_NO_FOLDER;
    }
    if (!file_path(zip, sizeof(zip), dir, "new.zip") || !file_path(etag, sizeof(etag), dir, "etag") ||
        !file_path(etag_new, sizeof(etag_new), dir, "etag.new") || !file_path(index, sizeof(index), dir, "index.txt") ||
        access(dir, W_OK) != 0) {
        return LOOK_NO_FOLDER;
    }
    remove(zip);
    remove(etag_new);
    r = run_curl(url, zip, stat(index, &st) == 0 && stat(etag, &st) == 0 ? etag : NULL, etag_new);
    if (r == 0 && (stat(zip, &st) != 0 || st.st_size == 0)) {
        remove(zip);
        remove(etag_new);
        return LOOK_SAME; /* 304 Not Modified */
    }
    if (r != 0) {
        remove(zip);
        remove(etag_new);
        return r == 127 ? LOOK_NO_CURL : LOOK_NO_DOWNLOAD;
    }
    z = read_all(dir, "new.zip", ZIP_MAX, &len);
    remove(zip);
    n = z ? unzip(z, len, files, 0) : 0;
    if (!n) {
        remove(etag_new);
        return LOOK_BAD_ZIP;
    }
    if (!publish(dir, files, n, patches, look_patches(dir, url, zip, patches))) {
        remove(etag_new);
        return LOOK_NO_FOLDER;
    }
    if (rename(etag_new, etag) != 0) { /* the server has no such names: always the whole download */
        remove(etag);
    }
    return LOOK_NEW;
}

/* ---- in the server ---- */

static void start(gcs_update *u)
{
    pid_t p = fork();
    if (p < 0) {
        ulog(u, 1, "PhantomOS: cannot start a process: %s", strerror(errno));
        return;
    }
    if (p == 0) {
        struct sigaction sa;
        long i, max = sysconf(_SC_OPEN_MAX);
        int fd;
        setpgid(0, 0); /* it is stopped together with its curl */
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = SIG_DFL;
        sigaction(SIGPIPE, &sa, NULL);
        sigaction(SIGINT, &sa, NULL);
        sigaction(SIGTERM, &sa, NULL);
        sigaction(SIGUSR1, &sa, NULL);
        /* none of the server's connections stays open in here */
        for (i = max > 0 && max < 65536 ? max : 65536; i-- > 0;) {
            close((int)i);
        }
        fd = open("/dev/null", O_RDWR);
        if (fd != 0 || dup(0) != 1 || dup(0) != 2) {
            _exit(LOOK_NO_FOLDER);
        }
        _exit(look(u->dir, u->url));
    }
    setpgid(p, p);
    u->child = p;
}

/* a phone asks for the index */
static void hook_look(void *ctx)
{
    gcs_update *u = (gcs_update *)ctx;
    if (u->child || (u->looked && (gc_u32)(u->now - u->started) < LOOK_AGAIN_MS)) {
        return;
    }
    u->looked = 1;
    u->started = u->now;
    start(u);
}

static int hook_busy(void *ctx)
{
    return ((gcs_update *)ctx)->child != 0;
}

gcs_update *gcs_update_create(const char *dir, const char *url, gcs_update_log_fn log, void *ctx)
{
    gcs_update *u;
    if (strlen(dir) >= sizeof(u->dir) || strlen(url) >= sizeof(u->url) ||
        (strncmp(url, "https://", 8) && strncmp(url, "http://", 7))) {
        return NULL;
    }
    u = (gcs_update *)calloc(1, sizeof(*u));
    if (u) {
        strcpy(u->dir, dir);
        strcpy(u->url, url);
        u->log = log;
        u->ctx = ctx;
    }
    return u;
}

void gcs_update_attach(gcs_update *u, struct gcs_native *n)
{
    static const gcs_native_updates hooks = { hook_look, hook_busy };
    if (u) {
        gcs_native_set_updates(n, u->dir, &hooks, u);
    }
}

void gcs_update_poll(gcs_update *u, gc_u32 now)
{
    int status;
    pid_t r;
    if (!u) {
        return;
    }
    u->now = now;
    if (!u->child) {
        return;
    }
    r = waitpid(u->child, &status, WNOHANG);
    if (r == 0) {
        if ((gc_u32)(now - u->started) >= LOOK_MAX_MS) {
            kill(-u->child, SIGKILL);
        }
        return;
    }
    if (r < 0 && errno == EINTR) {
        return;
    }
    u->child = 0;
    switch (r > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : -1) {
    case LOOK_NEW:
        ulog(u, 2, "PhantomOS: a new build is in %s", u->dir);
        break;
    case LOOK_SAME:
        ulog(u, 2, "PhantomOS: %s has the newest build", u->dir);
        break;
    case LOOK_NO_CURL:
        ulog(u, 1, "PhantomOS: no curl, phones get the last build that is here");
        break;
    case LOOK_NO_DOWNLOAD:
        ulog(u, 1, "PhantomOS: cannot download %s, phones get the last build that is here", u->url);
        break;
    case LOOK_BAD_ZIP:
        ulog(u, 1, "PhantomOS: %s is damaged or not nglinux.zip, phones get the last build that is here", u->url);
        break;
    case LOOK_NO_FOLDER:
        ulog(u, 1, "PhantomOS: cannot write to %s", u->dir);
        break;
    default:
        ulog(u, 1, "PhantomOS: looking for a new build was stopped");
        break;
    }
}

void gcs_update_destroy(gcs_update *u)
{
    if (u && u->child) {
        kill(-u->child, SIGKILL);
        waitpid(u->child, NULL, 0);
    }
    free(u);
}

#endif
