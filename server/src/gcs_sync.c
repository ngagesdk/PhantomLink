/* Optional local-only PhantomKingdom archive service. */
#include "gcs_sync.h"
#include "gcs_accounts.h"
#include "gcs_native.h"

#ifdef _WIN32
/* The durable POSIX storage implementation is not available on Windows. */
gcs_sync *gcs_sync_create(unsigned port, const char *directory, struct gcs_accounts *accounts, gcs_sync_log_fn log,
                          void *ctx)
{
    (void)log;
    (void)ctx;
    (void)port;
    (void)directory;
    (void)accounts;
    return NULL;
}
void gcs_sync_set_save_listener(gcs_sync *s, gcs_sync_save_fn fn, void *ctx)
{
    (void)s;
    (void)fn;
    (void)ctx;
}
void gcs_sync_attach(gcs_sync *s, struct gcs_native *n)
{
    (void)s;
    (void)n;
}
void gcs_sync_poll(gcs_sync *s, gc_u32 now)
{
    (void)s;
    (void)now;
}
void gcs_sync_destroy(gcs_sync *s) { (void)s; }
#else
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#define SYNC_LIMIT     (1024u * 1024u)
#define HEADER_LIMIT   8192u
/* An archive through the tunnel: a save and its identity take 16 KB at most,
 * and the answer has to fit into the queue of the bridge's messages. */
#define TUNNEL_LIMIT   (64u * 1024u)
#define CLIENTS        16
#define TIMEOUT_MS     30000u
#define ROUTE          "/v1/phantom-kingdom/save"
/* Online guessing: failed logins per account name, and over all names
 * (password spraying), before further attempts get 429 for a while. */
#define FAIL_SLOTS     64
#define FAIL_PER_NAME  10
#define FAIL_NAME_MS   (15u * 60u * 1000u)
#define FAIL_GLOBAL    60
#define FAIL_GLOBAL_MS (60u * 1000u)

typedef struct
{
    char name[GCSA_MAX_NAME + 1]; /* lower case; "" unused */
    gc_u32 since;
    unsigned fails;
} failure;

typedef struct
{
    int fd;
    gc_u32 started;
    unsigned char *in, *out;
    size_t limit; /* largest archive */
    size_t used, head, length, out_len, sent;
    int parsed, put, create;
    uint64_t expected;
    char account[GCSA_MAX_NAME + 1];
    char password_hash[41];
} client;

struct gcs_sync
{
    int listener, dir, lock;
    unsigned long sequence;
    struct gcs_accounts *accounts;
    gcs_sync_log_fn log;
    void *log_ctx;
    gcs_sync_save_fn save_listener;
    void *save_ctx;
    gc_u32 now;
    gc_u32 global_since;
    unsigned global_fails;
    failure failures[FAIL_SLOTS];
    client clients[CLIENTS];
};

static void slog(gcs_sync *s, int level, const char *fmt, ...)
{
    char line[300];
    va_list ap;
    if (!s->log) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    s->log(s->log_ctx, level, line);
}

/* A peer supplied name for the log: printable ASCII only, bounded. */
static void printable(const char *in, char out[GCSA_MAX_NAME + 3])
{
    size_t i;
    for (i = 0; in[i] && i < GCSA_MAX_NAME; i++) {
        unsigned char ch = (unsigned char)in[i];
        out[i] = (ch >= 0x20 && ch < 0x7f) ? (char)ch : '?';
    }
    if (in[i]) {
        out[i++] = '.';
        out[i++] = '.';
    }
    out[i] = 0;
}

/* The failure record of an account name (ASCII case-insensitive, like the
 * account store); with create, a new one replaces the oldest when full. */
static failure *failure_find(gcs_sync *s, const char *user, int create)
{
    char key[GCSA_MAX_NAME + 1];
    failure *slot = NULL;
    size_t i, k = strlen(user);
    if (k == 0 || k > GCSA_MAX_NAME) {
        return NULL; /* never an account name */
    }
    for (i = 0; i <= k; i++) {
        key[i] = (user[i] >= 'A' && user[i] <= 'Z') ? (char)(user[i] + 32) : user[i];
    }
    for (i = 0; i < FAIL_SLOTS; i++) {
        failure *f = &s->failures[i];
        if (f->name[0] && (gc_u32)(s->now - f->since) >= FAIL_NAME_MS) {
            f->name[0] = 0; /* its window is over */
        }
        if (f->name[0] && !strcmp(f->name, key)) {
            return f;
        }
        if (!slot || (slot->name[0] && (!f->name[0] || (gc_u32)(s->now - f->since) > (gc_u32)(s->now - slot->since)))) {
            slot = f;
        }
    }
    if (!create) {
        return NULL;
    }
    memset(slot, 0, sizeof(*slot));
    memcpy(slot->name, key, k + 1);
    slot->since = s->now;
    return slot;
}

static int throttled(gcs_sync *s, const char *user)
{
    failure *f = failure_find(s, user, 0);
    if ((gc_u32)(s->now - s->global_since) >= FAIL_GLOBAL_MS) {
        s->global_since = s->now;
        s->global_fails = 0;
    }
    return s->global_fails >= FAIL_GLOBAL || (f && f->fails >= FAIL_PER_NAME);
}

static void auth_failed(gcs_sync *s, const char *user)
{
    char shown[GCSA_MAX_NAME + 3];
    failure *f = failure_find(s, user, 1);
    if (f && f->fails < FAIL_PER_NAME) {
        f->fails++;
    }
    if (s->global_fails < FAIL_GLOBAL) {
        s->global_fails++;
    }
    printable(user, shown);
    slog(s, 1, "sync: authentication failed for '%s'%s", shown,
         (f && f->fails >= FAIL_PER_NAME) || s->global_fails >= FAIL_GLOBAL ? " (now throttled)" : "");
}

static void close_client(client *c)
{
    if (c->fd >= 0) {
        close(c->fd);
    }
    free(c->in);
    free(c->out);
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

static int nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static void response(client *c, int status, const char *reason, uint64_t revision,
                     const unsigned char *body, size_t length)
{
    char header[512], tag[80] = "";
    int n;
    if (revision) {
        snprintf(tag, sizeof(tag), "ETag: \"%" PRIu64 "\"\r\n", revision);
    }
    n = snprintf(header, sizeof(header),
                 "HTTP/1.1 %d %s\r\nConnection: close\r\nCache-Control: no-store\r\n"
                 "Content-Type: %s\r\nContent-Length: %zu\r\n%s%s\r\n",
                 status, reason, status == 200 && body ? "application/octet-stream" : "text/plain",
                 length, tag, status == 401 ? "WWW-Authenticate: Basic realm=\"PhantomKingdom\"\r\n" : status == 429 ? "Retry-After: 60\r\n"
                                                                                                                     : "");
    if (n < 0 || (size_t)n >= sizeof(header)) {
        close_client(c);
        return;
    }
    c->out = (unsigned char *)malloc((size_t)n + length);
    if (!c->out) {
        close_client(c);
        return;
    }
    memcpy(c->out, header, (size_t)n);
    if (length) {
        memcpy(c->out + n, body, length);
    }
    c->out_len = (size_t)n + length;
    free(c->in);
    c->in = NULL;
}

static void error(client *c, int status, const char *reason)
{
    response(c, status, reason, 0, (const unsigned char *)reason, strlen(reason));
}

static int b64value(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    if (c == '+') {
        return 62;
    }
    if (c == '/') {
        return 63;
    }
    return -1;
}

static int authenticate(gcs_sync *s, client *c, const char *value)
{
    unsigned char decoded[1027];
    size_t i, n, used = 0;
    char *colon;
    if (strncasecmp(value, "Basic ", 6)) {
        return 0;
    }
    value += 6;
    n = strlen(value);
    if (!n || n % 4 || n > 1368) {
        return 0;
    }
    for (i = 0; i < n; i += 4) {
        int a = b64value((unsigned char)value[i]), b = b64value((unsigned char)value[i + 1]);
        int d = value[i + 2] == '=' ? -2 : b64value((unsigned char)value[i + 2]);
        int e = value[i + 3] == '=' ? -2 : b64value((unsigned char)value[i + 3]);
        if (a < 0 || b < 0 || d == -1 || e == -1 || (d == -2 && e != -2) ||
            (i + 4 != n && (d == -2 || e == -2)) || (d == -2 && (b & 15)) ||
            (e == -2 && d >= 0 && (d & 3))) {
            return 0;
        }
        if (used + 3 >= sizeof(decoded)) {
            return 0;
        }
        decoded[used++] = (unsigned char)((a << 2) | (b >> 4));
        if (d >= 0) {
            decoded[used++] = (unsigned char)((b << 4) | (d >> 2));
        }
        if (e >= 0) {
            decoded[used++] = (unsigned char)((d << 6) | e);
        }
    }
    if (memchr(decoded, 0, used)) {
        return 0;
    }
    decoded[used] = 0;
    colon = strchr((char *)decoded, ':');
    if (!colon) {
        return 0;
    }
    *colon++ = 0;
    if (throttled(s, (char *)decoded)) {
        memset(decoded, 0, sizeof(decoded));
        return -1;
    }
    if (gcs_accounts_check(s->accounts, (char *)decoded, colon) != GCSA_OK ||
        !gcs_accounts_exists(s->accounts, (char *)decoded, c->account)) {
        auth_failed(s, (char *)decoded);
        memset(decoded, 0, sizeof(decoded));
        return 0;
    }
    {
        failure *f = failure_find(s, (char *)decoded, 0);
        if (f) {
            f->name[0] = 0; /* the right password: forget the failures */
        }
    }
    gcs_sha1_hex(colon, strlen(colon), c->password_hash);
    memset(decoded, 0, sizeof(decoded));
    return 1;
}

static int decimal(const char *v, uint64_t *out)
{
    uint64_t n = 0;
    if (!*v || (v[0] == '0' && v[1])) {
        return 0;
    }
    while (*v) {
        unsigned digit = (unsigned char)*v++ - '0';
        if (digit > 9 || n > (UINT64_MAX - digit) / 10) {
            return 0;
        }
        n = n * 10 + digit;
    }
    *out = n;
    return 1;
}

static int parse_headers(gcs_sync *s, client *c)
{
    char *text = (char *)c->in, *line, *next, *auth = NULL, *match = NULL, *none = NULL;
    uint64_t length = 0;
    int have_length = 0;
    size_t i;
    for (i = 0; i < c->head - 2; i++) {
        unsigned char ch = c->in[i];
        if (!ch || (ch == '\r' && (i + 1 >= c->head - 2 || c->in[i + 1] != '\n')) ||
            (ch == '\n' && (i == 0 || c->in[i - 1] != '\r')) ||
            (ch < 32 && ch != '\r' && ch != '\n' && ch != '\t') || ch == 127) {
            error(c, 400, "Bad Request");
            return 0;
        }
    }
    next = strstr(text, "\r\n");
    if (!next) {
        error(c, 400, "Bad Request");
        return 0;
    }
    *next = 0;
    next += 2;
    if (!strcmp(text, "GET " ROUTE " HTTP/1.1") || !strcmp(text, "GET " ROUTE " HTTP/1.0")) {
        c->put = 0;
    } else if (!strcmp(text, "PUT " ROUTE " HTTP/1.1") || !strcmp(text, "PUT " ROUTE " HTTP/1.0")) {
        c->put = 1;
    } else {
        error(c, 404, "Not Found");
        return 0;
    }
    while (*next && strncmp(next, "\r\n", 2)) {
        char *colon, *value, *end;
        line = next;
        next = strstr(line, "\r\n");
        if (!next) {
            error(c, 400, "Bad Request");
            return 0;
        }
        *next = 0;
        next += 2;
        colon = strchr(line, ':');
        if (!colon || colon == line) {
            error(c, 400, "Bad Request");
            return 0;
        }
        *colon = 0;
        for (end = line; *end; end++) {
            unsigned char ch = (unsigned char)*end;
            if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                  (ch >= '0' && ch <= '9') || ch == '-')) {
                error(c, 400, "Bad Request");
                return 0;
            }
        }
        value = colon + 1;
        while (*value == ' ' || *value == '\t') {
            value++;
        }
        end = value + strlen(value);
        while (end > value && (end[-1] == ' ' || end[-1] == '\t')) {
            *--end = 0;
        }
        if (!strcasecmp(line, "Authorization")) {
            if (auth) {
                error(c, 400, "Bad Request");
                return 0;
            }
            auth = value;
        } else if (!strcasecmp(line, "Content-Length")) {
            if (have_length || !decimal(value, &length)) {
                error(c, 400, "Bad Request");
                return 0;
            }
            have_length = 1;
        } else if (!strcasecmp(line, "Transfer-Encoding") || !strcasecmp(line, "Expect")) {
            error(c, 400, "Bad Request");
            return 0;
        } else if (!strcasecmp(line, "If-Match")) {
            if (match) {
                error(c, 400, "Bad Request");
                return 0;
            }
            match = value;
        } else if (!strcasecmp(line, "If-None-Match")) {
            if (none) {
                error(c, 400, "Bad Request");
                return 0;
            }
            none = value;
        }
    }
    {
        int ok = auth ? authenticate(s, c, auth) : 0;
        if (ok < 0) {
            error(c, 429, "Too Many Requests");
            return 0;
        }
        if (!ok) {
            error(c, 401, "Unauthorized");
            return 0;
        }
    }
    if (length > c->limit) {
        error(c, 413, "Content Too Large");
        return 0;
    }
    if (!c->put) {
        if ((have_length && length) || match || none) {
            error(c, 400, "Bad Request");
            return 0;
        }
    } else {
        if (!have_length) {
            error(c, 411, "Length Required");
            return 0;
        }
        if (!match && !none) {
            error(c, 428, "Precondition Required");
            return 0;
        }
        if (match && !none) {
            size_t n = strlen(match);
            if (n < 3 || match[0] != '"' || match[n - 1] != '"') {
                error(c, 400, "Bad Request");
                return 0;
            }
            match[n - 1] = 0;
            if (!decimal(match + 1, &c->expected) || !c->expected) {
                error(c, 400, "Bad Request");
                return 0;
            }
        } else if (none && !match && !strcmp(none, "*")) {
            c->create = 1;
        } else {
            error(c, 400, "Bad Request");
            return 0;
        }
    }
    c->length = (size_t)length;
    c->parsed = 1;
    return 1;
}

static void account_file(const char *account, char name[2 * GCSA_MAX_NAME + 1])
{
    static const char hex[] = "0123456789abcdef";
    size_t i;
    for (i = 0; account[i]; i++) {
        unsigned char b = (unsigned char)account[i];
        name[2 * i] = hex[b >> 4];
        name[2 * i + 1] = hex[b & 15];
    }
    name[2 * i] = 0;
}

static int read_all(int fd, void *data, size_t n)
{
    unsigned char *p = (unsigned char *)data;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            return 0;
        }
        p += r;
        n -= (size_t)r;
    }
    return 1;
}
static int write_all(int fd, const void *data, size_t n)
{
    const unsigned char *p = (const unsigned char *)data;
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r <= 0) {
            return 0;
        }
        p += r;
        n -= (size_t)r;
    }
    return 1;
}

static void execute(gcs_sync *s, client *c)
{
    char name[2 * GCSA_MAX_NAME + 1], temp[96];
    unsigned char revbytes[8], *body = NULL;
    struct stat st;
    uint64_t rev = 0, newrev;
    size_t size = 0;
    int fd, exists = 0, i, ok;
    const char *current = gcs_accounts_password_sha1(s->accounts, c->account);
    if (!current || strcasecmp(current, c->password_hash)) {
        error(c, 401, "Unauthorized");
        return;
    }
    account_file(c->account, name);
    fd = openat(s->dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd >= 0) {
        exists = 1;
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 8 || st.st_size > (off_t)(SYNC_LIMIT + 8) ||
            !read_all(fd, revbytes, 8)) {
            close(fd);
            error(c, 500, "Storage Error");
            return;
        }
        for (i = 0; i < 8; i++) {
            rev = (rev << 8) | revbytes[i];
        }
        if (!rev) {
            close(fd);
            error(c, 500, "Storage Error");
            return;
        }
        size = (size_t)st.st_size - 8;
        if (!c->put && size > c->limit) {
            close(fd);
            error(c, 413, "Content Too Large");
            return;
        }
        if (!c->put) {
            body = (unsigned char *)malloc(size ? size : 1);
            if (!body || !read_all(fd, body, size)) {
                free(body);
                close(fd);
                error(c, 500, "Storage Error");
                return;
            }
        }
        close(fd);
    } else if (errno != ENOENT) {
        error(c, 500, "Storage Error");
        return;
    }
    if (!c->put) {
        if (!exists) {
            error(c, 404, "Not Found");
        } else {
            response(c, 200, "OK", rev, body, size);
            free(body);
        }
        return;
    }
    if ((c->create && exists) || (!c->create && (!exists || c->expected != rev))) {
        error(c, 412, "Precondition Failed");
        return;
    }
    if (rev == UINT64_MAX) {
        error(c, 500, "Storage Error");
        return;
    }
    newrev = rev + 1;
    for (i = 7; i >= 0; i--) {
        revbytes[i] = (unsigned char)(newrev >> ((7 - i) * 8));
    }
    for (i = 0; i < 128; i++) {
        snprintf(temp, sizeof(temp), ".sync-%ld-%lu", (long)getpid(), ++s->sequence);
        fd = openat(s->dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd >= 0 || errno != EEXIST) {
            break;
        }
    }
    if (fd < 0) {
        error(c, 500, "Storage Error");
        return;
    }
    ok = write_all(fd, revbytes, 8) && write_all(fd, c->in + c->head, c->length) && fsync(fd) == 0;
    if (close(fd) != 0) {
        ok = 0;
    }
    if (ok && renameat(s->dir, temp, s->dir, name) != 0) {
        ok = 0;
    }
    if (!ok) {
        unlinkat(s->dir, temp, 0);
        error(c, 500, "Storage Error");
        return;
    }
    if (fsync(s->dir) != 0) {
        error(c, 500, "Storage Error");
        return;
    }
    slog(s, 2, "sync: '%s' stored revision %" PRIu64 " (%zu bytes)", c->account, newrev, c->length);
    if (s->save_listener) {
        struct stat saved;
        if (fstatat(s->dir, name, &saved, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(saved.st_mode)) {
            s->save_listener(s->save_ctx, c->account, c->in + c->head, c->length, (long)saved.st_mtime);
        } else {
            slog(s, 1, "sync: cannot stat stored archive for '%s'", c->account);
        }
    }
    response(c, exists ? 200 : 201, exists ? "OK" : "Created", newrev, NULL, 0);
}

/* How much of the request can come next. */
static size_t request_cap(const client *c) { return c->parsed ? c->head + c->length : HEADER_LIMIT; }

/* The request buffer has grown: answers the request once it is complete. */
static void received(gcs_sync *s, client *c)
{
    if (!c->parsed) {
        size_t i;
        for (i = 0; i + 3 < c->used; i++) {
            if (!memcmp(c->in + i, "\r\n\r\n", 4)) {
                c->head = i + 4;
                c->in[c->head - 2] = 0;
                if (!parse_headers(s, c)) {
                    return;
                }
                break;
            }
        }
    }
    if (c->parsed && c->used > c->head + c->length) {
        error(c, 400, "Bad Request");
    } else if (c->parsed && c->used == c->head + c->length) {
        execute(s, c);
    }
}

static void service(gcs_sync *s, client *c, gc_u32 now)
{
    if ((gc_u32)(now - c->started) >= TIMEOUT_MS) {
        close_client(c);
        return;
    }
    if (c->out) {
        ssize_t n = send(c->fd, c->out + c->sent, c->out_len - c->sent, 0);
        if (n > 0) {
            c->sent += (size_t)n;
            if (c->sent == c->out_len) {
                close_client(c);
            }
        } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            close_client(c);
        }
        return;
    }
    {
        size_t cap = request_cap(c);
        ssize_t n;
        if (c->used == cap) {
            if (!c->parsed) {
                error(c, 431, "Request Header Fields Too Large");
            } else {
                execute(s, c);
            }
            return;
        }
        n = recv(c->fd, c->in + c->used, cap - c->used, 0);
        if (n == 0) {
            close_client(c);
            return;
        }
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                close_client(c);
            }
            return;
        }
        c->used += (size_t)n;
        received(s, c);
    }
}

/* ---- requests through a bridge's tunnel (gcs_native_sync) ---- */

static void *tunnel_open(void *ctx)
{
    client *c = (client *)calloc(1, sizeof(*c));
    (void)ctx;
    if (!c) {
        return NULL;
    }
    c->fd = -1;
    c->limit = TUNNEL_LIMIT;
    c->in = (unsigned char *)malloc(HEADER_LIMIT + TUNNEL_LIMIT + 1);
    if (!c->in) {
        free(c);
        return NULL;
    }
    return c;
}

static int tunnel_input(void *ctx, void *call, const gc_u8 *data, size_t len, const gc_u8 **answer, size_t *answer_len)
{
    gcs_sync *s = (gcs_sync *)ctx;
    client *c = (client *)call;
    while (len && c->in && !c->out) {
        size_t k = request_cap(c) - c->used;
        if (!k) {
            error(c, 431, "Request Header Fields Too Large");
            break;
        }
        if (k > len) {
            k = len;
        }
        memcpy(c->in + c->used, data, k);
        c->used += k;
        data += k;
        len -= k;
        received(s, c);
    }
    if (c->out) {
        *answer = c->out;
        *answer_len = c->out_len;
        return 1;
    }
    return c->in ? 0 : -1; /* no memory for the answer */
}

static void tunnel_close(void *ctx, void *call)
{
    (void)ctx; /* may be gone already */
    close_client((client *)call);
    free(call);
}

void gcs_sync_attach(gcs_sync *s, struct gcs_native *n)
{
    static const gcs_native_sync hooks = { tunnel_open, tunnel_input, tunnel_close };
    if (s) {
        gcs_native_set_sync(n, &hooks, s);
    }
}

/* Temporary files of an earlier process that stopped mid-upload. The
 * exclusive lock is held, so no other writer can own them. */
static void remove_stale(gcs_sync *s)
{
    int fd = dup(s->dir);
    DIR *d = fd >= 0 ? fdopendir(fd) : NULL;
    struct dirent *e;
    if (!d) {
        if (fd >= 0) {
            close(fd);
        }
        return;
    }
    while ((e = readdir(d)) != NULL) {
        if (!strncmp(e->d_name, ".sync-", 6) && strcmp(e->d_name, ".sync-lock") &&
            unlinkat(s->dir, e->d_name, 0) == 0) {
            slog(s, 2, "sync: removed a stale temporary file");
        }
    }
    closedir(d);
}

gcs_sync *gcs_sync_create(unsigned port, const char *directory, struct gcs_accounts *accounts, gcs_sync_log_fn log,
                          void *ctx)
{
    struct sockaddr_in addr;
    gcs_sync *s = (gcs_sync *)calloc(1, sizeof(*s));
    int i, one = 1;
    if (!s) {
        return NULL;
    }
    s->listener = s->dir = s->lock = -1;
    for (i = 0; i < CLIENTS; i++) {
        s->clients[i].fd = -1;
    }
    s->accounts = accounts;
    s->log = log;
    s->log_ctx = ctx;
    if (!port || port > 65535 || !directory || !*directory || !accounts) {
        goto fail;
    }
    s->dir = open(directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (s->dir < 0) {
        goto fail;
    }
    s->lock = openat(s->dir, ".sync-lock", O_RDWR | O_CREAT | O_NOFOLLOW, 0600);
    if (s->lock < 0 || flock(s->lock, LOCK_EX | LOCK_NB) != 0) {
        goto fail;
    }
    remove_stale(s);
    s->listener = socket(AF_INET, SOCK_STREAM, 0);
    if (s->listener < 0 || !nonblocking(s->listener)) {
        goto fail;
    }
    setsockopt(s->listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((unsigned short)port);
    if (bind(s->listener, (struct sockaddr *)&addr, sizeof(addr)) || listen(s->listener, CLIENTS)) {
        goto fail;
    }
    return s;
fail:
    gcs_sync_destroy(s);
    return NULL;
}

void gcs_sync_set_save_listener(gcs_sync *s, gcs_sync_save_fn fn, void *ctx)
{
    int i;
    if (!s) {
        return;
    }
    s->save_listener = fn;
    s->save_ctx = ctx;
    if (!fn) {
        return;
    }
    for (i = 0; i < gcs_accounts_count(s->accounts); i++) {
        const char *account = gcs_accounts_name_at(s->accounts, i);
        char name[2 * GCSA_MAX_NAME + 1];
        struct stat st;
        unsigned char revision[8], *body;
        size_t len;
        int fd, j, valid_revision = 0;
        account_file(account, name);
        fd = openat(s->dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) {
            if (errno != ENOENT) {
                slog(s, 1, "sync: cannot open stored archive for '%s'", account);
            }
            continue;
        }
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 8 ||
            st.st_size > (off_t)(SYNC_LIMIT + 8) || !read_all(fd, revision, sizeof(revision))) {
            slog(s, 1, "sync: invalid stored archive for '%s'", account);
            close(fd);
            continue;
        }
        for (j = 0; j < 8; j++) {
            valid_revision |= revision[j];
        }
        len = (size_t)st.st_size - 8;
        body = (unsigned char *)malloc(len ? len : 1);
        if (!valid_revision || !body || !read_all(fd, body, len)) {
            slog(s, 1, "sync: cannot read stored archive for '%s'", account);
            free(body);
            close(fd);
            continue;
        }
        close(fd);
        fn(ctx, account, body, len, (long)st.st_mtime);
        free(body);
    }
}

void gcs_sync_poll(gcs_sync *s, gc_u32 now)
{
    int i, accepted;
    if (!s) {
        return;
    }
    s->now = now;
    for (accepted = 0; accepted < CLIENTS; accepted++) {
        int fd = accept(s->listener, NULL, NULL);
        if (fd < 0) {
            break;
        }
        for (i = 0; i < CLIENTS && s->clients[i].fd >= 0; i++) {
        }
        if (i == CLIENTS || !nonblocking(fd)) {
            close(fd);
            continue;
        }
        s->clients[i].in = (unsigned char *)malloc(HEADER_LIMIT + SYNC_LIMIT + 1);
        if (!s->clients[i].in) {
            close(fd);
            continue;
        }
        s->clients[i].fd = fd;
        s->clients[i].limit = SYNC_LIMIT;
        s->clients[i].started = now;
    }
    for (i = 0; i < CLIENTS; i++) {
        if (s->clients[i].fd >= 0) {
            service(s, &s->clients[i], now);
        }
    }
}

void gcs_sync_destroy(gcs_sync *s)
{
    int i;
    if (!s) {
        return;
    }
    for (i = 0; i < CLIENTS; i++) {
        close_client(&s->clients[i]);
    }
    if (s->listener >= 0) {
        close(s->listener);
    }
    if (s->lock >= 0) {
        close(s->lock);
    }
    if (s->dir >= 0) {
        close(s->dir);
    }
    free(s);
}
#endif
