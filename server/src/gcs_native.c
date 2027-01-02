/** @file gcs_native.c
 *
 *  N-Gage Arena back ends in their native protocols, see gcs_native.h.
 *  The answer formats come from the parsers in the Arena DLLs
 *  (cafmlogin, cafmmenumanager, cafmcustomize, cafmplay; docs/ARENA.md).
 *
 *  Copyright (c) 2023-2027, Michael Fitzmayer. All rights reserved.
 *  SPDX-License-Identifier: MIT
 *
 **/

#include "gcs_native.h"
#include "gc_link.h"
#include "gcs_accounts.h"
#include "gcs_habbo.h"
#include "gcs_pages.h"
#include "gcs_pk.h"
#include "gcs_ptg.h"
#include "gcs_rifts.h"
#include "gcs_roster.h"
#include "gcs_scores.h"
#include "gcs_snap.h"
#include "gcs_ssx.h"
#include "gcs_tourney.h"
#include "gcs_wwp.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>

#if defined(_WIN32) && !defined(S_ISDIR)
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif

#define MAX_NAME  64
#define MAX_PEERS 256 /* (peer, user) logins: bridges and direct clients */

#define K_OTHER  0
#define K_HTTP   1
#define K_XMPP   2
#define K_SYNC   3
#define K_UPDATE 4 /* the request came, its answer waits for GitHub */

/* Profile fields in view order, stored under their request names. The client
 * sends game types as favMusic and music as editFavorites. */
static const char *const FIELDS[] = {
    "firstName", "lastName", "emailAddress",                                                          /* 0..2   */
    "displayFirstName", "displayLastName", "displayCity", "displayState", "displayCountry",           /* 3..7   */
    "gameReleaseNews", "tournamentNews", "ladderNews", "downloadNews", "activityNews",                /* 8..12  */
    "ngageNews", "sendEmail", "favGame", "favMusic", "editFavorites", "favFood", "hobbies", "zodiac", /* 13..20 */
    "quote", "question", "answer"                                                                     /* 21..23 */
};
#define F_QUESTION 22
#define F_ANSWER   23

#define MAX_SESSIONS 256

/* view operation -> edit operation, fields, kind */
#define V_STR   0
#define V_BOOL  1
#define V_MIXED 2 /* bool, string */
#define V_QUOTE 3
typedef struct
{
    const char *view;
    const char *edit;
    int first, count, kind;
} view_op;

static const view_op VIEWS[] = {
    { "viewAccount", "editAccount", 0, 3, V_STR },
    { "viewDisplayOptions", "editDisplayOptions", 3, 5, V_BOOL },
    { "viewAlertSubscriptions", "editAlertSubscriptions", 8, 6, V_BOOL },
    { "viewAlertOptions", "editAlertOptions", 14, 2, V_MIXED }, /* sendEmail, emailAddress (field 2) */
    { "viewFavorites", "editFavorites", 15, 6, V_STR },
    { "viewQuote", "editQuote", 21, 1, V_QUOTE },
};
#define N_VIEWS ((int)(sizeof(VIEWS) / sizeof(VIEWS[0])))

typedef struct
{
    int used;
    void *key;
    gc_u16 id;
    gc_u16 port;
    int kind;
    char *buf; /* pending input */
    size_t len;
    int peer_eof;
    int xmpp_started;
    char xmpp_user[MAX_NAME];
    char xmpp_res[33]; /* resource of the SegaChat login */
    int xmpp_online;   /* initial presence sent */
    gc_u32 xmpp_since; /* order of the SegaChat logins */
    int dir_watch;     /* asked for the directory: hears who comes and goes */
    char *xmpp_pres;   /* children of the last presence (ext_pres ...) */
    void *sync;        /* K_SYNC: the request, see gcs_native_sync */
    gc_u32 opened;     /* K_SYNC: when; K_UPDATE: since when it waits */
} conn;

/* A Community login seen on a peer.  A bridge carries one N-Gage, but a
 * direct client address (gcs_direct.h) can be shared by several N-Gages
 * behind the same carrier NAT, so a peer can have several users; the
 * latest one is the fallback for requests without a session cookie. */
typedef struct
{
    void *key;
    gc_u32 stamp; /* order of the logins, 0 = free */
    char user[MAX_NAME];
} peer_user;

/* a datagram too large for one tunnel message, being put together */
typedef struct
{
    void *key;
    gc_u8 addr[4];
    gc_u16 port, peer_port, id, total;
    gc_u32 t;
    size_t got;
    gc_u8 *d, *map;
} udp_part;

/* Community service sessions: JSESSIONID -> user */
typedef struct
{
    char id[40];
    char user[MAX_NAME];
} session;

struct gcs_native
{
    gcs_native_io io;
    void *ctx;
    conn conns[GCSN_MAX_CONNS];
    peer_user peers[MAX_PEERS];
    session sessions[MAX_SESSIONS];
    int next_session;
    gc_u32 token_ctr;
    gc_u32 login_ctr;
    gcs_accounts *acc;
    gcs_snap *snap;       /* SNAP game server (UDP) */
    gcs_rifts *rifts;     /* Rifts: Promise of Power game server */
    gcs_pk *pk;           /* Pocket Kingdom game server */
    gcs_ptg *ptg;         /* Pathway to Glory: Ikusa Islands game server */
    gcs_habbo *habbo;     /* Habbo Console (Habbo Islands, port 8080) */
    gcs_scores *scores;   /* SegaChat leaderboards (Ashen) */
    gcs_roster *roster;   /* SegaChat friends, requests, offline messages */
    gcs_tourney *tourney; /* tournaments and activities (device pages) */
    gcs_ssx *ssx;         /* SSX Out of Bounds (UDP port 41001) */
    gcs_random_u32 rnd;   /* random source for keys, NULL: weak */
    void *rnd_ctx;
    gc_u32 rng;
    udp_part parts[GCSN_UDP_PARTS]; /* datagrams arriving in parts */
    void *dying_key;                /* peer being dropped: nothing is sent to it */
    gc_u32 push_ctr;                /* ids of roster pushes */
    gc_u32 xmpp_ctr;                /* SegaChat logins */
    char www[256];                  /* device pages folder, "" none */
    char pk_web[256];               /* website assets and data.json output, "" disabled */
    const char *(*pk_area_lookup)(void *ctx, int area);
    void *pk_area_ctx;
    gcs_native_sync sync; /* save sync, open NULL: off */
    void *sync_ctx;
    char updates_dir[256]; /* builds of PhantomOS, "" none */
    gcs_native_updates updates;
    void *updates_ctx;
    gc_u32 now;
    gcs_native_stats st;
};

static int pk_web_refresh(gcs_native *n);
static void pk_state_changed(void *ctx);

/* ---- logging ---- */

static void nlog(gcs_native *n, int level, const char *fmt, ...)
{
    char line[600];
    va_list ap;
    size_t i;
    if (!n->io.log) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    for (i = 0; line[i]; i++) {
        if ((unsigned char)line[i] < 0x20 || line[i] == 0x7f) {
            line[i] = ' ';
        }
    }
    n->io.log(n->ctx, level, line);
}

#define LOG_W(...) nlog(n, 1, "native: " __VA_ARGS__)
#define LOG_I(...) nlog(n, 2, "native: " __VA_ARGS__)
#define LOG_D(...) nlog(n, 3, "native: " __VA_ARGS__)

static void copy_str(char *dst, const char *src, size_t cap)
{
    size_t k = strlen(src);
    if (k >= cap) {
        k = cap - 1;
    }
    memcpy(dst, src, k);
    dst[k] = 0;
}

/* ---- growing output buffer ---- */

typedef struct
{
    char *d;
    size_t len, cap;
    int oom;
} sbuf;

static void sb_add(sbuf *b, const char *s, size_t k)
{
    if (b->oom) {
        return;
    }
    if (b->len + k + 1 > b->cap) {
        size_t nc = (b->len + k + 1) * 2;
        char *nd = (char *)realloc(b->d, nc);
        if (!nd) {
            b->oom = 1;
            return;
        }
        b->d = nd;
        b->cap = nc;
    }
    memcpy(b->d + b->len, s, k);
    b->len += k;
    b->d[b->len] = 0;
}

static void sb_str(sbuf *b, const char *s)
{
    sb_add(b, s, strlen(s));
}

static void sb_fmt(sbuf *b, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    int k;
    va_start(ap, fmt);
    k = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (k > 0) {
        sb_add(b, tmp, (size_t)k < sizeof(tmp) ? (size_t)k : sizeof(tmp) - 1);
    }
}

static void sb_xml(sbuf *b, const char *s)
{
    for (; *s; s++) {
        switch (*s) {
        case '<':
            sb_str(b, "&lt;");
            break;
        case '>':
            sb_str(b, "&gt;");
            break;
        case '&':
            sb_str(b, "&amp;");
            break;
        case '"':
            sb_str(b, "&quot;");
            break;
        case '\'':
            sb_str(b, "&apos;");
            break;
        default:
            sb_add(b, s, 1);
        }
    }
}

/* ---- XML helpers (the client's XML is simple and generated) ---- */

static void xml_unescape(char *s)
{
    static const struct
    {
        const char *e;
        char c;
    } ents[] = { { "&lt;", '<' }, { "&gt;", '>' }, { "&amp;", '&' }, { "&quot;", '"' }, { "&apos;", '\'' } };
    char *w = s;
    while (*s) {
        int i, hit = 0;
        if (*s == '&') {
            for (i = 0; i < 5; i++) {
                size_t k = strlen(ents[i].e);
                if (!strncmp(s, ents[i].e, k)) {
                    *w++ = ents[i].c;
                    s += k;
                    hit = 1;
                    break;
                }
            }
        }
        if (!hit) {
            *w++ = *s++;
        }
    }
    *w = 0;
}

/* Text of the first element <name ...>text</name> (or <name/>) in xml;
 * 1 if found. */
static int xml_field(const char *xml, size_t len, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name), i;
    for (i = 0; i + nl + 2 <= len; i++) {
        const char *p = xml + i;
        const char *gt, *end, *e;
        char closing[80];
        size_t k;
        if (p[0] != '<' || strncmp(p + 1, name, nl) || (p[nl + 1] != ' ' && p[nl + 1] != '>' && p[nl + 1] != '/')) {
            continue;
        }
        end = xml + len;
        gt = (const char *)memchr(p, '>', (size_t)(end - p));
        if (!gt) {
            return 0;
        }
        if (gt[-1] == '/') {
            out[0] = 0;
            return 1;
        }
        snprintf(closing, sizeof(closing), "</%s>", name);
        for (e = gt + 1; e + strlen(closing) <= end; e++) {
            if (!strncmp(e, closing, strlen(closing))) {
                break;
            }
        }
        if (e + strlen(closing) > end) {
            return 0;
        }
        k = (size_t)(e - gt - 1);
        if (k >= cap) {
            k = cap - 1;
        }
        memcpy(out, gt + 1, k);
        out[k] = 0;
        xml_unescape(out);
        return 1;
    }
    return 0;
}

static const char *find_n(const char *hay, size_t len, const char *needle)
{
    size_t k = strlen(needle), i;
    if (k > len) {
        return NULL;
    }
    for (i = 0; i + k <= len; i++) {
        if (!memcmp(hay + i, needle, k)) {
            return hay + i;
        }
    }
    return NULL;
}

static int ieq_prefix(const char *s, const char *prefix)
{
    for (; *prefix; s++, prefix++) {
        char a = *s, b = *prefix;
        if (a >= 'A' && a <= 'Z') {
            a = (char)(a + 32);
        }
        if (b >= 'A' && b <= 'Z') {
            b = (char)(b + 32);
        }
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

/* ---- accounts (gcs_accounts) ---- */

static void acc_log(void *ctx, int level, const char *line)
{
    gcs_native *n = (gcs_native *)ctx;
    nlog(n, level, "%s", line);
}

static const char *pf(gcs_native *n, const char *user, int f)
{
    return gcs_accounts_get(n->acc, user, FIELDS[f]);
}

static const char *boolstr(const char *v)
{
    return (ieq_prefix(v, "true") || ieq_prefix(v, "yes") || !strcmp(v, "1")) ? "true" : "false";
}

/* ---- users per peer (the client sends the name only at login) ---- */

static const char *peer_user_get(gcs_native *n, void *key)
{
    int i, best = -1;
    for (i = 0; i < MAX_PEERS; i++) {
        if (n->peers[i].stamp && n->peers[i].key == key &&
            (best < 0 || GC_TIME_BEFORE(n->peers[best].stamp, n->peers[i].stamp))) {
            best = i;
        }
    }
    return best < 0 ? "" : n->peers[best].user; /* "": matches no account */
}

static void peer_user_set(gcs_native *n, void *key, const char *user)
{
    int i, slot = -1;
    for (i = 0; i < MAX_PEERS; i++) {
        if (n->peers[i].stamp && n->peers[i].key == key && !strcmp(n->peers[i].user, user)) {
            slot = i; /* the same user again */
            break;
        }
    }
    for (i = 0; slot < 0 && i < MAX_PEERS; i++) {
        if (!n->peers[i].stamp) {
            slot = i;
        }
    }
    if (slot < 0) { /* full: replace the oldest login */
        slot = 0;
        for (i = 1; i < MAX_PEERS; i++) {
            if (GC_TIME_BEFORE(n->peers[i].stamp, n->peers[slot].stamp)) {
                slot = i;
            }
        }
    }
    if (++n->login_ctr == 0) {
        n->login_ctr = 1;
    }
    n->peers[slot].key = key;
    n->peers[slot].stamp = n->login_ctr;
    copy_str(n->peers[slot].user, user, MAX_NAME);
}

/* A new random session id for user ("PL" + 32 hex digits). */
static void session_new(gcs_native *n, const char *user, char *out, size_t cap)
{
    char seed[160], h[41];
    session *se = &n->sessions[n->next_session];
    n->next_session = (n->next_session + 1) % MAX_SESSIONS;
    /* The id is a bearer credential (it can change the password): mix in
     * 128 bits from the CSPRNG when the host provides one. */
    snprintf(seed, sizeof(seed), "%s|%lu|%lu|%p|%lu|%08lx%08lx%08lx%08lx", user, (unsigned long)time(NULL),
             (unsigned long)clock(), (void *)se, (unsigned long)++n->token_ctr,
             (unsigned long)(n->rnd ? n->rnd(n->rnd_ctx) : 0), (unsigned long)(n->rnd ? n->rnd(n->rnd_ctx) : 0),
             (unsigned long)(n->rnd ? n->rnd(n->rnd_ctx) : 0), (unsigned long)(n->rnd ? n->rnd(n->rnd_ctx) : 0));
    gcs_sha1_hex(seed, strlen(seed), h);
    snprintf(se->id, sizeof(se->id), "PL%.32s", h);
    copy_str(se->user, user, sizeof(se->user));
    copy_str(out, se->id, cap);
}

static int session_user(gcs_native *n, const char *sid, char *out, size_t cap)
{
    int i;
    if (!sid[0]) {
        return 0;
    }
    for (i = 0; i < MAX_SESSIONS; i++) {
        if (n->sessions[i].id[0] && !strcmp(n->sessions[i].id, sid)) {
            copy_str(out, n->sessions[i].user, cap);
            return 1;
        }
    }
    return 0;
}

/* ---- tunnel output ---- */

static void send_net(gcs_native *n, void *key, const gcn_msg *m)
{
    gc_u8 buf[GC_LINK_MAX_MSG];
    size_t k = gcn_encode(m, buf, sizeof(buf));
    if (k) {
        n->io.send(n->ctx, key, buf, k);
    }
}

static void tcp_write(gcs_native *n, conn *c, const char *d, size_t len)
{
    gcn_msg m;
    size_t off;
    const size_t chunk = GCN_SRV_CHUNK;
    memset(&m, 0, sizeof(m));
    m.type = GCN_MT_TCP_DATA;
    m.id = c->id;
    for (off = 0; off < len; off += chunk) {
        m.data = (const gc_u8 *)d + off;
        m.len = len - off > chunk ? chunk : len - off;
        send_net(n, c->key, &m);
    }
}

static void xmpp_offline(gcs_native *n, conn *c);
static conn *xmpp_conn_of(gcs_native *n, const char *user);

static void conn_free(gcs_native *n, conn *c)
{
    if (c->xmpp_online) {
        /* the chat connection closing (not a presence "unavailable", not a
         * newer connection of the same user taking over) tells SNAP the
         * phone may be gone: a player whose game died otherwise left the
         * others in its room waiting for GCSS_IDLE_MS */
        conn *newest = xmpp_conn_of(n, c->xmpp_user);
        if (!newest || newest == c) {
            gcs_snap_user_closed(n->snap, c->xmpp_user);
        }
        xmpp_offline(n, c);
    }
    if (c->sync) {
        n->sync.close(n->sync_ctx, c->sync);
    }
    free(c->buf);
    free(c->xmpp_pres);
    memset(c, 0, sizeof(*c));
}

static void tcp_close(gcs_native *n, conn *c, int how)
{
    gcn_msg m;
    memset(&m, 0, sizeof(m));
    m.type = GCN_MT_TCP_CLOSE;
    m.id = c->id;
    m.how = (gc_u8)how;
    send_net(n, c->key, &m);
    if (how == GCN_CLOSE_RESET || c->peer_eof) {
        conn_free(n, c);
    } else {
        c->kind = K_OTHER; /* half closed: ignore further input */
    }
}

/* ---- Community web service ---- */

#define SOAP_HEAD                                                                                             \
    "<?xml version=\"1.0\" encoding=\"utf-8\"?>"                                                              \
    "<soapenv:Envelope xmlns:soapenv=\"http://schemas.xmlsoap.org/soap/envelope/\" "                          \
    "xmlns:xsd=\"http://www.w3.org/2001/XMLSchema\" xmlns:xsi=\"http://www.w3.org/2001/XMLSchema-instance\">" \
    "<soapenv:Body><ns1:%sResponse soapenv:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\" "      \
    "xmlns:ns1=\"urn:CommunityApp\">"

static void items(gcs_native *n, sbuf *b, const char *user, const view_op *v)
{
    int i;
    for (i = 0; i < v->count; i++) {
        int f = v->first + i;
        const char *val = pf(n, user, f);
        if (v->kind == V_MIXED && i == 1) {
            val = pf(n, user, 2); /* emailAddress */
        }
        if (v->kind == V_BOOL || (v->kind == V_MIXED && i == 0)) {
            sb_fmt(b, "<item>%s</item>", boolstr(val));
        } else {
            sb_str(b, "<item>");
            sb_xml(b, val);
            sb_str(b, "</item>");
        }
    }
}

static int is_login_op(const char *op)
{
    return !strcmp(op, "authenticateUser2") || !strcmp(op, "authenticateUser") || !strcmp(op, "createUser");
}

/* Login operations: check or create the shared account (gcs_accounts).
 * Returns the gcs_accounts result; user gets the account's spelling. */
static int soap_login(gcs_native *n, sbuf *b, const char *op, char *user, size_t ucap, const char *body, size_t blen)
{
    char pw[GCSA_MAX_VALUE + 1], imei[64], canon[GCSA_MAX_NAME + 1];
    int r;
    pw[0] = imei[0] = 0;
    xml_field(body, blen, "password", pw, sizeof(pw));
    if (!xml_field(body, blen, "imei", imei, sizeof(imei))) {
        imei[0] = 0;
    }
    r = gcs_accounts_login(n->acc, user, pw, imei);
    if (r >= 0 && gcs_accounts_exists(n->acc, user, canon)) {
        copy_str(user, canon, ucap);
    }
    LOG_I("soap: %s '%s': %s", op, user, gcs_accounts_result_str(r));
    /* cafmlogin: "xsd:boolean" + "true", then the first "xsd:string"
     * after it is the Arena user name (Jabber login, URLs) */
    sb_fmt(b, "<%sReturn xsi:type=\"xsd:boolean\">%s</%sReturn>", op, r >= 0 ? "true" : "false", op);
    if (r >= 0) {
        sb_str(b, "<username xsi:type=\"xsd:string\">");
        sb_xml(b, user);
        sb_str(b, "</username>");
    }
    return r;
}

static void soap_body(gcs_native *n, sbuf *b, const char *op, const char *user, int by_session, const char *body,
                      size_t blen)
{
    char val[GCSA_MAX_VALUE + 1];
    int i, k, err = 0;
    int known = gcs_accounts_exists(n->acc, user, NULL);

    if (!strcmp(op, "checkImei")) {
        sb_fmt(b, "<%sReturn xsi:type=\"xsd:boolean\">true</%sReturn>", op, op);
        return;
    }
    if (!strcmp(op, "getNewAlertStatus")) {
        sb_fmt(b, "<%sReturn>false</%sReturn>", op, op);
        return;
    }
    for (i = 0; i < N_VIEWS; i++) {
        const view_op *v = &VIEWS[i];
        if (!strcmp(op, v->view)) {
            if (v->kind == V_QUOTE) {
                sb_str(b, "<viewQuoteReturn xsi:type=\"xsd:string\">");
                sb_xml(b, pf(n, user, v->first));
                sb_str(b, "</viewQuoteReturn>");
                return;
            }
            sb_fmt(b, "<%sReturn>", op);
            if (i == 0 && !pf(n, user, 0)[0] && !pf(n, user, 1)[0] && !pf(n, user, 2)[0]) {
                sb_str(b, "<item>");
                sb_xml(b, user);
                sb_str(b, "</item><item></item><item></item>");
            } else {
                items(n, b, user, v);
            }
            sb_fmt(b, "</%sReturn>", op);
            return;
        }
        if (!strcmp(op, v->edit)) {
            for (k = 0; k < v->count; k++) {
                int f = v->first + k;
                if (v->kind == V_MIXED && k == 1) {
                    f = 2;
                }
                if (xml_field(body, blen, FIELDS[f], val, sizeof(val)) && gcs_accounts_set(n->acc, user, FIELDS[f], val)) {
                    err = 1;
                }
            }
            if (!known) {
                err = 1;
            }
            LOG_I("%s for '%s': %s", op, user, err ? "not saved (not logged in)" : "saved");
            break;
        }
    }
    if (!strcmp(op, "changePassword")) {
        char old[GCSA_MAX_VALUE + 1];
        int have_old = xml_field(body, blen, "oldPassword", old, sizeof(old)) ||
                       xml_field(body, blen, "password", old, sizeof(old));
        if (!known || !xml_field(body, blen, "newPassword", val, sizeof(val)) || !val[0]) {
            err = 1;
        } else if (have_old ? gcs_accounts_check(n->acc, user, old) != GCSA_OK : !by_session) {
            /* Without the old password only a request carrying the login's
             * session cookie may change it: the fallback identity (the last
             * login through the same bridge or public IP address) is shared
             * by everyone behind that address, and the password also guards
             * the account's save sync archive. */
            LOG_W("changePassword for '%s': %s", user, have_old ? "the old password is wrong" : "no old password and no session");
            err = 1;
        } else {
            err = gcs_accounts_set_password(n->acc, user, val) != 0;
        }
    } else if (!strcmp(op, "getSecurityQuestion")) {
        sb_fmt(b, "<%sReturn xsi:type=\"xsd:string\">", op);
        sb_xml(b, pf(n, user, F_QUESTION));
        sb_fmt(b, "</%sReturn>", op);
        return;
    } else if (!strcmp(op, "updateSecurityQA")) {
        if (xml_field(body, blen, "question", val, sizeof(val)) && gcs_accounts_set(n->acc, user, FIELDS[F_QUESTION], val)) {
            err = 1;
        }
        if (xml_field(body, blen, "answer", val, sizeof(val)) && gcs_accounts_set(n->acc, user, FIELDS[F_ANSWER], val)) {
            err = 1;
        }
        if (!known) {
            err = 1;
        }
    }
    /* the edit, change, delete, unlink and update operations: errorCode 0 is success */
    sb_fmt(b, "<%sReturn><errorCode xsi:type=\"xsd:int\">%d</errorCode></%sReturn>", op, err, op);
}

#define LIST_XML                                                                                          \
    "<?xml version=\"1.0\" encoding=\"utf-8\"?><list><currentStart value=\"0\"/><listTotal value=\"0\"/>" \
    "</list>"
/* black like the Arena menus around it */
#define PAGE_HTML                                                                                                         \
    "<?xml version=\"1.0\" encoding=\"utf-8\"?><!DOCTYPE html PUBLIC \"-//WAPFORUM//DTD XHTML Mobile 1.0//EN\" "          \
    "\"http://www.wapforum.org/DTD/xhtml-mobile10.dtd\"><html xmlns=\"http://www.w3.org/1999/xhtml\"><head>"              \
    "<title>N-Gage Arena</title><style type=\"text/css\">body { background-color: #080808; color: #eeeeee; "              \
    "font-family: monospace; font-size: 14px; margin: 4px; }.header { background-color: #292929; color: #ffffff; "        \
    "border: 2px solid #777777; padding: 5px; font-size: 18px; font-weight: bold; }.section { background-color: "         \
    "#a60000; color: #ffffff; border: 1px solid #660000; padding: 4px; font-weight: bold; }.content { background-color: " \
    "#211313; color: #dddddd; border: 1px solid #633333; padding: 6px; }.footer { background-color: #252525; color: "     \
    "#aaaaaa; border: 1px solid #555555; padding: 5px; text-align: center; font-size: 11px; }</style></head>"             \
    "<body bgcolor=\"#080808\" text=\"#eeeeee\" style=\"background-color:#080808;color:#eeeeee\">"                        \
    "<div class=\"header\">N-GAGE ARENA</div><p class=\"section\">&gt; ARENA</p><div class=\"content\">"                  \
    "PhantomLink Arena emulator: nothing here yet.</div><div class=\"footer\">N-GAGE ARENA &#183; PHANTOMLINK</div>"      \
    "</body></html>"

static void http_answer_n(gcs_native *n, conn *c, const char *body, size_t blen, const char *ctype,
                          const char *cookie)
{
    sbuf r;
    memset(&r, 0, sizeof(r));
    if (!body) {
        sb_str(&r, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else {
        sb_fmt(&r, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n", ctype);
        if (!strncmp(ctype, "application/json", 16)) {
            sb_str(&r, "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n");
        }
        if (cookie) {
            sb_fmt(&r, "Set-Cookie: JSESSIONID=%s; Path=/n-gage\r\n", cookie);
        }
        sb_fmt(&r, "Content-Length: %u\r\nConnection: close\r\n\r\n", (unsigned)blen);
        sb_add(&r, body, blen);
    }
    if (!r.oom && r.d) {
        tcp_write(n, c, r.d, r.len);
    }
    free(r.d);
    tcp_close(n, c, GCN_CLOSE_FIN);
}

static void http_answer(gcs_native *n, conn *c, const char *body, const char *ctype, const char *cookie)
{
    http_answer_n(n, c, body, body ? strlen(body) : 0, ctype, cookie);
}

/* Habbo Console (port 8080): the request goes to gcs_habbo */
static void habbo_answer(gcs_native *n, conn *c, const char *path, const char *host, const char *sid,
                         const char *body, size_t blen)
{
    gcs_habbo_reply hr;
    sbuf r;
    memset(&r, 0, sizeof(r));
    if (gcs_habbo_http(n->habbo, c->key, path, host, sid, body, blen, (long)time(NULL), &hr) != 0) {
        sb_str(&r, "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else if (hr.status != 200) {
        sb_str(&r, "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
    } else {
        sb_fmt(&r, "HTTP/1.1 200 OK\r\nContent-Type: %s\r\n", hr.ctype);
        if (hr.cookie[0]) {
            sb_fmt(&r, "Set-Cookie: JSESSIONID=%s; Path=/\r\n", hr.cookie);
        }
        sb_fmt(&r, "Content-Length: %u\r\nConnection: close\r\n\r\n", (unsigned)hr.len);
        if (hr.len) {
            sb_add(&r, (const char *)hr.body, hr.len);
        }
    }
    free(hr.body);
    if (!r.oom && r.d) {
        tcp_write(n, c, r.d, r.len);
    }
    free(r.d);
    tcp_close(n, c, GCN_CLOSE_FIN);
}

/* Returns 1 for a username, 0 when absent, and -1 for an invalid value. */
static int profile_query_user(const char *path, char out[GCSA_MAX_NAME + 1])
{
    const char *p = strchr(path, '?');
    int found = 0;
    if (!p) {
        return 0;
    }
    p++;
    while (*p) {
        const char *end = p + strcspn(p, "&");
        if ((size_t)(end - p) >= 9 && !strncmp(p, "username=", 9)) {
            size_t len = 0;
            if (found) {
                return -1;
            }
            found = 1;
            p += 9;
            while (p < end) {
                unsigned char ch = (unsigned char)*p++;
                if (ch == '%') {
                    int a, b;
                    if (end - p < 2) {
                        return -1;
                    }
                    a = (*p >= '0' && *p <= '9') ? *p - '0' : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10
                                                          : (*p >= 'A' && *p <= 'F')   ? *p - 'A' + 10
                                                                                       : -1;
                    p++;
                    b = (*p >= '0' && *p <= '9') ? *p - '0' : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10
                                                          : (*p >= 'A' && *p <= 'F')   ? *p - 'A' + 10
                                                                                       : -1;
                    p++;
                    if (a < 0 || b < 0) {
                        return -1;
                    }
                    ch = (unsigned char)((a << 4) | b);
                } else if (ch == '+') {
                    ch = ' ';
                }
                if (ch < 0x20 || ch == 0x7f || len >= GCSA_MAX_NAME) {
                    return -1;
                }
                out[len++] = (char)ch;
            }
            out[len] = 0;
            if (!len) {
                return -1;
            }
        }
        p = *end ? end + 1 : end;
    }
    return found;
}

static void profile_line(sbuf *b, const char *label, const char *value)
{
    if (!value[0]) {
        return;
    }
    sb_str(b, "<p><b>");
    sb_str(b, label);
    sb_str(b, ":</b> ");
    sb_xml(b, value);
    sb_str(b, "</p>");
}

static void profile_answer(gcs_native *n, conn *c, const char *path, const char *viewer)
{
    static const char *const labels[] = { "Favorite game", "Favorite game types", "Favorite music", "Favorite food",
                                          "Hobbies", "Zodiac", "Quote" };
    char requested[GCSA_MAX_NAME + 1], canon[GCSA_MAX_NAME + 1];
    int query = profile_query_user(path, requested), i;
    sbuf b;
    if (query == 0) {
        copy_str(requested, viewer, sizeof(requested));
    }
    if (query < 0 || !gcs_accounts_exists(n->acc, requested, canon)) {
        LOG_W("http: profile requested with invalid or unknown username");
        http_answer(n, c, NULL, NULL, NULL);
        return;
    }
    memset(&b, 0, sizeof(b));
    sb_str(&b, "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
               "<!DOCTYPE html PUBLIC \"-//WAPFORUM//DTD XHTML Mobile 1.0//EN\" "
               "\"http://www.wapforum.org/DTD/xhtml-mobile10.dtd\">"
               "<html xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>Profile</title>"
               "<style type=\"text/css\">body { background-color: #080808; color: #eeeeee; font-family: monospace; "
               "font-size: 14px; margin: 4px; }.header { background-color: #292929; color: #ffffff; border: 2px solid "
               "#777777; padding: 5px; font-size: 18px; font-weight: bold; }.section { background-color: #a60000; "
               "color: #ffffff; border: 1px solid #660000; padding: 4px; font-weight: bold; }.content { background-color: "
               "#211313; color: #dddddd; border: 1px solid #633333; padding: 6px; }.footer { background-color: #252525; "
               "color: #aaaaaa; border: 1px solid #555555; padding: 5px; text-align: center; font-size: 11px; }</style>"
               "</head><body bgcolor=\"#080808\" text=\"#eeeeee\" style=\"background-color:#080808;color:#eeeeee\">"
               "<div class=\"header\">N-GAGE ARENA</div><p class=\"section\">&gt; PROFILE</p><div class=\"content\">");
    profile_line(&b, "Username", canon);
    if (!strcmp(boolstr(pf(n, canon, 3)), "true")) {
        profile_line(&b, "First name", pf(n, canon, 0));
    }
    if (!strcmp(boolstr(pf(n, canon, 4)), "true")) {
        profile_line(&b, "Last name", pf(n, canon, 1));
    }
    for (i = 0; i < 7; i++) {
        profile_line(&b, labels[i], pf(n, canon, 15 + i));
    }
    sb_str(&b, "</div><div class=\"footer\">N-GAGE ARENA &#183; PHANTOMLINK</div></body></html>");
    if (b.oom) {
        LOG_W("http: out of memory rendering profile");
    }
    http_answer(n, c, b.oom ? NULL : b.d, "application/xhtml+xml; charset=utf-8", NULL);
    free(b.d);
}

/* ---- device pages from www_root ---- */

#define WWW_MAX_FILE 65536

/* a path that stays inside the folder: /, letters, digits, '-', '_', '.'
 * and no ".." */
static int www_path_ok(const char *path)
{
    const char *p;
    if (path[0] != '/' || strstr(path, "..") || strstr(path, "//")) {
        return 0;
    }
    for (p = path; *p; p++) {
        if (!((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '/' ||
              *p == '-' || *p == '_' || *p == '.')) {
            return 0;
        }
    }
    return p[-1] != '/';
}

static const char *www_type(const char *path)
{
    size_t l = strlen(path);
#define ENDS(x) (l >= sizeof(x) - 1 && !strcmp(path + l - (sizeof(x) - 1), x))
    if (ENDS("_x.jsp") || ENDS(".xml")) {
        return "text/xml; charset=utf-8";
    }
    if (ENDS(".jsp") || ENDS(".html") || ENDS(".htm") || ENDS(".xhtml") || !strchr(strrchr(path, '/'), '.')) {
        return "application/xhtml+xml; charset=utf-8";
    }
    if (ENDS(".gif")) {
        return "image/gif";
    }
    if (ENDS(".png")) {
        return "image/png";
    }
    if (ENDS(".jpg") || ENDS(".jpeg")) {
        return "image/jpeg";
    }
    if (ENDS(".css")) {
        return "text/css";
    }
    if (ENDS(".txt")) {
        return "text/plain; charset=utf-8";
    }
#undef ENDS
    return "application/octet-stream";
}

/* reads dir[/sub]path; malloc'ed, NULL when missing or too large */
static char *www_read(gcs_native *n, const char *dir, const char *sub, const char *path, size_t *len)
{
    char fn[1024];
    FILE *f;
    char *d;
    size_t got;
    if (snprintf(fn, sizeof(fn), "%s%s%s%s", dir, sub[0] ? "/" : "", sub, path) >= (int)sizeof(fn)) {
        return NULL;
    }
    f = fopen(fn, "rb");
    if (!f) {
        return NULL;
    }
    d = (char *)malloc(WWW_MAX_FILE + 1);
    got = d ? fread(d, 1, WWW_MAX_FILE + 1, f) : 0;
    if (d && ferror(f)) { /* a folder, or unreadable */
        fclose(f);
        free(d);
        return NULL;
    }
    fclose(f);
    if (!d || got > WWW_MAX_FILE) {
        LOG_W("http: %s not served (larger than %u bytes, or out of memory)", fn, (unsigned)WWW_MAX_FILE);
        free(d);
        return NULL;
    }
    *len = got;
    return d;
}

/* 1 when answered from www_root */
static int www_answer(gcs_native *n, conn *c, const char *path, const char *user)
{
    char sub[16];
    gc_u32 gc;
    char *d = NULL;
    size_t len = 0;
    if (!n->www[0] || !www_path_ok(path)) {
        return 0;
    }
    gc = gcs_snap_game_class_of(n->snap, user);
    if (gc) {
        snprintf(sub, sizeof(sub), "%u", (unsigned)gc);
        d = www_read(n, n->www, sub, path, &len);
    }
    if (!d) {
        d = www_read(n, n->www, "", path, &len);
    }
    if (!d) {
        LOG_D("http: no file %s%s in %s, placeholder sent", gc ? "(game class folder or) " : "", path, n->www);
        return 0;
    }
    LOG_D("http: %s from %s (game class %u)", path, n->www, (unsigned)gc);
    http_answer_n(n, c, d, len, www_type(path), NULL);
    free(d);
    return 1;
}

/* ---- builds of PhantomOS ---- */

#define UPDATES_PATH  "/nglinux/"
#define UPDATES_INDEX "/nglinux/index.txt"

static void updates_file(gcs_native *n, conn *c, const char *path)
{
    size_t len = 0;
    char *d = www_read(n, n->updates_dir, "", path + sizeof(UPDATES_PATH) - 2, &len);
    LOG_D("http: %s %s %s", path, d ? "from" : "is not in", n->updates_dir);
    http_answer_n(n, c, d, len, www_type(path), NULL);
    free(d);
}

/* 1 when answered, or when it will be */
static int updates_answer(gcs_native *n, conn *c, const char *path)
{
    if (!n->updates_dir[0] || strncmp(path, UPDATES_PATH, sizeof(UPDATES_PATH) - 1) || !www_path_ok(path)) {
        return 0;
    }
    if (!strcmp(path, UPDATES_INDEX)) {
        n->updates.look(n->updates_ctx);
        if (n->updates.busy(n->updates_ctx)) {
            c->kind = K_UPDATE;
            c->opened = n->now;
            return 1;
        }
    }
    updates_file(n, c, path);
    return 1;
}

static void updates_poll(gcs_native *n)
{
    int i;
    for (i = 0; i < GCSN_MAX_CONNS; i++) {
        conn *c = &n->conns[i];
        if (c->used && c->kind == K_UPDATE &&
            (!n->updates.busy(n->updates_ctx) || (gc_u32)(n->now - c->opened) >= GCSN_UPDATES_MS)) {
            updates_file(n, c, UPDATES_INDEX);
        }
    }
}

void gcs_native_set_updates(gcs_native *n, const char *dir, const gcs_native_updates *hooks, void *ctx)
{
    copy_str(n->updates_dir, dir, sizeof(n->updates_dir));
    n->updates = *hooks;
    n->updates_ctx = ctx;
}

void gcs_native_set_www_root(gcs_native *n, const char *dir)
{
    size_t l;
    copy_str(n->www, dir ? dir : "", sizeof(n->www));
    l = strlen(n->www);
    while (l > 1 && (n->www[l - 1] == '/' || n->www[l - 1] == '\\')) {
        n->www[--l] = 0;
    }
    if (n->www[0]) {
        struct stat st;
        if (stat(n->www, &st) != 0 || !S_ISDIR(st.st_mode)) {
            LOG_W("http: www_root %s is not a readable folder: built-in placeholders only", n->www);
        } else {
            LOG_I("http: device pages from %s", n->www);
        }
    }
}

void gcs_native_set_pk_web_root(gcs_native *n, const char *dir)
{
    struct stat st;
    copy_str(n->pk_web, dir ? dir : "", sizeof(n->pk_web));
    if (n->pk_web[0]) {
        if (stat(n->pk_web, &st) != 0 || !S_ISDIR(st.st_mode)) {
            LOG_W("http: Pocket Kingdom website directory %s is not readable", n->pk_web);
        }
        pk_web_refresh(n);
    }
}

void gcs_native_set_pk_area_lookup(gcs_native *n, const char *(*lookup)(void *ctx, int area), void *ctx)
{
    n->pk_area_lookup = lookup;
    n->pk_area_ctx = ctx;
    pk_web_refresh(n);
}

static void pk_json_string(sbuf *b, const char *s, int lower_ascii)
{
    const unsigned char *p = (const unsigned char *)s;
    sb_str(b, "\"");
    while (*p) {
        unsigned c = *p++;
        if (lower_ascii && c >= 'A' && c <= 'Z') {
            c += 'a' - 'A';
        }
        if (c == '"' || c == '\\') {
            sb_fmt(b, "\\%c", c);
        } else if (c < 0x20 || c >= 0x7f) {
            sb_fmt(b, "\\u%04x", c);
        } else {
            char ch = (char)c;
            sb_add(b, &ch, 1);
        }
    }
    sb_str(b, "\"");
}

static void pk_json_quote(sbuf *b, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    size_t left = strlen(s);
    sb_str(b, "\"");
    while (left) {
        unsigned c = *p;
        size_t n = 0;
        if (c >= 0xc2 && c <= 0xdf && left >= 2 && p[1] >= 0x80 && p[1] <= 0xbf) {
            n = 2;
        } else if (c >= 0xe0 && c <= 0xef && left >= 3 && p[1] >= 0x80 && p[1] <= 0xbf &&
                   p[2] >= 0x80 && p[2] <= 0xbf && !(c == 0xe0 && p[1] < 0xa0) &&
                   !(c == 0xed && p[1] >= 0xa0)) {
            n = 3;
        } else if (c >= 0xf0 && c <= 0xf4 && left >= 4 && p[1] >= 0x80 && p[1] <= 0xbf &&
                   p[2] >= 0x80 && p[2] <= 0xbf && p[3] >= 0x80 && p[3] <= 0xbf &&
                   !(c == 0xf0 && p[1] < 0x90) && !(c == 0xf4 && p[1] >= 0x90)) {
            n = 4;
        }
        if (n) {
            sb_add(b, (const char *)p, n);
        } else {
            n = 1;
            if (c == '\"' || c == '\\') {
                sb_fmt(b, "\\%c", c);
            } else if (c < 0x20 || c >= 0x7f) {
                sb_fmt(b, "\\u%04x", c);
            } else {
                sb_add(b, (const char *)p, 1);
            }
        }
        p += n;
        left -= n;
    }
    sb_str(b, "\"");
}

static int pk_timestamp(long seconds, char *out, size_t cap)
{
    time_t t = (time_t)seconds;
    struct tm *tm = gmtime(&t);
    return tm && strftime(out, cap, "%Y-%m-%dT%H:%M:%SZ", tm) != 0;
}

/* Only players whose Arena account exists are published; with no accounts
 * loaded (e.g. unreadable file) nothing is hidden. Game records are kept. */
static int pk_listed(gcs_native *n, const char *name)
{
    return gcs_accounts_count(n->acc) == 0 || gcs_accounts_exists(n->acc, name, NULL);
}

typedef struct
{
    const char *name;
    gc_u32 vp, loot;
    uint64_t score; /* shown: peak VP for owners, peak loot for looters */
    uint64_t key;   /* score, then the other value as tie-breaker */
} pk_rank_entry;

static int pk_rank_compare(const void *a, const void *b)
{
    const pk_rank_entry *x = (const pk_rank_entry *)a, *y = (const pk_rank_entry *)b;
    if (x->key != y->key) {
        return x->key > y->key ? -1 : 1;
    }
    return strcmp(x->name, y->name);
}

static int pk_rank_board(gcs_native *n, sbuf *b, int board, int month)
{
    int i, used = 0, rank = 0, count = gcs_pk_profile_count(n->pk);
    pk_rank_entry *entries = count ? (pk_rank_entry *)malloc((size_t)count * sizeof(*entries)) : NULL;
    if (count && !entries) {
        return -1;
    }
    for (i = 0; i < count; i++) {
        gcs_pk_profile p;
        if (gcs_pk_profile_get(n->pk, i, &p) != 0) {
            free(entries);
            return -1;
        }
        if (!pk_listed(n, p.name) || !p.has_stats || (board == 1 && (p.ranking_month != month || !p.has_monthly_loot))) {
            continue;
        }
        entries[used].name = p.name;
        entries[used].vp = board == 1 ? p.monthly_vp : p.peak_vp;
        entries[used].loot = board == 1 ? p.monthly_loot : p.peak_loot;
        entries[used].score = board == 2 ? entries[used].loot : entries[used].vp;
        entries[used].key = board == 2 ? ((uint64_t)entries[used].loot << 32) | entries[used].vp
                                       : ((uint64_t)entries[used].vp << 32) | entries[used].loot;
        used++;
    }
    if (used > 1) {
        qsort(entries, (size_t)used, sizeof(*entries), pk_rank_compare);
    }
    sb_str(b, "[");
    for (i = 0; i < used; i++) {
        if (i) {
            sb_str(b, ",");
        }
        if (!i || entries[i].key != entries[i - 1].key) {
            rank = i + 1;
        }
        sb_str(b, "{\"playerId\":");
        pk_json_string(b, entries[i].name, 1);
        sb_fmt(b, ",\"rank\":%d,\"value\":%llu}", rank, (unsigned long long)entries[i].score);
        if (b->oom || b->len > 60000) {
            break;
        }
    }
    free(entries);
    sb_str(b, "]");
    return b->oom || b->len > 60000 ? -1 : 0;
}

static int pk_json(gcs_native *n, sbuf *b)
{
    static const char *const results[] = { "", "Sold", "No sale", "Won", "Refunded" };
    char stamp[32];
    int i, j, listed, year, month, count = gcs_pk_profile_count(n->pk);
    int online_count = gcs_pk_online_count(n->pk);
    if (!pk_timestamp((long)time(NULL), stamp, sizeof(stamp)) ||
        sscanf(stamp, "%4d-%2d", &year, &month) != 2) {
        return -1;
    }
    sb_fmt(b, "{\"version\":1,\"description\":\"Live Pocket Kingdom data.\","
              "\"updatedAt\":\"%s\",\"auctionHistoryPartial\":true,"
              "\"leaderboards\":{\"allTimeOwners\":{\"period\":\"All time\","
              "\"method\":\"Approximation: peak VP, ties by peak loot\",\"entries\":",
           stamp);
    if (pk_rank_board(n, b, 0, year * 100 + month) != 0) {
        return -1;
    }
    sb_fmt(b, "},\"monthlyOwners\":{\"period\":\"%.7s\","
              "\"method\":\"Approximation: peak VP this UTC month, ties by peak loot\",\"entries\":",
           stamp);
    if (pk_rank_board(n, b, 1, year * 100 + month) != 0) {
        return -1;
    }
    sb_str(b, "},\"allTimeLooters\":{\"period\":\"All time\","
              "\"method\":\"Approximation: peak loot balance, ties by peak VP; not lifetime loot earned\",\"entries\":");
    if (pk_rank_board(n, b, 2, year * 100 + month) != 0) {
        return -1;
    }
    sb_str(b, "}},\"players\":[");
    for (i = 0, listed = 0; i < count; i++) {
        gcs_pk_profile p;
        if (gcs_pk_profile_get(n->pk, i, &p) != 0) {
            return -1;
        }
        if (!pk_listed(n, p.name)) {
            continue;
        }
        if (listed++) {
            sb_str(b, ",");
        }
        sb_str(b, "{\"id\":");
        pk_json_string(b, p.name, 1);
        sb_str(b, ",\"name\":");
        pk_json_string(b, p.name, 0);
        sb_str(b, ",\"topUnit\":");
        if (p.top_unit && p.top_unit[0]) {
            pk_json_quote(b, p.top_unit);
        } else {
            sb_str(b, "null");
        }
        sb_str(b, ",\"location\":");
        if (p.location && p.location[0]) {
            pk_json_quote(b, p.location);
        } else {
            sb_str(b, "null");
        }
        sb_str(b, ",\"loot\":");
        if (p.has_stats) {
            sb_fmt(b, "%lu", (unsigned long)p.loot);
        } else {
            sb_str(b, "null");
        }
        sb_str(b, ",\"victoryPoints\":");
        if (p.has_stats) {
            sb_fmt(b, "%lu", (unsigned long)p.vp);
        } else {
            sb_str(b, "null");
        }
        sb_str(b, ",\"labLevel\":");
        if (p.has_stats) {
            /* the game's kingdom level (shown top left, gates Lab upgrades): VP thresholds reached */
            static const unsigned long thresholds[] = { 10, 40, 70, 110, 150, 200, 250, 300, 350, 400 };
            int level = 0, t;
            for (t = 0; t < 10; t++) {
                if (thresholds[t] <= (unsigned long)p.vp) {
                    level++;
                }
            }
            sb_fmt(b, "%d", level);
        } else {
            sb_str(b, "null");
        }
        sb_str(b, ",\"pvpUnitsOwned\":null,\"pvpWins\":null,\"pvpLosses\":null,\"topItems\":");
        if (p.ntop_items > 0) {
            int t;
            sb_str(b, "[");
            for (t = 0; t < p.ntop_items; t++) {
                if (t) {
                    sb_str(b, ",");
                }
                pk_json_quote(b, p.top_items[t]);
            }
            sb_str(b, "]");
        } else {
            sb_str(b, "null");
        }
        sb_str(b, ",\"throneRoom\":null,\"vault\":null,\"quote\":");
        {
            const char *quote = gcs_accounts_get(n->acc, p.name, "quote");
            if (quote[0]) {
                pk_json_quote(b, quote);
            } else {
                sb_str(b, "null");
            }
        }
        sb_str(b, ",\"recentAuctions\":");
        if (!p.nhistory) {
            sb_str(b, "null");
        } else {
            sb_str(b, "[");
            for (j = 0; j < p.nhistory; j++) {
                const gcs_pk_history *h = &p.history[j];
                int k;
                if (h->result < 1 || h->result > 4 || !pk_timestamp(h->collected, stamp, sizeof(stamp))) {
                    return -1;
                }
                if (j) {
                    sb_str(b, ",");
                }
                sb_str(b, "{\"item\":\"Item code ");
                for (k = 0; k < 7; k++) {
                    sb_fmt(b, "%02x", (unsigned)h->item[k]);
                }
                sb_fmt(b, "\",\"date\":\"%s\",\"result\":\"%s\",\"loot\":%lu}", stamp,
                       results[h->result], (unsigned long)h->amount);
            }
            sb_str(b, "]");
        }
        sb_str(b, "}");
        if (b->oom || b->len > 60000) {
            return -1;
        }
    }
    sb_str(b, "],\"onlineUsers\":[");
    for (i = 0, listed = 0; i < online_count; i++) {
        gcs_pk_online_user user;
        const char *area_name;
        if (gcs_pk_online_get(n->pk, i, &user) != 0) {
            return -1;
        }
        if (!pk_listed(n, user.name)) {
            continue;
        }
        if (listed++) {
            sb_str(b, ",");
        }
        sb_str(b, "{\"name\":");
        pk_json_string(b, user.name, 0);
        sb_str(b, ",\"location\":");
        area_name = user.area >= 0 && n->pk_area_lookup ? n->pk_area_lookup(n->pk_area_ctx, user.area) : NULL;
        if (area_name && area_name[0]) {
            pk_json_quote(b, area_name);
        } else if (user.area >= 0) {
            sb_fmt(b, "\"Area %d\"", user.area);
        } else {
            sb_str(b, "null");
        }
        if (user.area >= 0) {
            sb_fmt(b, ",\"areaId\":%d", user.area);
        } else {
            sb_str(b, ",\"areaId\":null");
        }
        sb_str(b, ",\"mode\":");
        if (user.mode) {
            pk_json_quote(b, user.mode);
        } else {
            sb_str(b, "null");
        }
        sb_str(b, "}");
    }
    sb_str(b, "]}");
    return b->oom || b->len > 60000 ? -1 : 0;
}

static int pk_json_write(gcs_native *n, const char *data, size_t len)
{
    char path[512], tmp[520];
    size_t root_len = strlen(n->pk_web);
    int path_len = snprintf(path, sizeof(path), "%s%sdata.json", n->pk_web,
                            root_len && n->pk_web[root_len - 1] != '/' && n->pk_web[root_len - 1] != '\\' ? "/" : "");
    FILE *f;
    int failed;
    if (path_len < 0 || (size_t)path_len >= sizeof(path)) {
        LOG_W("http: Pocket Kingdom JSON output path is too long");
        return -1;
    }
    path_len = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (path_len < 0 || (size_t)path_len >= sizeof(tmp)) {
        LOG_W("http: Pocket Kingdom JSON temporary output path is too long");
        return -1;
    }
    f = fopen(tmp, "wb");
    if (!f) {
        LOG_W("http: unable to open Pocket Kingdom JSON output %s", tmp);
        return -1;
    }
    failed = fwrite(data, 1, len, f) != len;
    if (fclose(f) != 0) {
        failed = 1;
    }
    if (failed) {
        LOG_W("http: unable to write Pocket Kingdom JSON output %s", tmp);
        remove(tmp);
        return -1;
    }
    remove(path);
    if (rename(tmp, path) != 0) {
        LOG_W("http: unable to replace Pocket Kingdom JSON output %s", path);
        remove(tmp);
        return -1;
    }
    return 0;
}

static int pk_web_refresh(gcs_native *n)
{
    sbuf b;
    int result;
    if (!n->pk_web[0]) {
        return 0;
    }
    memset(&b, 0, sizeof(b));
    if (pk_json(n, &b) != 0) {
        LOG_W("http: unable to generate Pocket Kingdom JSON snapshot");
        free(b.d);
        return -1;
    }
    result = pk_json_write(n, b.d, b.len);
    free(b.d);
    return result;
}

static void pk_state_changed(void *ctx)
{
    pk_web_refresh((gcs_native *)ctx);
}

static void pk_web_answer(gcs_native *n, conn *c, const char *path, int is_get)
{
    const char *asset = NULL, *type = NULL;
    char *data;
    size_t len;
    if (!n->pk_web[0] || !is_get) {
        http_answer(n, c, NULL, NULL, NULL);
        return;
    }
    if (!strcmp(path, "/pk/data.json")) {
        sbuf b;
        memset(&b, 0, sizeof(b));
        if (pk_json(n, &b) != 0) {
            static const char error[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            LOG_W("http: unable to generate Pocket Kingdom JSON (allocation, timestamp or size limit)");
            tcp_write(n, c, error, sizeof(error) - 1);
            tcp_close(n, c, GCN_CLOSE_FIN);
        } else if (pk_json_write(n, b.d, b.len) != 0) {
            static const char error[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
            tcp_write(n, c, error, sizeof(error) - 1);
            tcp_close(n, c, GCN_CLOSE_FIN);
        } else {
            http_answer_n(n, c, b.d, b.len, "application/json; charset=utf-8", NULL);
        }
        free(b.d);
        return;
    }
    if (!strcmp(path, "/pk/") || !strcmp(path, "/pk/index.html")) {
        asset = "/index.html";
        type = "text/html; charset=utf-8";
    } else if (!strcmp(path, "/pk/app.js")) {
        asset = "/app.js";
        type = "text/javascript; charset=utf-8";
    } else if (!strcmp(path, "/pk/style.css")) {
        asset = "/style.css";
        type = "text/css; charset=utf-8";
    } else if (!strcmp(path, "/pk/map.json")) {
        asset = "/map.json";
        type = "application/json; charset=utf-8";
    } else if (!strcmp(path, "/pk/kingdom-logo-web.png")) {
        asset = "/kingdom-logo-web.png";
        type = "image/png";
    }
    data = asset ? www_read(n, n->pk_web, "", asset, &len) : NULL;
    if (asset && !data) {
        LOG_W("http: Pocket Kingdom website asset %s is unavailable", asset);
    }
    http_answer_n(n, c, data, data ? len : 0, type, NULL);
    free(data);
}

/* 1 when one complete request was handled */
static int http_input(gcs_native *n, conn *c)
{
    const char *hend = find_n(c->buf, c->len, "\r\n\r\n");
    const char *p, *body;
    size_t hlen, clen = 0, blen;
    char first[512], path[512], cookie[160], host[128], user[MAX_NAME], op[64], sid[100];
    size_t k;

    if (!hend) {
        if (c->len >= GCSN_MAX_REQUEST) {
            tcp_close(n, c, GCN_CLOSE_RESET);
        }
        return 0;
    }
    hlen = (size_t)(hend - c->buf);
    cookie[0] = 0;
    host[0] = 0;
    for (p = c->buf; p < hend;) {
        const char *eol = find_n(p, (size_t)(hend - p) + 2, "\r\n");
        size_t ll = eol ? (size_t)(eol - p) : (size_t)(hend - p);
        if (ieq_prefix(p, "content-length:")) {
            clen = (size_t)strtoul(p + 15, NULL, 10);
        } else if (ieq_prefix(p, "host:")) {
            const char *v = p + 5;
            while (v < p + ll && *v == ' ') {
                v++;
            }
            for (k = 0; v + k < p + ll && k + 1 < sizeof(host); k++) {
                host[k] = v[k];
            }
            host[k] = 0;
        } else if (ieq_prefix(p, "cookie:")) {
            const char *j = find_n(p, ll, "JSESSIONID=");
            if (j) {
                j += 11;
                for (k = 0; j + k < p + ll && j[k] != ';' && j[k] != ' ' && k + 1 < sizeof(cookie); k++) {
                    cookie[k] = j[k];
                }
                cookie[k] = 0;
            }
        }
        p += ll + 2;
    }
    if (clen > GCSN_MAX_REQUEST) {
        tcp_close(n, c, GCN_CLOSE_RESET);
        return 0;
    }
    body = hend + 4;
    if ((size_t)(c->buf + c->len - body) < clen) {
        return 0; /* body incomplete */
    }
    blen = clen;
    n->st.http_requests++;

    k = 0;
    while (k < hlen && k + 1 < sizeof(first) && c->buf[k] != '\r') {
        first[k] = c->buf[k];
        k++;
    }
    first[k] = 0;
    path[0] = 0;
    p = strchr(first, ' ');
    if (p) {
        copy_str(path, p + 1, sizeof(path));
        if (strchr(path, ' ')) {
            *strchr(path, ' ') = 0;
        }
    }
    LOG_I("http: %s", first);

    if (c->port == GCSH_PORT) {
        habbo_answer(n, c, path, host, cookie, body, blen);
        return 1;
    }
    if (strstr(path, "/services/Community")) {
        sbuf b;
        const char *o = find_n(body, blen, "<ns1:");
        k = 0;
        if (o) {
            o += 5;
            while (k + 1 < sizeof(op) && o < body + blen &&
                   ((*o >= 'a' && *o <= 'z') || (*o >= 'A' && *o <= 'Z') || (*o >= '0' && *o <= '9') || *o == '_')) {
                op[k++] = *o++;
            }
        }
        op[k] = 0;
        if (!op[0]) {
            copy_str(op, "unknown", sizeof(op));
        }
        memset(&b, 0, sizeof(b));
        sb_fmt(&b, SOAP_HEAD, op);
        sid[0] = 0;
        if (is_login_op(op)) {
            if (!xml_field(body, blen, "username", user, sizeof(user))) {
                user[0] = 0;
            }
            if (soap_login(n, &b, op, user, sizeof(user), body, blen) >= 0) {
                peer_user_set(n, c->key, user);
                session_new(n, user, sid, sizeof(sid));
            }
        } else {
            int by_session = session_user(n, cookie, user, sizeof(user));
            if (!by_session) {
                copy_str(user, peer_user_get(n, c->key), sizeof(user));
            }
            LOG_I("soap: %s ('%s')", op, user);
            soap_body(n, &b, op, user, by_session, body, blen);
        }
        sb_fmt(&b, "</ns1:%sResponse></soapenv:Body></soapenv:Envelope>", op);
        http_answer(n, c, b.oom ? NULL : b.d, "text/xml; charset=utf-8", sid[0] ? sid : NULL);
        free(b.d);
        return 1;
    }
    {
        char base[512];
        size_t bl;
        copy_str(base, path, sizeof(base));
        base[strcspn(base, ";?")] = 0;
        bl = strlen(base);
        if (!strncmp(base, "/pk/", sizeof("/pk/") - 1)) {
            pk_web_answer(n, c, base, !strncmp(first, "GET ", 4));
            return 1;
        }
        if (!session_user(n, cookie, user, sizeof(user))) {
            copy_str(user, peer_user_get(n, c->key), sizeof(user));
        }
        if (!strcmp(base, "/n-gage/device/global/customize/profile/profile_view.jsp")) {
            profile_answer(n, c, path, user);
            return 1;
        }
        if (www_answer(n, c, base, user) || updates_answer(n, c, base)) {
            return 1;
        }
        {
            gcs_pages pg;
            const char *qs = strchr(path, '?'), *type = NULL;
            size_t plen = 0;
            char *page;
            pg.scores = n->scores;
            pg.tourney = n->tourney;
            pg.accounts = n->acc;
            page = gcs_pages_render(&pg, base, qs ? qs + 1 : NULL, user, (long)time(NULL), &plen, &type);
            if (page) {
                LOG_D("http: %s generated (%u bytes)", base, (unsigned)plen);
                http_answer_n(n, c, page, plen, type, NULL);
                free(page);
                return 1;
            }
        }
        if (bl >= 6 && !strcmp(base + bl - 6, "_x.jsp")) {
            http_answer(n, c, LIST_XML, "text/xml; charset=utf-8", NULL);
        } else if ((bl >= 4 && !strcmp(base + bl - 4, ".jsp")) || strstr(base, "/servlets/")) {
            http_answer(n, c, PAGE_HTML, "application/xhtml+xml; charset=utf-8", NULL);
        } else {
            http_answer(n, c, NULL, NULL, NULL);
        }
    }
    return 1;
}

/* ---- SegaChat (Jabber) ---- */

static void xmpp_send(gcs_native *n, conn *c, const char *s)
{
    LOG_D("xmpp -> %s", s);
    tcp_write(n, c, s, strlen(s));
}

static void attr(const char *tag, size_t len, const char *name, char *out, size_t cap)
{
    size_t nl = strlen(name), i;
    out[0] = 0;
    for (i = 0; i + nl + 2 < len; i++) {
        if ((i == 0 || tag[i - 1] == ' ') && !strncmp(tag + i, name, nl) && tag[i + nl] == '=' &&
            (tag[i + nl + 1] == '\'' || tag[i + nl + 1] == '"')) {
            char q = tag[i + nl + 1];
            size_t k = 0, j = i + nl + 2;
            while (j < len && tag[j] != q && k + 1 < cap) {
                out[k++] = tag[j++];
            }
            out[k] = 0;
            return;
        }
    }
}

/* "reporter@...", "reporter1104@..." (arena.amr JabberReportingName /
 * JabberServicesName add the game class to the node) */
static int jid_service_is(const char *jid, const char *node)
{
    size_t k = strlen(node);
    if (!ieq_prefix(jid, node)) {
        return 0;
    }
    while (jid[k] >= '0' && jid[k] <= '9') {
        k++;
    }
    return jid[k] == '@' || jid[k] == 0;
}

/* Answer to a SegaChat request: id segachat_retrieve_resp, the request's
 * event_type and game_class_id (ArenaFramework checks the class), CSV. */
static void xmpp_retrieve_resp(gcs_native *n, conn *c, const char *from, const char *ev, const char *gcid,
                               const char *csv)
{
    sbuf b;
    char node[48];
    size_t k = 0;
    while (from[k] && from[k] != '@' && from[k] != '/' && k + 1 < sizeof(node)) {
        node[k] = from[k];
        k++;
    }
    node[k] = 0;
    memset(&b, 0, sizeof(b));
    sb_str(&b, "<message from='");
    sb_xml(&b, node[0] ? node : "retrieval");
    sb_str(&b, "@ngage-auth' to='");
    sb_xml(&b, c->xmpp_user);
    sb_str(&b, "@ngage-auth' id='segachat_retrieve_resp' event_type='");
    sb_xml(&b, ev);
    sb_str(&b, "' game_class_id='");
    sb_xml(&b, gcid);
    sb_str(&b, "'><retrieve><response>");
    sb_xml(&b, csv);
    sb_str(&b, "</response></retrieve></message>");
    if (!b.oom && b.d) {
        xmpp_send(n, c, b.d);
    }
    free(b.d);
}

/* ---- SegaChat friends: roster, friend requests, presence, chat ----
 *
 * sc_lib.dll speaks plain Jabber for the Communicate menu and Play Now
 * friends (gcs_roster.h).  Every user is name@ngage-auth; the server
 * rewrites from/to of every routed stanza, so nobody can send as
 * somebody else.  Friendship is mutual. */

#define XMPP_DOMAIN    "ngage-auth"
#define MAX_PRES_INNER 1024 /* children of a kept presence (ext_pres, show, status) */

/* node part of a JID ("bob" of "bob@ngage-auth/N-Gage"), "" for none */
static void jid_node(const char *jid, char *out, size_t cap)
{
    size_t k = 0;
    while (jid[k] && jid[k] != '@' && jid[k] != '/' && k + 1 < cap) {
        out[k] = jid[k];
        k++;
    }
    out[k] = 0;
    if (jid[k] != '@' && jid[k] != 0 && jid[k] != '/') {
        out[0] = 0; /* too long */
    }
}

/* the account a JID names: 1 and its spelling in canon */
static int jid_user(gcs_native *n, const char *jid, char *canon)
{
    char node[MAX_NAME];
    jid_node(jid, node, sizeof(node));
    if (!node[0] || jid_service_is(node, GCSS_REPORTER) || jid_service_is(node, GCSS_RETRIEVAL)) {
        return 0;
    }
    return gcs_accounts_exists(n->acc, node, canon) != 0;
}

/* the logged in SegaChat connection of user (the newest one) */
static conn *xmpp_conn_of(gcs_native *n, const char *user)
{
    int i;
    conn *best = NULL;
    for (i = 0; i < GCSN_MAX_CONNS; i++) {
        conn *o = &n->conns[i];
        if (o->used && o->kind == K_XMPP && o->xmpp_user[0] && o->key != n->dying_key &&
            ieq_prefix(o->xmpp_user, user) && strlen(o->xmpp_user) == strlen(user)) {
            if (!best || o->xmpp_since > best->xmpp_since) {
                best = o;
            }
        }
    }
    return best;
}

static void sb_jid(sbuf *b, const char *user, const char *res)
{
    sb_xml(b, user);
    sb_str(b, "@" XMPP_DOMAIN);
    if (res && res[0]) {
        sb_str(b, "/");
        sb_xml(b, res);
    }
}

/* Copies stanza s (len bytes, start tag taglen bytes after '<') with
 * new from and to attributes; the other attributes and the content stay
 * as they are.  extra goes in front of the closing tag. */
static void restamp(sbuf *b, const char *s, size_t len, size_t taglen, const char *from_user, const char *from_res,
                    const char *to_user, const char *extra)
{
    const char *p = s + 1, *tagend = s + 1 + taglen;
    const char *name = p;
    int self_closing = taglen > 0 && s[taglen] == '/';
    while (p < tagend && *p != ' ' && *p != '/' && *p != '>') {
        p++;
    }
    sb_str(b, "<");
    sb_add(b, name, (size_t)(p - name));
    sb_str(b, " from='");
    sb_jid(b, from_user, from_res);
    sb_str(b, "' to='");
    sb_jid(b, to_user, NULL);
    sb_str(b, "'");
    if (self_closing) {
        tagend--;
    }
    while (p < tagend) {
        const char *an, *eq;
        char q;
        while (p < tagend && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
            p++;
        }
        an = p;
        eq = p;
        while (eq < tagend && *eq != '=' && *eq != ' ') {
            eq++;
        }
        if (eq >= tagend || *eq != '=' || eq + 1 >= tagend || (eq[1] != '\'' && eq[1] != '"')) {
            break;
        }
        q = eq[1];
        p = eq + 2;
        while (p < tagend && *p != q) {
            p++;
        }
        if (p >= tagend) {
            break;
        }
        p++;
        if (!((eq - an == 4 && !strncmp(an, "from", 4)) || (eq - an == 2 && !strncmp(an, "to", 2)))) {
            sb_str(b, " ");
            sb_add(b, an, (size_t)(p - an));
        }
    }
    if (self_closing) {
        if (extra && extra[0]) {
            sb_str(b, ">");
            sb_str(b, extra);
            sb_str(b, "</");
            sb_add(b, name, (size_t)(strcspn(name, " />")));
            sb_str(b, ">");
        } else {
            sb_str(b, "/>");
        }
        return;
    }
    {
        /* content and closing tag: "...</name>" */
        const char *content = s + 1 + taglen + 1;
        const char *close = s + len;
        while (close > content && close[-1] != '<') {
            close--;
        }
        if (close > content) {
            close--; /* at '<' of the closing tag */
        }
        sb_str(b, ">");
        sb_add(b, content, (size_t)(close - content));
        if (extra) {
            sb_str(b, extra);
        }
        sb_add(b, close, (size_t)(s + len - close));
    }
}

static void xmpp_send_sb(gcs_native *n, conn *c, sbuf *b)
{
    if (c && !b->oom && b->d) {
        xmpp_send(n, c, b->d);
    }
    free(b->d);
    memset(b, 0, sizeof(*b));
}

/* roster push to every connection of user */
static void roster_push(gcs_native *n, const char *user, const char *other, const char *sub, int ask)
{
    sbuf b;
    conn *c = xmpp_conn_of(n, user);
    if (!c) {
        return;
    }
    memset(&b, 0, sizeof(b));
    sb_str(&b, "<iq type='set' to='");
    sb_jid(&b, c->xmpp_user, c->xmpp_res);
    sb_fmt(&b, "' id='push%u'><query xmlns='jabber:iq:roster'><item jid='", ++n->push_ctr);
    sb_jid(&b, other, NULL);
    sb_str(&b, "' name='");
    sb_xml(&b, other);
    sb_str(&b, "' subscription='");
    sb_str(&b, sub);
    sb_str(&b, ask ? "' ask='subscribe'/>" : "'/>");
    sb_str(&b, "</query></iq>");
    xmpp_send_sb(n, c, &b);
}

/* a presence of from (inner: its children, or NULL; type: NULL for
 * available) to the connection c */
static void presence_to(gcs_native *n, conn *c, const char *from, const char *from_res, const char *type,
                        const char *inner)
{
    sbuf b;
    if (!c) {
        return;
    }
    memset(&b, 0, sizeof(b));
    sb_str(&b, "<presence from='");
    sb_jid(&b, from, from_res);
    sb_str(&b, "' to='");
    sb_jid(&b, c->xmpp_user, NULL);
    sb_str(&b, "'");
    if (type) {
        sb_str(&b, " type='");
        sb_str(&b, type);
        sb_str(&b, "'");
    }
    if (inner && inner[0]) {
        sb_str(&b, ">");
        sb_str(&b, inner);
        sb_str(&b, "</presence>");
    } else {
        sb_str(&b, "/>");
    }
    xmpp_send_sb(n, c, &b);
}

typedef struct
{
    gcs_native *n;
    conn *c; /* the user whose presence changes */
    const char *type;
    int send_back; /* also send the friend's presence to c */
} pres_walk;

static void pres_friend(void *ctx, const char *friend_name)
{
    pres_walk *w = (pres_walk *)ctx;
    conn *o = xmpp_conn_of(w->n, friend_name);
    if (!o) {
        return;
    }
    presence_to(w->n, o, w->c->xmpp_user, w->c->xmpp_res, w->type, w->type ? NULL : w->c->xmpp_pres);
    if (w->send_back && o->xmpp_online) {
        presence_to(w->n, w->c, o->xmpp_user, o->xmpp_res, NULL, o->xmpp_pres);
    }
}

static void pending_req(void *ctx, const char *other, const char *status)
{
    pres_walk *w = (pres_walk *)ctx;
    char inner[GCSR_MAX_STATUS * 6 + 32];
    sbuf b;
    memset(&b, 0, sizeof(b));
    if (status && status[0]) {
        sb_str(&b, "<status>");
        sb_xml(&b, status);
        sb_str(&b, "</status>");
    }
    copy_str(inner, b.d ? b.d : "", sizeof(inner));
    free(b.d);
    presence_to(w->n, w->c, other, NULL, "subscribe", inner);
}

static void offline_msg(void *ctx, const char *from, long t, const char *stanza)
{
    pres_walk *w = (pres_walk *)ctx;
    (void)from;
    (void)t;
    xmpp_send(w->n, w->c, stanza);
}

/* ---- for the Arena app (docs/ARENA.md, "Arena app") ---- */

#define NS_LOGIN     "phantomlink:login"
#define NS_DIRECTORY "phantomlink:directory"
#define NS_MESSAGE   "phantomlink:message"
#define DIR_PAGE     40  /* users in one answer */
#define APP_MAX_BODY 960 /* bytes of a message, UTF-8 */

static int user_online(gcs_native *n, const char *user)
{
    conn *c = xmpp_conn_of(n, user);
    return c && c->xmpp_online;
}

static void directory_user(sbuf *b, const char *user, int online)
{
    sb_str(b, "<user name='");
    sb_xml(b, user);
    sb_str(b, online ? "' online='1'/>" : "' online='0'/>");
}

/* tells everybody who looks at the directory about user */
static void directory_push(gcs_native *n, const char *user, int online)
{
    int i;
    for (i = 0; i < GCSN_MAX_CONNS; i++) {
        conn *o = &n->conns[i];
        sbuf b;
        if (!o->used || o->kind != K_XMPP || !o->dir_watch || o->key == n->dying_key) {
            continue;
        }
        memset(&b, 0, sizeof(b));
        sb_fmt(&b, "<iq type='set' id='push%u'><query xmlns='" NS_DIRECTORY "'>", ++n->push_ctr);
        directory_user(&b, user, online);
        sb_str(&b, "</query></iq>");
        xmpp_send_sb(n, o, &b);
    }
}

/* the user of c goes offline: tell the friends */
static void xmpp_offline(gcs_native *n, conn *c)
{
    pres_walk w;
    if (!c->xmpp_online || !n->roster) {
        c->xmpp_online = 0;
        return;
    }
    c->xmpp_online = 0;
    memset(&w, 0, sizeof(w));
    w.n = n;
    w.c = c;
    w.type = "unavailable";
    {
        conn *newest = xmpp_conn_of(n, c->xmpp_user);
        if (!newest || newest == c) { /* no newer connection of the same user */
            gcs_roster_friends(n->roster, c->xmpp_user, pres_friend, &w);
            directory_push(n, c->xmpp_user, 0);
        }
    }
    LOG_I("xmpp: '%s' offline", c->xmpp_user);
}

/* children of a presence stanza, kept for later presence answers */
static void keep_presence(conn *c, const char *s, size_t len, size_t taglen)
{
    const char *content = s + 1 + taglen + 1;
    const char *close = s + len;
    size_t l;
    free(c->xmpp_pres);
    c->xmpp_pres = NULL;
    if (taglen && s[taglen] == '/') {
        return;
    }
    while (close > content && close[-1] != '<') {
        close--;
    }
    if (close > content) {
        close--;
    }
    l = (size_t)(close - content);
    if (l == 0 || l > MAX_PRES_INNER) {
        return;
    }
    c->xmpp_pres = (char *)malloc(l + 1);
    if (c->xmpp_pres) {
        memcpy(c->xmpp_pres, content, l);
        c->xmpp_pres[l] = 0;
    }
}

static void xmpp_presence(gcs_native *n, conn *c, const char *s, size_t len, size_t taglen)
{
    char to[96], type[24], target[GCSA_MAX_NAME + 1], status[GCSR_MAX_STATUS + 1];
    const char *me = c->xmpp_user;
    conn *o;
    pres_walk w;
    if (!me[0] || !n->roster) {
        return;
    }
    attr(s + 1, taglen, "to", to, sizeof(to));
    attr(s + 1, taglen, "type", type, sizeof(type));
    xml_unescape(to);
    memset(&w, 0, sizeof(w));
    w.n = n;
    w.c = c;
    if (!to[0] || !strcmp(to, XMPP_DOMAIN)) {
        if (!type[0] || !strcmp(type, "available")) {
            int first = !c->xmpp_online;
            keep_presence(c, s, len, taglen);
            c->xmpp_online = 1;
            w.send_back = first;
            gcs_roster_friends(n->roster, me, pres_friend, &w);
            if (first) {
                LOG_I("xmpp: '%s' online (%d friends)", me, gcs_roster_friends(n->roster, me, NULL, NULL));
                directory_push(n, me, 1);
                gcs_roster_requests(n->roster, me, 1, pending_req, &w);
                gcs_roster_take_messages(n->roster, me, offline_msg, &w);
            }
        } else if (!strcmp(type, "unavailable")) {
            xmpp_offline(n, c);
        }
        return;
    }
    if (!jid_user(n, to, target)) {
        LOG_I("xmpp: '%s' sent presence %s to unknown '%s'", me, type[0] ? type : "available", to);
        if (!strcmp(type, "subscribe")) {
            char node[MAX_NAME];
            jid_node(to, node, sizeof(node));
            presence_to(n, c, node[0] ? node : "unknown", NULL, "unsubscribed", NULL);
        }
        return;
    }
    if (ieq_prefix(target, me) && strlen(target) == strlen(me)) {
        return;
    }
    o = xmpp_conn_of(n, target);
    if (!strcmp(type, "subscribe")) {
        if (gcs_roster_are_friends(n->roster, me, target)) {
            presence_to(n, c, target, NULL, "subscribed", NULL);
            roster_push(n, me, target, "both", 0);
            return;
        }
        if (gcs_roster_has_request(n->roster, target, me, NULL)) {
            /* both asked: friends */
            if (gcs_roster_add_friends(n->roster, me, target) >= 0) {
                LOG_I("xmpp: '%s' and '%s' are friends", me, target);
                roster_push(n, me, target, "both", 0);
                roster_push(n, target, me, "both", 0);
                presence_to(n, c, target, NULL, "subscribed", NULL);
                presence_to(n, o, me, NULL, "subscribed", NULL);
            }
            return;
        }
        if (!xml_field(s, len, "status", status, sizeof(status))) {
            status[0] = 0;
        }
        xml_unescape(status);
        if (gcs_roster_request(n->roster, me, target, status) < 0) {
            presence_to(n, c, target, NULL, "unsubscribed", NULL);
            return;
        }
        LOG_I("xmpp: '%s' asks '%s' to be friends", me, target);
        roster_push(n, me, target, "none", 1);
        if (o) {
            sbuf b;
            memset(&b, 0, sizeof(b));
            restamp(&b, s, len, taglen, me, NULL, target, NULL);
            xmpp_send_sb(n, o, &b);
        }
    } else if (!strcmp(type, "subscribed")) {
        if (!gcs_roster_has_request(n->roster, target, me, NULL)) {
            if (gcs_roster_are_friends(n->roster, me, target)) {
                roster_push(n, me, target, "both", 0);
            }
            return;
        }
        if (gcs_roster_add_friends(n->roster, me, target) < 0) {
            presence_to(n, o, me, NULL, "unsubscribed", NULL);
            return;
        }
        LOG_I("xmpp: '%s' accepted '%s': friends", me, target);
        roster_push(n, me, target, "both", 0);
        roster_push(n, target, me, "both", 0);
        presence_to(n, o, me, NULL, "subscribed", NULL);
        if (o && o->xmpp_online) {
            presence_to(n, c, o->xmpp_user, o->xmpp_res, NULL, o->xmpp_pres);
        }
        if (o && c->xmpp_online) {
            presence_to(n, o, me, c->xmpp_res, NULL, c->xmpp_pres);
        }
    } else if (!strcmp(type, "unsubscribed")) {
        if (gcs_roster_drop_request(n->roster, target, me)) {
            LOG_I("xmpp: '%s' refused '%s'", me, target);
            roster_push(n, target, me, "remove", 0);
            presence_to(n, o, me, NULL, "unsubscribed", NULL);
        } else if (gcs_roster_are_friends(n->roster, me, target)) {
            gcs_roster_remove(n->roster, me, target);
            roster_push(n, me, target, "remove", 0);
            roster_push(n, target, me, "remove", 0);
            presence_to(n, o, me, NULL, "unsubscribed", NULL);
            presence_to(n, o, me, NULL, "unavailable", NULL);
        }
    } else if (!strcmp(type, "unsubscribe")) {
        if (gcs_roster_remove(n->roster, me, target)) {
            LOG_I("xmpp: '%s' removed '%s'", me, target);
            roster_push(n, me, target, "remove", 0);
            roster_push(n, target, me, "remove", 0);
            presence_to(n, o, me, NULL, "unsubscribe", NULL);
            presence_to(n, o, me, NULL, "unavailable", NULL);
            presence_to(n, c, target, NULL, "unavailable", NULL);
        }
    } else if (o) {
        /* directed presence (available, unavailable, probe) */
        if (!strcmp(type, "probe")) {
            if (gcs_roster_are_friends(n->roster, me, target) && o->xmpp_online) {
                presence_to(n, c, o->xmpp_user, o->xmpp_res, NULL, o->xmpp_pres);
            }
        } else {
            sbuf b;
            memset(&b, 0, sizeof(b));
            restamp(&b, s, len, taglen, me, c->xmpp_res, target, NULL);
            xmpp_send_sb(n, o, &b);
        }
    }
}

typedef struct
{
    sbuf *b;
    const char *sub;
    int ask;
} roster_walk;

static void roster_item(void *ctx, const char *other)
{
    roster_walk *w = (roster_walk *)ctx;
    sb_str(w->b, "<item jid='");
    sb_jid(w->b, other, NULL);
    sb_str(w->b, "' name='");
    sb_xml(w->b, other);
    sb_str(w->b, "' subscription='");
    sb_str(w->b, w->sub);
    sb_str(w->b, w->ask ? "' ask='subscribe'/>" : "'/>");
}

static void roster_req_item(void *ctx, const char *other, const char *status)
{
    (void)status;
    roster_item(ctx, other);
}

static void xmpp_roster_get(gcs_native *n, conn *c, const char *idattr)
{
    sbuf b, items;
    roster_walk w;
    memset(&b, 0, sizeof(b));
    memset(&items, 0, sizeof(items));
    if (c->xmpp_user[0] && n->roster) {
        w.b = &items;
        w.sub = "both";
        w.ask = 0;
        gcs_roster_friends(n->roster, c->xmpp_user, roster_item, &w);
        w.sub = "none";
        w.ask = 1;
        gcs_roster_requests(n->roster, c->xmpp_user, 0, roster_req_item, &w);
    }
    if (items.d && !items.oom) {
        sb_fmt(&b, "<iq type='result'%s><query xmlns='jabber:iq:roster'>", idattr);
        sb_str(&b, items.d);
        sb_str(&b, "</query></iq>");
    } else {
        sb_fmt(&b, "<iq type='result'%s><query xmlns='jabber:iq:roster'/></iq>", idattr);
    }
    free(items.d);
    xmpp_send_sb(n, c, &b);
}

/* roster set: <item jid='x' subscription='remove'/> removes a friend;
 * other items only add a name the client keeps by itself */
static void xmpp_roster_set(gcs_native *n, conn *c, const char *s, size_t len, const char *idattr)
{
    const char *it = find_n(s, len, "<item");
    char jid[96], sub[24], target[GCSA_MAX_NAME + 1], out[160];
    snprintf(out, sizeof(out), "<iq type='result'%s/>", idattr);
    if (it && c->xmpp_user[0] && n->roster) {
        const char *gt = (const char *)memchr(it, '>', (size_t)(s + len - it));
        size_t tl = gt ? (size_t)(gt - it - 1) : 0;
        attr(it + 1, tl, "jid", jid, sizeof(jid));
        attr(it + 1, tl, "subscription", sub, sizeof(sub));
        xml_unescape(jid);
        if (jid_user(n, jid, target)) {
            if (!strcmp(sub, "remove")) {
                conn *o = xmpp_conn_of(n, target);
                int was_friend = gcs_roster_are_friends(n->roster, c->xmpp_user, target);
                if (gcs_roster_remove(n->roster, c->xmpp_user, target)) {
                    LOG_I("xmpp: '%s' removed '%s' from the friends", c->xmpp_user, target);
                    roster_push(n, target, c->xmpp_user, "remove", 0);
                    if (was_friend) {
                        presence_to(n, o, c->xmpp_user, NULL, "unavailable", NULL);
                        presence_to(n, c, target, NULL, "unavailable", NULL);
                    }
                }
                xmpp_send(n, c, out);
                roster_push(n, c->xmpp_user, target, "remove", 0);
                return;
            }
            xmpp_send(n, c, out);
            if (!gcs_roster_are_friends(n->roster, c->xmpp_user, target)) {
                roster_push(n, c->xmpp_user, target, "none",
                            gcs_roster_has_request(n->roster, c->xmpp_user, target, NULL));
            }
            return;
        }
    }
    xmpp_send(n, c, out);
}

/* Add friend first browses the user (id segachat_browse_jid, to
 * 'x@ngage-auth'): sc_lib takes the name attribute of a <user> child as
 * "exists" (sc_lib 0x356c) and does nothing at all without it, which
 * leaves the menu in "Please wait"; an unknown user gets error 404. */
static void xmpp_browse(gcs_native *n, conn *c, const char *s, size_t taglen, const char *idattr)
{
    char to[96], target[GCSA_MAX_NAME + 1], node[MAX_NAME];
    sbuf b;
    attr(s + 1, taglen, "to", to, sizeof(to));
    xml_unescape(to);
    jid_node(to, node, sizeof(node));
    memset(&b, 0, sizeof(b));
    if (node[0] && jid_user(n, to, target)) {
        sb_str(&b, "<iq type='result' from='");
        sb_jid(&b, target, NULL);
        sb_fmt(&b, "'%s><user xmlns='jabber:iq:browse' jid='", idattr);
        sb_jid(&b, target, NULL);
        sb_str(&b, "' name='");
        sb_xml(&b, target);
        sb_str(&b, "' type='client'/></iq>");
    } else if (node[0]) {
        LOG_I("xmpp: '%s' looked for unknown user '%s'", c->xmpp_user, to);
        sb_str(&b, "<iq type='error' from='");
        sb_xml(&b, to);
        sb_fmt(&b, "'%s><query xmlns='jabber:iq:browse'/><error code='404'>Not Found</error></iq>", idattr);
    } else {
        /* the server itself */
        sb_fmt(&b, "<iq type='result' from='" XMPP_DOMAIN "'%s><service xmlns='jabber:iq:browse' jid='" XMPP_DOMAIN "' name='SegaChat' type='jabber'/></iq>",
               idattr);
    }
    xmpp_send_sb(n, c, &b);
}

/* what became of a message */
#define ROUTE_UNKNOWN   0 /* there is no such user */
#define ROUTE_DELIVERED 1
#define ROUTE_KEPT      2 /* until the user logs in */
#define ROUTE_DROPPED   3

/* a message to another user: delivered now, or kept until he logs in */
static int xmpp_route_message(gcs_native *n, conn *c, const char *s, size_t len, size_t taglen, const char *to)
{
    char target[GCSA_MAX_NAME + 1], type[24], id[64];
    conn *o;
    sbuf b;
    attr(s + 1, taglen, "type", type, sizeof(type));
    attr(s + 1, taglen, "id", id, sizeof(id));
    if (!jid_user(n, to, target)) {
        char node[MAX_NAME];
        jid_node(to, node, sizeof(node));
        LOG_I("xmpp: message from '%s' to unknown '%s'", c->xmpp_user, to);
        if (strcmp(type, "error") && node[0]) {
            memset(&b, 0, sizeof(b));
            sb_str(&b, "<message type='error' from='");
            sb_jid(&b, node, NULL);
            sb_str(&b, "' to='");
            sb_jid(&b, c->xmpp_user, c->xmpp_res);
            sb_str(&b, "'");
            if (id[0]) {
                sb_str(&b, " id='");
                sb_str(&b, id);
                sb_str(&b, "'");
            }
            sb_str(&b, "><error code='404'>Not Found</error></message>");
            xmpp_send_sb(n, c, &b);
        }
        return ROUTE_UNKNOWN;
    }
    n->st.chat_messages++;
    o = xmpp_conn_of(n, target);
    memset(&b, 0, sizeof(b));
    if (o) {
        restamp(&b, s, len, taglen, c->xmpp_user, c->xmpp_res, target, NULL);
        LOG_D("xmpp: message '%s' -> '%s'", c->xmpp_user, target);
        xmpp_send_sb(n, o, &b);
        return ROUTE_DELIVERED;
    }
    if (!strcmp(type, "error") || !strcmp(type, "groupchat") || !strcmp(type, "headline") ||
        !find_n(s, len, "<body")) {
        LOG_D("xmpp: message '%s' -> '%s' dropped (offline, no text)", c->xmpp_user, target);
        return ROUTE_DROPPED;
    }
    {
        char stamp[96];
        time_t t = time(NULL);
        struct tm *tm = gmtime(&t);
        if (tm) {
            snprintf(stamp, sizeof(stamp), "<x xmlns='jabber:x:delay' from='" XMPP_DOMAIN "' stamp='%04d%02d%02dT%02d:%02d:%02d'/>",
                     tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec);
        } else {
            stamp[0] = 0;
        }
        restamp(&b, s, len, taglen, c->xmpp_user, c->xmpp_res, target, stamp);
    }
    if (!b.oom && b.d && gcs_roster_store_message(n->roster, target, c->xmpp_user, (long)time(NULL), b.d) == 0) {
        LOG_I("xmpp: message '%s' -> '%s' kept until '%s' logs in", c->xmpp_user, target, target);
        free(b.d);
        return ROUTE_KEPT;
    }
    free(b.d);
    return ROUTE_DROPPED;
}

#define MAX_REPORT_ITEMS 32

/* Score reports and leaderboard queries (gcs_scores.h).  sc_lib sends
 * them as messages without a type attribute; the kind is in the id. */
static void xmpp_message(gcs_native *n, conn *c, const char *s, size_t len, size_t taglen)
{
    char to[96], id[48], ev[32], gcid[GCSS_MAX_CLASS + 1], snap[MAX_NAME];
    const char *end = s + len;
    attr(s + 1, taglen, "to", to, sizeof(to));
    attr(s + 1, taglen, "id", id, sizeof(id));
    attr(s + 1, taglen, "event_type", ev, sizeof(ev));
    attr(s + 1, taglen, "game_class_id", gcid, sizeof(gcid));
    attr(s + 1, taglen, "snap_name", snap, sizeof(snap));
    xml_unescape(to);
    xml_unescape(ev);
    xml_unescape(gcid);
    xml_unescape(snap);
    if (!strcmp(id, "segachat_send_event") && jid_service_is(to, GCSS_REPORTER)) {
        const char *p = s + taglen + 2;
        char names[MAX_REPORT_ITEMS][GCSS_MAX_STAT + 8], values[MAX_REPORT_ITEMS][32], match[32];
        gcs_scores_item items[MAX_REPORT_ITEMS];
        int nitems = 0, af = 0, best = 0, i;
        if (!c->xmpp_user[0]) {
            LOG_W("xmpp: score report before the login ignored");
            return;
        }
        n->st.score_reports++;
        if (snap[0] && !(ieq_prefix(snap, c->xmpp_user) && strlen(snap) == strlen(c->xmpp_user))) {
            LOG_W("xmpp: '%s' reports scores as '%s'; kept for '%s'", c->xmpp_user, snap, c->xmpp_user);
        }
        attr(s + 1, taglen, "match_id", match, sizeof(match));
        xml_unescape(match);
        LOG_I("xmpp: score report of '%s' (game class %s, %s, match '%s')", c->xmpp_user, gcid, ev, match);
        while (p < end && nitems < MAX_REPORT_ITEMS) {
            const char *it = find_n(p, (size_t)(end - p), "<item");
            const char *gt, *ie;
            if (!it) {
                break;
            }
            gt = (const char *)memchr(it, '>', (size_t)(end - it));
            if (!gt) {
                break;
            }
            ie = find_n(gt, (size_t)(end - gt), "</item>");
            ie = ie ? ie : gt + 1;
            attr(it + 1, (size_t)(gt - it - 1), "name", names[nitems], sizeof(names[0]));
            xml_unescape(names[nitems]);
            if (!xml_field(it, (size_t)(ie - it), "value", values[nitems], sizeof(values[0]))) {
                /* <item name='x' value='y'/> */
                attr(it + 1, (size_t)(gt - it - 1), "value", values[nitems], sizeof(values[0]));
                xml_unescape(values[nitems]);
            }
            items[nitems].name = names[nitems];
            items[nitems].value = values[nitems];
            af |= gcs_scores_is_af(names[nitems]);
            LOG_D("xmpp:   %s = %s", names[nitems], values[nitems]);
            nitems++;
            p = ie + 1;
        }
        if (af) {
            /* ArenaFramework game: every report is answered */
            char csv[256];
            gcs_scores_af_submit(n->scores, gcid, c->xmpp_user, match, items, nitems, (long)time(NULL), csv,
                                 sizeof(csv));
            xmpp_retrieve_resp(n, c, to, ev, gcid, csv);
        } else {
            for (i = 0; i < nitems; i++) {
                if (gcs_scores_submit(n->scores, gcid, c->xmpp_user, names[i], values[i], (long)time(NULL)) > 0) {
                    best++;
                }
            }
            gcs_scores_commit(n->scores);
            LOG_D("xmpp: %d items, %d new best values", nitems, best);
        }
    } else if (!strcmp(id, "segachat_retrieve_req") && jid_service_is(to, GCSS_RETRIEVAL)) {
        char req[2048], csv[GCSS_AF_MAX_CSV + 64];
        int rows;
        if (!c->xmpp_user[0]) {
            LOG_W("xmpp: leaderboard query before the login ignored");
            return;
        }
        n->st.score_queries++;
        if (!xml_field(s, len, "request", req, sizeof(req))) {
            req[0] = 0;
        }
        if (gcs_scores_is_af(req)) {
            rows = gcs_scores_af_query(n->scores, gcid, ev, c->xmpp_user, req, csv, sizeof(csv));
        } else {
            rows = gcs_scores_query(n->scores, gcid, req, csv, sizeof(csv));
        }
        LOG_I("xmpp: leaderboard query of '%s' (game class %s, %s): %d rows", c->xmpp_user, gcid, ev, rows);
        xmpp_retrieve_resp(n, c, to, ev, gcid, csv);
    } else if (c->xmpp_user[0] && to[0]) {
        xmpp_route_message(n, c, s, len, taglen, to);
    } else {
        LOG_D("xmpp: message to '%s' (id '%s') ignored", to, id);
    }
}

/* c belongs to user from now on */
static void xmpp_logged_in(gcs_native *n, conn *c, const char *user, const char *res)
{
    if (c->xmpp_online) {
        xmpp_offline(n, c);
    }
    copy_str(c->xmpp_user, user, sizeof(c->xmpp_user));
    copy_str(c->xmpp_res, res, sizeof(c->xmpp_res));
    c->dir_watch = 0;
    c->xmpp_since = ++n->xmpp_ctr;
    n->st.xmpp_logins++;
    LOG_I("xmpp: login '%s'", c->xmpp_user);
}

/* The login of the Arena app: the rules of the games' Community login
 * (gcs_accounts.h), but the answer says what is wrong, and an account is
 * made only when the user has agreed to that (<create/>), so that a
 * mistyped name does not become one. */
static void app_login(gcs_native *n, conn *c, const char *s, size_t len, const char *idattr)
{
    char user[MAX_NAME], pw[GCSA_MAX_VALUE + 1], imei[64], canon[GCSA_MAX_NAME + 1];
    const char *state;
    time_t t = time(NULL);
    struct tm *tm = gmtime(&t);
    sbuf b;
    int r;
    user[0] = pw[0] = imei[0] = canon[0] = 0;
    xml_field(s, len, "username", user, sizeof(user));
    xml_field(s, len, "password", pw, sizeof(pw));
    xml_field(s, len, "imei", imei, sizeof(imei));
    if (!gcs_accounts_exists(n->acc, user, NULL) && user[0] && !find_n(s, len, "<create/>")) {
        r = GCSA_UNKNOWN_USER;
    } else {
        r = gcs_accounts_login(n->acc, user, pw, imei);
    }
    if (r >= 0 && gcs_accounts_exists(n->acc, user, canon)) {
        peer_user_set(n, c->key, canon);
        xmpp_logged_in(n, c, canon, "Arena");
    }
    state = r == GCSA_OK             ? "ok"
            : r == GCSA_CREATED      ? "created"
            : r == GCSA_UNKNOWN_USER ? "unknown"
            : r == GCSA_OTHER_DEVICE ? "device"
            : r == GCSA_IMEI_TAKEN   ? "owner"
            : r == GCSA_FULL         ? "full"
            : r == GCSA_BAD_NAME     ? "name"
                                     : "password";
    LOG_I("app: login '%s': %s", user, gcs_accounts_result_str(r));
    memset(&b, 0, sizeof(b));
    sb_fmt(&b, "<iq type='result'%s><query xmlns='" NS_LOGIN "' state='%s' name='", idattr, state);
    sb_xml(&b, canon);
    if (tm) { /* for the times of kept messages */
        sb_fmt(&b, "' time='%04d%02d%02dT%02d:%02d:%02d", tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday, tm->tm_hour, tm->tm_min, tm->tm_sec);
    }
    sb_str(&b, "'/></iq>");
    xmpp_send_sb(n, c, &b);
}

/* All accounts, DIR_PAGE at a time in the order they were made: from='N'
 * is the first one wanted, the answer's next='N' the one after its last.
 * Whoever asked is told of changes from then on. */
static void app_directory(gcs_native *n, conn *c, const char *tag, size_t taglen, const char *idattr)
{
    char from[16];
    int i, end, all = gcs_accounts_count(n->acc);
    sbuf b;
    attr(tag, taglen, "from", from, sizeof(from));
    i = atoi(from);
    i = i < 0 || i > all ? all : i;
    end = all - i > DIR_PAGE ? i + DIR_PAGE : all;
    c->dir_watch = 1;
    memset(&b, 0, sizeof(b));
    sb_fmt(&b, "<iq type='result'%s><query xmlns='" NS_DIRECTORY "' total='%d'", idattr, all);
    if (end < all) {
        sb_fmt(&b, " next='%d'", end);
    }
    sb_str(&b, ">");
    for (; i < end; i++) {
        const char *user = gcs_accounts_name_at(n->acc, i);
        directory_user(&b, user, user_online(n, user));
    }
    sb_str(&b, "</query></iq>");
    xmpp_send_sb(n, c, &b);
}

/* A text for another user, which goes on as the message that the games
 * send. The answer says what became of it. */
static void app_message(gcs_native *n, conn *c, const char *s, size_t len, size_t taglen, const char *idattr)
{
    static const char tag[] = "message type='chat'";
    static const char *const states[] = { "unknown", "delivered", "kept", "failed" };
    char to[96 * 6], body[APP_MAX_BODY + 2];
    int r = ROUTE_DROPPED;
    sbuf b;
    attr(s + 1, taglen, "to", to, sizeof(to));
    xml_unescape(to);
    if (xml_field(s, len, "body", body, sizeof(body)) && body[0] && strlen(body) <= APP_MAX_BODY) {
        memset(&b, 0, sizeof(b));
        sb_fmt(&b, "<%s><body>", tag);
        sb_xml(&b, body);
        sb_str(&b, "</body></message>");
        if (!b.oom && b.d) {
            r = jid_user(n, to, NULL) ? xmpp_route_message(n, c, b.d, strlen(b.d), sizeof(tag) - 1, to) : ROUTE_UNKNOWN;
        }
        free(b.d);
    }
    memset(&b, 0, sizeof(b));
    sb_fmt(&b, "<iq type='result'%s><message xmlns='" NS_MESSAGE "' state='%s'/></iq>", idattr, states[r]);
    xmpp_send_sb(n, c, &b);
}

/* The Arena app's requests: 1 if this was one. The first child decides, as
 * the text of a message can have anything in it. */
static int app_iq(gcs_native *n, conn *c, const char *s, size_t len, size_t taglen, const char *type, const char *idattr)
{
    const char *tag = s + taglen + 2, *gt;
    size_t tl;
    char ns[32];
    if (taglen + 2 >= len || *tag != '<' || !(gt = (const char *)memchr(tag, '>', (size_t)(s + len - tag)))) {
        return 0;
    }
    tag++;
    tl = (size_t)(gt - tag);
    attr(tag, tl, "xmlns", ns, sizeof(ns));
    if (!strcmp(ns, NS_LOGIN) && !strcmp(type, "set")) {
        app_login(n, c, s, len, idattr);
    } else if (!strcmp(ns, NS_DIRECTORY) && !strcmp(type, "get") && c->xmpp_user[0]) {
        app_directory(n, c, tag, tl, idattr);
    } else if (!strcmp(ns, NS_MESSAGE) && !strcmp(type, "set") && c->xmpp_user[0]) {
        app_message(n, c, s, len, taglen, idattr);
    } else {
        return 0;
    }
    return 1;
}

static void xmpp_stanza(gcs_native *n, conn *c, const char *s, size_t len, size_t taglen)
{
    char id[64], type[16], idattr[80], user[MAX_NAME], ns[96], out[400];
    if (n->io.log && !find_n(s, len, NS_LOGIN)) { /* that one has the IMEI, too */
        /* the stanza as it came, without the password of an auth request */
        char line[512];
        size_t k = len < sizeof(line) - 1 ? len : sizeof(line) - 1;
        const char *pw;
        memcpy(line, s, k);
        line[k] = 0;
        pw = strstr(line, "<password>");
        if (pw) {
            char *e = strstr((char *)pw, "</password>");
            size_t from = (size_t)(pw - line) + 10;
            if (e) {
                memmove(line + from, e, strlen(e) + 1);
            } else {
                line[from] = 0;
            }
        }
        LOG_D("xmpp <- '%s': %s%s", c->xmpp_user, line, len > k ? "..." : "");
    }
    if (len >= 8 && !strncmp(s, "<message", 8) && (s[8] == ' ' || s[8] == '>')) {
        xmpp_message(n, c, s, len, taglen);
        return;
    }
    if (len >= 9 && !strncmp(s, "<presence", 9) && (s[9] == ' ' || s[9] == '>' || s[9] == '/')) {
        xmpp_presence(n, c, s, len, taglen);
        return;
    }
    if (len < 3 || strncmp(s, "<iq", 3)) {
        return;
    }
    attr(s + 1, taglen, "id", id, sizeof(id));
    attr(s + 1, taglen, "type", type, sizeof(type));
    idattr[0] = 0;
    if (id[0]) {
        snprintf(idattr, sizeof(idattr), " id='%s'", id);
    }
    if (app_iq(n, c, s, len, taglen, type, idattr)) {
        return;
    }
    if (find_n(s, len, "jabber:iq:auth") && !strcmp(type, "get")) {
        snprintf(out, sizeof(out),
                 "<iq type='result'%s><query xmlns='jabber:iq:auth'><username/><password/><resource/></query></iq>",
                 idattr);
        xmpp_send(n, c, out);
    } else if (find_n(s, len, "jabber:iq:auth") && !strcmp(type, "set")) {
        char pw[GCSA_MAX_VALUE + 1], res[sizeof(c->xmpp_res)];
        int r;
        user[0] = pw[0] = 0;
        xml_field(s, len, "username", user, sizeof(user));
        if (!xml_field(s, len, "password", pw, sizeof(pw))) {
            pw[0] = 0;
        }
        /* SegaChat sends the SHA-1 of the Arena password (hex); accept the
         * plain password too.  Games with a Community login (Pocket
         * Kingdom, Rifts) have created the account there; games that log
         * in to SegaChat only (Ashen) create it here, like the Habbo
         * Console: without an IMEI, so without the N-Gage binding. */
        if (!gcs_accounts_exists(n->acc, user, NULL)) {
            r = strlen(pw) == 40 ? gcs_accounts_login_sha1(n->acc, user, pw, NULL) : GCSA_NO_PASSWORD;
            if (r == GCSA_NO_PASSWORD) { /* not 40 hex digits: the plain password */
                r = gcs_accounts_login(n->acc, user, pw, NULL);
            }
            if (r == GCSA_CREATED) {
                LOG_I("xmpp: account '%s' created by its first SegaChat login", user);
                r = GCSA_OK;
            }
        } else if (strlen(pw) == 40 && gcs_accounts_login_sha1(n->acc, user, pw, NULL) >= 0) {
            r = GCSA_OK;
        } else {
            r = gcs_accounts_check(n->acc, user, pw);
        }
        if (r == GCSA_OK) {
            gcs_accounts_exists(n->acc, user, user);
            if (!xml_field(s, len, "resource", res, sizeof(res))) {
                res[0] = 0;
            }
            xml_unescape(res);
            xmpp_logged_in(n, c, user, res);
            snprintf(out, sizeof(out), "<iq type='result'%s/>", idattr);
        } else {
            LOG_W("xmpp: login '%s' refused: %s", user, gcs_accounts_result_str(r));
            snprintf(out, sizeof(out), "<iq type='error'%s><error code='401'>Unauthorized</error></iq>", idattr);
        }
        xmpp_send(n, c, out);
    } else if (find_n(s, len, "jabber:iq:browse") && !strcmp(type, "get")) {
        xmpp_browse(n, c, s, taglen, idattr);
    } else if (find_n(s, len, "jabber:iq:roster") && !strcmp(type, "get")) {
        xmpp_roster_get(n, c, idattr);
    } else if (find_n(s, len, "jabber:iq:roster") && !strcmp(type, "set")) {
        xmpp_roster_set(n, c, s, len, idattr);
    } else if (!strcmp(type, "get") || !strcmp(type, "set")) {
        const char *q = find_n(s, len, "<query xmlns=");
        ns[0] = 0;
        if (q) {
            attr(q + 7, (size_t)(s + len - q - 7), "xmlns", ns, sizeof(ns));
        }
        if (ns[0]) {
            snprintf(out, sizeof(out), "<iq type='result'%s><query xmlns='%s'/></iq>", idattr, ns);
        } else {
            snprintf(out, sizeof(out), "<iq type='result'%s/>", idattr);
        }
        xmpp_send(n, c, out);
    }
}

static void xmpp_input(gcs_native *n, conn *c)
{
    size_t pos = 0;
    if (!c->xmpp_started) {
        const char *st = find_n(c->buf, c->len, "<stream:stream");
        const char *gt;
        if (!st) {
            if (c->len >= GCSN_MAX_REQUEST) {
                tcp_close(n, c, GCN_CLOSE_RESET);
            }
            return;
        }
        gt = (const char *)memchr(st, '>', (size_t)(c->buf + c->len - st));
        if (!gt) {
            return;
        }
        c->xmpp_started = 1;
        xmpp_send(n, c,
                  "<?xml version='1.0'?><stream:stream xmlns:stream='http://etherx.jabber.org/streams' "
                  "xmlns='jabber:client' from='ngage-auth' id='pl0001'>");
        pos = (size_t)(gt + 1 - c->buf);
    }
    for (;;) {
        const char *s, *gt, *end = c->buf + c->len;
        size_t taglen, slen;
        char tag[16], closing[24];
        size_t k = 0;
        while (pos < c->len && (c->buf[pos] == ' ' || c->buf[pos] == '\r' || c->buf[pos] == '\n' || c->buf[pos] == '\t')) {
            pos++;
        }
        s = c->buf + pos;
        if (pos >= c->len || *s != '<') {
            break;
        }
        if (find_n(s, (size_t)(end - s), "</stream:stream>") == s) {
            xmpp_send(n, c, "</stream:stream>");
            pos = c->len;
            tcp_close(n, c, GCN_CLOSE_FIN);
            return;
        }
        gt = (const char *)memchr(s, '>', (size_t)(end - s));
        if (!gt) {
            break;
        }
        while (k + 1 < sizeof(tag) && s + 1 + k < gt && s[1 + k] != ' ' && s[1 + k] != '/' && s[1 + k] != '>') {
            tag[k] = s[1 + k];
            k++;
        }
        tag[k] = 0;
        taglen = (size_t)(gt - s - 1);
        if (gt[-1] == '/') {
            slen = (size_t)(gt + 1 - s);
        } else {
            const char *e;
            snprintf(closing, sizeof(closing), "</%s>", tag);
            e = find_n(gt, (size_t)(end - gt), closing);
            if (!e) {
                break; /* incomplete */
            }
            slen = (size_t)(e + strlen(closing) - s);
        }
        xmpp_stanza(n, c, s, slen, taglen);
        if (!c->used) {
            return;
        }
        pos += slen;
    }
    if (pos) {
        memmove(c->buf, c->buf + pos, c->len - pos);
        c->len -= pos;
    }
    if (c->len >= GCSN_MAX_REQUEST) {
        tcp_close(n, c, GCN_CLOSE_RESET);
    }
}

/* ---- dispatch ---- */

static conn *conn_find(gcs_native *n, void *key, gc_u16 id)
{
    int i;
    for (i = 0; i < GCSN_MAX_CONNS; i++) {
        if (n->conns[i].used && n->conns[i].key == key && n->conns[i].id == id) {
            return &n->conns[i];
        }
    }
    return NULL;
}

/* A connection to the save sync, NULL if there is none to be had. */
static void *sync_open(gcs_native *n, const void *key)
{
    int i, all = 0, own = 0;
    if (!n->sync.open) {
        return NULL;
    }
    for (i = 0; i < GCSN_MAX_CONNS; i++) {
        if (n->conns[i].used && n->conns[i].sync) {
            all++;
            own += n->conns[i].key == key;
        }
    }
    return all < GCSN_SYNC_CONNS && own < GCSN_SYNC_PEER ? n->sync.open(n->sync_ctx) : NULL;
}

static void sync_input(gcs_native *n, conn *c, const gcn_msg *m)
{
    const gc_u8 *answer = NULL;
    size_t len = 0;
    int r = n->sync.input(n->sync_ctx, c->sync, m->data, m->len, &answer, &len);
    if (r > 0) {
        tcp_write(n, c, (const char *)answer, len);
    }
    if (r) {
        n->sync.close(n->sync_ctx, c->sync);
        c->sync = NULL;
        tcp_close(n, c, r > 0 ? GCN_CLOSE_FIN : GCN_CLOSE_RESET);
    }
}

void gcs_native_set_sync(gcs_native *n, const gcs_native_sync *hooks, void *ctx)
{
    n->sync = *hooks;
    n->sync_ctx = ctx;
}

static void tcp_open(gcs_native *n, void *key, const gcn_msg *m)
{
    int i;
    void *sync = NULL;
    conn *c = conn_find(n, key, m->id);
    gcn_msg r;
    if (c) {
        conn_free(n, c); /* the bridge reused the id: the old one is gone */
    }
    for (i = 0; i < GCSN_MAX_CONNS && n->conns[i].used; i++) {
    }
    if (i < GCSN_MAX_CONNS && m->port == GCSN_SYNC_PORT) {
        sync = sync_open(n, key);
    }
    if (i == GCSN_MAX_CONNS || (m->port != 80 && m->port != 5222 && m->port != GCSH_PORT && !sync)) {
        LOG_W("tcp %u.%u.%u.%u:%u refused", m->addr[0], m->addr[1], m->addr[2], m->addr[3], m->port);
        memset(&r, 0, sizeof(r));
        r.type = GCN_MT_TCP_CLOSE;
        r.id = m->id;
        r.how = GCN_CLOSE_RESET;
        send_net(n, key, &r);
        return;
    }
    c = &n->conns[i];
    memset(c, 0, sizeof(*c));
    c->used = 1;
    c->key = key;
    c->id = m->id;
    c->port = m->port;
    c->kind = sync ? K_SYNC : m->port == 5222 ? K_XMPP
                                              : K_HTTP;
    c->sync = sync;
    c->opened = n->now;
    LOG_D("tcp %04x open to port %u", m->id, m->port);
}

static void tcp_data(gcs_native *n, conn *c, const gcn_msg *m)
{
    if (c->kind == K_OTHER || c->kind == K_UPDATE) {
        return;
    }
    if (c->kind == K_SYNC) {
        sync_input(n, c, m);
        return;
    }
    if (!c->buf) {
        c->buf = (char *)malloc(GCSN_MAX_REQUEST + 1);
        if (!c->buf) {
            tcp_close(n, c, GCN_CLOSE_RESET);
            return;
        }
    }
    if (c->len + m->len > GCSN_MAX_REQUEST) {
        LOG_W("tcp %04x: request too large", c->id);
        tcp_close(n, c, GCN_CLOSE_RESET);
        return;
    }
    memcpy(c->buf + c->len, m->data, m->len);
    c->len += m->len;
    c->buf[c->len] = 0;
    if (c->kind == K_HTTP) {
        http_input(n, c);
    } else {
        xmpp_input(n, c);
    }
}

static void udp_in(gcs_native *n, void *key, const gcn_msg *m);

static void part_free(udp_part *p)
{
    free(p->d);
    free(p->map);
    memset(p, 0, sizeof(*p));
}

/* UDP_PART: pieces of one datagram (bridges split what does not fit into
 * one link message); the whole datagram goes on like a UDP message */
static void udp_part_in(gcs_native *n, void *key, const gcn_msg *m)
{
    udp_part *p = NULL, *spare = NULL;
    size_t i;
    int k;
    if (!m->total || m->total > GCN_UDP_MAX || (size_t)m->offset + m->len > m->total) {
        return;
    }
    for (k = 0; k < GCSN_UDP_PARTS; k++) {
        udp_part *x = &n->parts[k];
        if (x->d && (gc_u32)(n->now - x->t) > 10000) {
            part_free(x); /* the rest never came */
        }
        if (x->d && x->key == key && x->id == m->part_id && x->peer_port == m->peer_port && x->port == m->port &&
            !memcmp(x->addr, m->addr, 4)) {
            p = x;
        } else if (!x->d && !spare) {
            spare = x;
        }
    }
    if (p && p->total != m->total) {
        part_free(p);
        spare = p;
        p = NULL;
    }
    if (!p) {
        if (!spare) {
            return;
        }
        p = spare;
        p->d = (gc_u8 *)malloc(m->total);
        p->map = (gc_u8 *)calloc(1, (m->total + 7u) / 8u);
        if (!p->d || !p->map) {
            part_free(p);
            return;
        }
        p->key = key;
        memcpy(p->addr, m->addr, 4);
        p->port = m->port;
        p->peer_port = m->peer_port;
        p->id = m->part_id;
        p->total = m->total;
        p->got = 0;
    }
    p->t = n->now;
    for (i = 0; i < m->len; i++) {
        size_t at = m->offset + i;
        if (!(p->map[at / 8] & (1u << (at % 8)))) {
            p->map[at / 8] |= (gc_u8)(1u << (at % 8));
            p->d[at] = m->data[i];
            p->got++;
        }
    }
    if (p->got == p->total) {
        gcn_msg whole;
        memset(&whole, 0, sizeof(whole));
        whole.type = GCN_MT_UDP;
        memcpy(whole.addr, p->addr, 4);
        whole.port = p->port;
        whole.peer_port = p->peer_port;
        whole.data = p->d;
        whole.len = p->total;
        udp_in(n, key, &whole);
        part_free(p);
    }
}

static void udp_in(gcs_native *n, void *key, const gcn_msg *m)
{
    char hex[3 * 48 + 1];
    size_t i, k = 0;
    n->st.udp_datagrams++;
    if (m->port == GCSX_PORT) {
        gcs_ssx_input(n->ssx, key, m->addr, m->port, m->peer_port, m->data, m->len, n->now);
        return;
    }
    if (m->len >= 20 && m->data[m->len - 4] == 0xBA && m->data[m->len - 3] == 0x47 && m->data[m->len - 2] == 0x66) {
        gcs_snap_input(n->snap, key, m->addr, m->port, m->peer_port, m->data, m->len, n->now);
        return;
    }
    for (i = 0; i < m->len && i < 48; i++) {
        k += (size_t)snprintf(hex + k, sizeof(hex) - k, "%02x ", m->data[i]);
    }
    hex[k] = 0;
    LOG_I("udp to %u.%u.%u.%u:%u from port %u, %u bytes: %s%s", m->addr[0], m->addr[1], m->addr[2], m->addr[3],
          m->port, m->peer_port, (unsigned)m->len, hex, m->len > 48 ? "..." : "");
}

/* ---- SNAP glue ---- */

static void snap_send(void *ctx, void *key, const gc_u8 addr[4], gc_u16 port, gc_u16 peer_port, const gc_u8 *d,
                      size_t len)
{
    gcs_native *n = (gcs_native *)ctx;
    gcn_msg m;
    memset(&m, 0, sizeof(m));
    m.type = GCN_MT_UDP;
    memcpy(m.addr, addr, 4);
    m.port = port;
    m.peer_port = peer_port;
    m.data = d;
    m.len = len;
    send_net(n, key, &m);
}

static void snap_log(void *ctx, int level, const char *line)
{
    gcs_native *n = (gcs_native *)ctx;
    nlog(n, level, "%s", line);
}

/* SNAP login: the account must exist and must have logged in to the
 * Community service through the same peer: the same bridge, or for direct
 * clients the same public address (the SNAP login carries no password the
 * server could check) */
static int snap_auth(void *ctx, void *key, const char *user, char canon[GCSS_MAX_NAME + 1])
{
    gcs_native *n = (gcs_native *)ctx;
    char acc[GCSA_MAX_NAME + 1];
    int i;
    if (!gcs_accounts_exists(n->acc, user, acc)) {
        return 0;
    }
    for (i = 0; i < MAX_PEERS; i++) {
        char seen_canon[GCSA_MAX_NAME + 1];
        if (n->peers[i].stamp && n->peers[i].key == key && n->peers[i].user[0] &&
            gcs_accounts_exists(n->acc, n->peers[i].user, seen_canon) && !strcmp(seen_canon, acc)) {
            copy_str(canon, acc, GCSS_MAX_NAME + 1);
            return 1;
        }
    }
    return 0;
}

/* ---- SSX glue ---- */

static gc_u32 ssx_random(void *ctx)
{
    gcs_native *n = (gcs_native *)ctx;
    gc_u32 x;
    if (n->rnd) {
        return n->rnd(n->rnd_ctx);
    }
    x = n->rng ? n->rng : ((gc_u32)time(NULL) ^ 0x9e3779b9u); /* weak fallback (tests) */
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    n->rng = x;
    return x;
}

static gcs_ssx *ssx_new(gcs_native *n, const char *file)
{
    gcs_ssx_io xio;
    memset(&xio, 0, sizeof(xio));
    xio.send = snap_send; /* plain datagrams, like SNAP */
    xio.log = snap_log;
    xio.random = ssx_random;
    return gcs_ssx_create(&xio, n, n->acc, file);
}

int gcs_native_set_ssx(gcs_native *n, const char *data_file, const char *billing_dll)
{
    gcs_ssx *x = ssx_new(n, data_file);
    if (!x) {
        return -1;
    }
    gcs_ssx_destroy(n->ssx);
    n->ssx = x;
    if (billing_dll && billing_dll[0]) {
        gcs_ssx_set_plugin(x, billing_dll); /* a missing DLL is logged, not fatal */
    }
    return 0;
}

void gcs_native_set_random(gcs_native *n, gcs_random_u32 fn, void *ctx)
{
    if (n) {
        n->rnd = fn;
        n->rnd_ctx = ctx;
    }
}

struct gcs_ssx *gcs_native_ssx(gcs_native *n)
{
    return n ? n->ssx : NULL;
}

void gcs_native_input(gcs_native *n, void *key, const gc_u8 *data, size_t len)
{
    gcn_msg m;
    conn *c;
    if (!gcn_decode(data, len, &m)) {
        LOG_W("malformed tunnel message (type %02x)", len ? data[0] : 0);
        return;
    }
    switch (m.type) {
    case GCN_MT_TCP_OPEN:
        tcp_open(n, key, &m);
        break;
    case GCN_MT_TCP_DATA:
        c = conn_find(n, key, m.id);
        if (c) {
            tcp_data(n, c, &m);
        }
        break;
    case GCN_MT_TCP_CLOSE:
        c = conn_find(n, key, m.id);
        if (!c) {
            break;
        }
        if (m.how == GCN_CLOSE_RESET || c->kind == K_OTHER) {
            conn_free(n, c); /* reset, or we closed already */
        } else {
            c->peer_eof = 1;
            if (c->kind == K_XMPP) {
                tcp_close(n, c, GCN_CLOSE_FIN);
            }
        }
        break;
    case GCN_MT_UDP:
        udp_in(n, key, &m);
        break;
    case GCN_MT_UDP_PART:
        udp_part_in(n, key, &m);
        break;
    default:
        break;
    }
}

void gcs_native_poll(gcs_native *n, gc_u32 now)
{
    int i;
    n->now = now;
    for (i = 0; i < GCSN_MAX_CONNS; i++) {
        if (n->conns[i].used && n->conns[i].sync && (gc_u32)(now - n->conns[i].opened) >= GCSN_SYNC_MS) {
            tcp_close(n, &n->conns[i], GCN_CLOSE_RESET);
        }
    }
    updates_poll(n);
    gcs_snap_poll(n->snap, now);
    gcs_ssx_poll(n->ssx, now);
}

void gcs_native_peer_gone(gcs_native *n, void *key)
{
    int i;
    gcs_snap_peer_gone(n->snap, key);
    gcs_habbo_peer_gone(n->habbo, key);
    gcs_ssx_peer_gone(n->ssx, key);
    for (i = 0; i < GCSN_UDP_PARTS; i++) {
        if (n->parts[i].d && n->parts[i].key == key) {
            part_free(&n->parts[i]);
        }
    }
    n->dying_key = key;
    for (i = 0; i < GCSN_MAX_CONNS; i++) {
        if (n->conns[i].used && n->conns[i].key == key) {
            conn_free(n, &n->conns[i]);
        }
    }
    n->dying_key = NULL;
    for (i = 0; i < MAX_PEERS; i++) {
        if (n->peers[i].key == key) {
            memset(&n->peers[i], 0, sizeof(n->peers[i]));
        }
    }
}

/* every accepted score report also counts for the tournaments */
static void score_listener(void *ctx, const char *game_class, const char *user, const char *stat, long value,
                           int delta, int new_best, long now)
{
    gcs_native *n = (gcs_native *)ctx;
    gcs_tourney_report(n->tourney, game_class, user, stat, value, delta, new_best, now);
}

gcs_native *gcs_native_create(const gcs_native_io *io, void *ctx, const char *accounts_file, const char *rifts_file,
                              const char *habbo_file, const char *scores_file, const char *pk_file)
{
    gcs_native *n = (gcs_native *)calloc(1, sizeof(*n));
    gcs_snap_io sio;
    if (!n) {
        return NULL;
    }
    n->io = *io;
    n->ctx = ctx;
    n->acc = gcs_accounts_create(accounts_file, acc_log, n);
    memset(&sio, 0, sizeof(sio));
    sio.send = snap_send;
    sio.log = snap_log;
    sio.auth = snap_auth;
    n->snap = gcs_snap_create(&sio, n);
    n->rifts = gcs_rifts_create(rifts_file, snap_log, n);
    n->habbo = n->acc ? gcs_habbo_create(n->acc, habbo_file, acc_log, n) : NULL;
    n->scores = gcs_scores_create(scores_file, acc_log, n);
    n->pk = gcs_pk_create(pk_file, snap_log, n);
    n->ptg = gcs_ptg_create(snap_log, n);
    n->roster = gcs_roster_create(NULL, acc_log, n);
    n->tourney = gcs_tourney_create(NULL, NULL, acc_log, n);
    n->ssx = n->acc ? ssx_new(n, NULL) : NULL;
    if (!n->ssx || !n->acc || !n->snap || !n->rifts || !n->habbo || !n->scores || !n->pk || !n->ptg || !n->roster || !n->tourney) {
        gcs_ssx_destroy(n->ssx);
        gcs_tourney_destroy(n->tourney);
        gcs_roster_destroy(n->roster);
        gcs_pk_destroy(n->pk);
        gcs_ptg_destroy(n->ptg);
        gcs_scores_destroy(n->scores);
        gcs_habbo_destroy(n->habbo);
        gcs_accounts_destroy(n->acc);
        gcs_snap_destroy(n->snap);
        gcs_rifts_destroy(n->rifts);
        free(n);
        return NULL;
    }
    gcs_pk_set_changed(n->pk, pk_state_changed, n);
    gcs_snap_add_game(n->snap, gcs_rifts_game(n->rifts));
    gcs_snap_add_game(n->snap, gcs_pk_game(n->pk));
    gcs_snap_add_game(n->snap, gcs_wwp_game());
    gcs_snap_add_game(n->snap, gcs_ptg_game(n->ptg));
    gcs_snap_add_game(n->snap, gcs_ptg1_game(n->ptg));
    gcs_scores_set_listener(n->scores, score_listener, n);
    return n;
}

void gcs_native_destroy(gcs_native *n)
{
    int i;
    if (!n) {
        return;
    }
    for (i = 0; i < GCSN_MAX_CONNS; i++) {
        if (n->conns[i].sync) {
            n->sync.close(n->sync_ctx, n->conns[i].sync);
        }
        free(n->conns[i].buf);
        free(n->conns[i].xmpp_pres);
    }
    gcs_roster_destroy(n->roster);
    gcs_tourney_destroy(n->tourney);
    gcs_snap_destroy(n->snap);
    gcs_rifts_destroy(n->rifts);
    gcs_pk_destroy(n->pk);
    gcs_ptg_destroy(n->ptg);
    gcs_habbo_destroy(n->habbo);
    gcs_scores_destroy(n->scores);
    gcs_ssx_destroy(n->ssx);
    for (i = 0; i < GCSN_UDP_PARTS; i++) {
        part_free(&n->parts[i]);
    }
    gcs_accounts_destroy(n->acc);
    free(n);
}

int gcs_native_set_roster_file(gcs_native *n, const char *file)
{
    gcs_roster *r = gcs_roster_create(file, acc_log, n);
    if (!r) {
        return -1;
    }
    gcs_roster_destroy(n->roster);
    n->roster = r;
    return 0;
}

int gcs_native_set_tournament_files(gcs_native *n, const char *defs_file, const char *data_file)
{
    gcs_tourney *t = gcs_tourney_create(defs_file, data_file, acc_log, n);
    if (!t) {
        return -1;
    }
    gcs_tourney_destroy(n->tourney);
    n->tourney = t;
    return 0;
}

struct gcs_tourney *gcs_native_tourney(gcs_native *n)
{
    return n ? n->tourney : NULL;
}

struct gcs_roster *gcs_native_roster(gcs_native *n)
{
    return n ? n->roster : NULL;
}

struct gcs_scores *gcs_native_scores(gcs_native *n)
{
    return n ? n->scores : NULL;
}

struct gcs_snap *gcs_native_snap(gcs_native *n)
{
    return n ? n->snap : NULL;
}

struct gcs_habbo *gcs_native_habbo(gcs_native *n)
{
    return n ? n->habbo : NULL;
}

struct gcs_pk *gcs_native_pk(gcs_native *n)
{
    return n ? n->pk : NULL;
}

struct gcs_rifts *gcs_native_rifts(gcs_native *n)
{
    return n ? n->rifts : NULL;
}

gcs_accounts *gcs_native_accounts(gcs_native *n)
{
    return n ? n->acc : NULL;
}

void gcs_native_get_stats(const gcs_native *n, gcs_native_stats *st)
{
    int i;
    *st = n->st;
    st->conns = 0;
    for (i = 0; i < GCSN_MAX_CONNS; i++) {
        st->conns += n->conns[i].used;
    }
    st->users = gcs_accounts_count(n->acc);
}
