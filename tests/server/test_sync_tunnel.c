/* Pocket Kingdom save sync through a bridge's tunnel: gcs_native with the real
 * storage of gcs_sync.c. Requests in pieces, revisions, logins, limits, and
 * connections that are left open.
 *
 * SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "gc_test.h"
#include "gcs_accounts.h"
#include "gcs_native.h"
#include "gcs_sync.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define ACC   "test_sync_tunnel_accounts.txt"
#define ROUTE "/v1/phantom-kingdom/save"
#define ALICE "Authorization: Basic QWxpY2U6cHc=\r\n" /* Alice:pw */
#define WRONG "Authorization: Basic QWxpY2U6bm8=\r\n" /* Alice:no */

static char rx[256 * 1024];
static size_t rx_len;
static int fins, resets;
static int peer_a, peer_b;

static void io_send(void *ctx, void *key, const gc_u8 *data, size_t len)
{
    gcn_msg m;
    (void)ctx;
    (void)key;
    CHECK(gcn_decode(data, len, &m));
    if (m.type == GCN_MT_TCP_DATA) {
        CHECK(m.len <= GCN_SRV_CHUNK);
        CHECK(rx_len + m.len < sizeof(rx));
        memcpy(rx + rx_len, m.data, m.len);
        rx_len += m.len;
        rx[rx_len] = 0;
    } else if (m.type == GCN_MT_TCP_CLOSE) {
        if (m.how == GCN_CLOSE_FIN) {
            fins++;
        } else {
            resets++;
        }
    }
}

static void feed(gcs_native *n, void *key, int type, gc_u16 id, int how, const void *data, size_t len)
{
    static gc_u8 buf[2048];
    gcn_msg m;
    size_t k;
    memset(&m, 0, sizeof(m));
    m.type = (gc_u8)type;
    m.id = id;
    m.port = GCSN_SYNC_PORT;
    m.peer_port = 1024;
    m.how = (gc_u8)how;
    m.data = (const gc_u8 *)data;
    m.len = len;
    k = gcn_encode(&m, buf, sizeof(buf));
    CHECK(k > 0);
    gcs_native_input(n, key, buf, k);
}

static void begin(gcs_native *n, void *key, gc_u16 id)
{
    rx_len = 0;
    rx[0] = 0;
    fins = resets = 0;
    feed(n, key, GCN_MT_TCP_OPEN, id, 0, NULL, 0);
}

static void put_all(gcs_native *n, void *key, gc_u16 id, const char *d, size_t len, size_t piece)
{
    size_t at;
    for (at = 0; at < len; at += piece) {
        feed(n, key, GCN_MT_TCP_DATA, id, 0, d + at, len - at < piece ? len - at : piece);
    }
}

/* One request; the status of the answer, 0 if there is none. */
static int ask(gcs_native *n, const char *method, const char *headers, const char *body, size_t len, size_t piece)
{
    static char req[128 * 1024];
    static gc_u16 id = 1;
    int k = snprintf(req, sizeof(req), "%s " ROUTE " HTTP/1.1\r\n%s", method, headers);
    if (body) {
        k += snprintf(req + k, sizeof(req) - (size_t)k, "Content-Length: %u\r\n", (unsigned)len);
    }
    k += snprintf(req + k, sizeof(req) - (size_t)k, "\r\n");
    CHECK((size_t)k + len < sizeof(req));
    if (len) {
        memcpy(req + k, body, len);
    }
    begin(n, &peer_a, ++id);
    put_all(n, &peer_a, id, req, (size_t)k + len, piece);
    if (fins) {
        feed(n, &peer_a, GCN_MT_TCP_CLOSE, id, GCN_CLOSE_FIN, NULL, 0);
    }
    return rx_len > 12 ? atoi(rx + 9) : 0;
}

static const char *body_of(void)
{
    const char *p = strstr(rx, "\r\n\r\n");
    return p ? p + 4 : "";
}

static unsigned free_port(void)
{
    struct sockaddr_in a;
    socklen_t k = sizeof(a);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(fd >= 0 && bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0);
    CHECK(getsockname(fd, (struct sockaddr *)&a, &k) == 0);
    close(fd);
    return ntohs(a.sin_port);
}

int main(void)
{
    char dir[] = "test_sync_tunnel_XXXXXX", path[128];
    static char big[70000];
    gcs_native_stats st;
    gcs_native_io io;
    gcs_native *n;
    gcs_sync *s;
    FILE *f;
    int i;

    f = fopen(ACC, "wb");
    CHECK(f != NULL);
    fputs("Alice\tpwsha1\t1a91d62f7ca67399625a4368a6ab5d4a3baa6073\nAlice\timei\t111\n", f);
    fclose(f);
    CHECK(mkdtemp(dir) != NULL);
    memset(&io, 0, sizeof(io));
    io.send = io_send;
    n = gcs_native_create(&io, NULL, ACC, NULL, NULL, NULL, NULL);
    CHECK(n != NULL);
    CHECK_EQ(gcs_accounts_check(gcs_native_accounts(n), "Alice", "pw"), GCSA_OK);

    /* off unless it is attached */
    begin(n, &peer_a, 1);
    CHECK_EQ(resets, 1);

    s = gcs_sync_create(free_port(), dir, gcs_native_accounts(n), NULL, NULL);
    CHECK(s != NULL);
    gcs_sync_attach(s, n);
    gcs_native_poll(n, 1000);
    gcs_sync_poll(s, 1000);

    /* the contract, with a request in one piece, in small ones and byte by byte */
    CHECK_EQ(ask(n, "GET", ALICE, NULL, 0, 1000), 404);
    CHECK_EQ(fins, 1);
    CHECK_EQ(ask(n, "GET", "", NULL, 0, 1000), 401);
    CHECK_EQ(ask(n, "GET", WRONG, NULL, 0, 1000), 401);
    CHECK_EQ(ask(n, "PUT", ALICE, "one", 3, 1000), 428);
    CHECK_EQ(ask(n, "PUT", ALICE "If-None-Match: *\r\n", "one", 3, 7), 201);
    CHECK(strstr(rx, "ETag: \"1\"") != NULL);
    CHECK_EQ(ask(n, "PUT", ALICE "If-None-Match: *\r\n", "two", 3, 1000), 412);
    CHECK_EQ(ask(n, "PUT", ALICE "If-Match: \"1\"\r\n", "two", 3, 1), 200);
    CHECK_EQ(ask(n, "GET", ALICE, NULL, 0, 1), 200);
    CHECK(strstr(rx, "ETag: \"2\"") != NULL && !strcmp(body_of(), "two"));

    /* the largest archive comes back as it was, one byte more is refused */
    for (i = 0; i < (int)sizeof(big); i++) {
        big[i] = (char)(i * 7 + i / 251);
    }
    CHECK_EQ(ask(n, "PUT", ALICE "If-Match: \"2\"\r\n", big, 65536, 1000), 200);
    CHECK_EQ(ask(n, "GET", ALICE, NULL, 0, 1000), 200);
    CHECK(rx_len == (size_t)(body_of() - rx) + 65536 && !memcmp(body_of(), big, 65536));
    CHECK_EQ(ask(n, "PUT", ALICE "If-Match: \"3\"\r\n", big, 65537, 1000), 413);

    /* a larger one that came over HTTPS */
    snprintf(path, sizeof(path), "%s/416c696365", dir);
    f = fopen(path, "wb");
    CHECK(f != NULL);
    fwrite("\0\0\0\0\0\0\0\4", 1, 8, f);
    fwrite(big, 1, 65537, f);
    fclose(f);
    CHECK_EQ(ask(n, "GET", ALICE, NULL, 0, 1000), 413);

    /* headers without an end */
    memset(big, 'a', sizeof(big));
    begin(n, &peer_a, 500);
    put_all(n, &peer_a, 500, big, 9000, 1000);
    CHECK_EQ(atoi(rx + 9), 431);
    CHECK_EQ(fins, 1);
    feed(n, &peer_a, GCN_MT_TCP_CLOSE, 500, GCN_CLOSE_FIN, NULL, 0);
    gcs_native_get_stats(n, &st);
    CHECK_EQ(st.conns, 0);

    /* two at a time for one N-Gage, but another one gets in */
    begin(n, &peer_a, 601);
    begin(n, &peer_a, 602);
    CHECK_EQ(resets, 0);
    begin(n, &peer_a, 603);
    CHECK_EQ(resets, 1);
    begin(n, &peer_b, 601);
    CHECK_EQ(resets, 0);
    /* the N-Gage goes away; the other one's request is never finished */
    gcs_native_peer_gone(n, &peer_a);
    gcs_native_poll(n, 1000 + GCSN_SYNC_MS - 1);
    CHECK_EQ(resets, 0);
    gcs_native_poll(n, 1000 + GCSN_SYNC_MS);
    CHECK_EQ(resets, 1);
    gcs_native_get_stats(n, &st);
    CHECK_EQ(st.conns, 0);

    /* guessing: also the right password has to wait then */
    for (i = 0; i < 10; i++) {
        CHECK_EQ(ask(n, "GET", WRONG, NULL, 0, 1000), 401);
    }
    CHECK_EQ(ask(n, "GET", ALICE, NULL, 0, 1000), 429);

    /* the end, with a request still open, in the server's order */
    begin(n, &peer_a, 700);
    feed(n, &peer_a, GCN_MT_TCP_DATA, 700, 0, "GET ", 4);
    gcs_sync_destroy(s);
    gcs_native_destroy(n);
    remove(path);
    snprintf(path, sizeof(path), "%s/.sync-lock", dir);
    remove(path);
    CHECK(rmdir(dir) == 0);
    remove(ACC);
    TEST_MAIN_END();
}
