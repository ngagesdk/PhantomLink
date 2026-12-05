/** @file gcs_snap.c
 *
 *  SNAP game server, see gcs_snap.h.  The message formats come from the
 *  parsers in snapcomm.dll and ArenaFramework.dll (Rifts: Promise of
 *  Power, NAF 2.01.082); docs/ARENA.md lists them.
 *
 *  Copyright (c) 2023-2026, Michael Fitzmayer. All rights reserved.
 *  SPDX-License-Identifier: MIT
 *
 **/

#include "gcs_snap.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HDR       16
#define TRAILER   0xBA476611u
#define MAX_MSG   1023 /* 10 bit length */
#define MAX_DGRAM 896  /* the client's receive buffer */
#define OUTQ      32   /* unacknowledged reliable messages per session */
#define RXWIN     32   /* reliable messages buffered out of order */

#define F_REL   0x8000
#define F_ACK   0x4000
#define F_ONE   0x2000 /* single packet (KK_SINGLE_PACKET_DEF), see below */
#define F_LOBBY 0x1000
#define F_MORE  0x0800
#define F_SET   0x0400

/* KK_PACKETINFO (kkGSApi.h of the Rifts game server) as snapcomm.dll fills
 * it from a message: PacketMode is "single" when F_ONE is set, else a
 * series whose PacketSeq (byte 2) counts down to 0; CommandSeq is byte 2
 * as well. ArenaFramework takes a list (users, rooms, lobbies) as
 * complete at PacketSeq 0. Every message here fits one packet, so all
 * carry F_ONE and byte 2 echoes the request's command sequence. */

typedef struct
{
    gc_u32 seq;
    gc_u32 t;       /* last (re)send */
    gc_u32 t_first; /* first send */
    int tries;
    size_t len;
    gc_u8 d[MAX_MSG];
} outmsg;

/* 1 s, 2 s, 4 s, then every GCSS_RESEND_MAX */
static gc_u32 resend_interval(const outmsg *o)
{
    gc_u32 iv = GCSS_RESEND_MS;
    int i;
    for (i = 1; i < o->tries && iv < GCSS_RESEND_MAX; i++) {
        iv *= 2;
    }
    return iv < GCSS_RESEND_MAX ? iv : GCSS_RESEND_MAX;
}

typedef struct
{
    int used;
    gc_u32 seq;
    size_t len;
    gc_u8 d[MAX_MSG];
} rxmsg;

typedef struct
{
    int used;
    void *key;
    gc_u8 saddr[4];
    gc_u16 sport, cport;
    gc_u32 uid;
    int logged_in;
    char name[GCSS_MAX_NAME + 1];
    gc_u32 game_class;
    gc_u32 lobby, room;
    gc_u32 tx_rel, tx_unrel; /* next sequence numbers */
    gc_u32 rx_next;          /* next reliable sequence expected */
    gc_u16 seq0[16];         /* op << 8 | command sequence of recent reliable messages with sequence 0 */
    int seq0_n;
    int series;        /* after a numbered message with F_MORE: 1 take the rest, -1 a repeat, drop it */
    gc_u32 series_seq; /* its sequence number (acknowledged for the rest) */
    gc_u32 series_t;
    gc_u32 t_last;
    gc_u32 t_new; /* created (or its login refused): dropped soon unless logged in */
    int closed;   /* its chat connection closed at t_closed, nothing heard since */
    gc_u32 t_closed;
    gc_u32 closed_ms; /* the silence after which it is dropped */
    outmsg *outq[OUTQ];
    rxmsg *rx[RXWIN];
} sess;

typedef struct
{
    int used;
    gc_u32 id;
    char name[17];
    gc_u32 max;
    gc_u32 game_class; /* of the game that asked for it first (0: none yet) */
} lobby;

/* a room attribute set with op 8 (ARNA, STAT, NAME, ...) */
typedef struct
{
    gc_u32 name;
    gc_u8 len;
    gc_u8 v[16];
} rattr;

typedef struct
{
    int used;
    gc_u32 id;
    gc_u32 lobby;
    char name[17];
    gc_u32 max;
    gc_u32 status;
    gc_u32 game_class;
    int permanent; /* a game's fixed room: kept when empty */
    gc_u32 owner;  /* user who created it (0: a fixed room) */
    int n_attrs;
    rattr attrs[GCSS_MAX_ATTRS];
} room;

struct gcs_snap
{
    gcs_snap_io io;
    void *ctx;
    sess s[GCSS_MAX_SESSIONS];
    lobby lobbies[GCSS_MAX_LOBBIES];
    room rooms[GCSS_MAX_ROOMS];
    const gcs_snap_game *games[8];
    int n_games;
    gc_u32 next_uid, next_lobby, next_room;
    gc_u32 now;
    gcs_snap_stats st;
};

/* ---- helpers ---- */

static void slog(gcs_snap *s, int level, const char *fmt, ...)
{
    char line[512];
    va_list ap;
    size_t i;
    if (!s->io.log) {
        return;
    }
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    for (i = 0; line[i]; i++) {
        if ((unsigned char)line[i] < 0x20 || line[i] == 0x7f) {
            line[i] = '.';
        }
    }
    s->io.log(s->ctx, level, line);
}

#define LOG_W(...) slog(s, 1, "snap: " __VA_ARGS__)
#define LOG_I(...) slog(s, 2, "snap: " __VA_ARGS__)
#define LOG_D(...) slog(s, 3, "snap: " __VA_ARGS__)

static gc_u32 be32(const gc_u8 *p)
{
    return ((gc_u32)p[0] << 24) | ((gc_u32)p[1] << 16) | ((gc_u32)p[2] << 8) | p[3];
}

static gc_u16 be16(const gc_u8 *p)
{
    return (gc_u16)((p[0] << 8) | p[1]);
}

static void put32(gc_u8 *p, gc_u32 v)
{
    p[0] = (gc_u8)(v >> 24);
    p[1] = (gc_u8)(v >> 16);
    p[2] = (gc_u8)(v >> 8);
    p[3] = (gc_u8)v;
}

static void put16(gc_u8 *p, gc_u16 v)
{
    p[0] = (gc_u8)(v >> 8);
    p[1] = (gc_u8)v;
}

/* name field of 16 bytes (or n) from a C string */
static void put_name(gc_u8 *p, const char *name, size_t n)
{
    size_t k = strlen(name);
    memset(p, 0, n);
    if (k >= n) {
        k = n - 1;
    }
    memcpy(p, name, k);
}

static void get_name(char *out, size_t cap, const gc_u8 *p, size_t n)
{
    size_t k = 0;
    while (k < n && k + 1 < cap && p[k]) {
        out[k] = (char)p[k];
        k++;
    }
    out[k] = 0;
}

static void hex(char *out, size_t cap, const gc_u8 *d, size_t n)
{
    size_t i, k = 0;
    out[0] = 0;
    for (i = 0; i < n && k + 4 < cap; i++) {
        k += (size_t)snprintf(out + k, cap - k, "%02x ", d[i]);
    }
    if (i < n && k + 4 < cap) {
        snprintf(out + k, cap - k, "...");
    }
}

static int ieq(const char *a, const char *b)
{
    for (; *a && *b; a++, b++) {
        int x = (*a >= 'A' && *a <= 'Z') ? *a + 32 : *a;
        int y = (*b >= 'A' && *b <= 'Z') ? *b + 32 : *b;
        if (x != y) {
            return 0;
        }
    }
    return *a == *b;
}

static const gcs_snap_game *game_of(gcs_snap *s, gc_u32 gc)
{
    int i;
    for (i = 0; i < s->n_games; i++) {
        if (s->games[i]->game_class == gc) {
            return s->games[i];
        }
    }
    return NULL;
}

/* ---- sessions ---- */

static sess *sess_find(gcs_snap *s, void *key, gc_u16 cport)
{
    int i;
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        if (s->s[i].used && s->s[i].key == key && s->s[i].cport == cport) {
            return &s->s[i];
        }
    }
    return NULL;
}

static sess *sess_by_uid(gcs_snap *s, gc_u32 uid)
{
    int i;
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        if (s->s[i].used && s->s[i].logged_in && s->s[i].uid == uid) {
            return &s->s[i];
        }
    }
    return NULL;
}

static void sess_clear_queues(sess *c)
{
    int i;
    for (i = 0; i < OUTQ; i++) {
        free(c->outq[i]);
        c->outq[i] = NULL;
    }
    for (i = 0; i < RXWIN; i++) {
        free(c->rx[i]);
        c->rx[i] = NULL;
    }
}

static void room_leave(gcs_snap *s, sess *c);

static void sess_free(gcs_snap *s, sess *c, const char *why)
{
    if (c->logged_in) {
        LOG_I("user %08x '%s' gone (%s)", c->uid, c->name, why);
    }
    room_leave(s, c);
    sess_clear_queues(c);
    memset(c, 0, sizeof(*c));
}

/* ---- output ---- */

static void send_raw(gcs_snap *s, sess *c, const gc_u8 *msg, size_t len)
{
    gc_u8 d[MAX_MSG + 4];
    if (len > MAX_MSG) {
        return;
    }
    memcpy(d, msg, len);
    put32(d + len, TRAILER);
    s->io.send(s->ctx, c->key, c->saddr, c->sport, c->cport, d, len + 4);
}

/* Build and send a message.  flags: F_REL/F_LOBBY/F_SET...; reliable
 * messages are kept until acknowledged. */
static int send_msg(gcs_snap *s, sess *c, gc_u16 flags, gc_u8 cmdseq, gc_u8 op, const gc_u8 *payload, size_t plen)
{
    gc_u8 m[MAX_MSG];
    size_t len = HDR + plen;
    if (len > MAX_MSG || len + 4 > MAX_DGRAM) {
        LOG_W("message op %u too long (%u bytes)", op, (unsigned)len);
        return -1;
    }
    put16(m, (gc_u16)(((flags | F_ONE) & 0xfc00) | len));
    m[2] = cmdseq;
    m[3] = op;
    put32(m + 4, c->uid);
    put32(m + 12, 0);
    if (plen) {
        memcpy(m + HDR, payload, plen);
    }
    if (flags & F_REL) {
        int i;
        outmsg *o;
        for (i = 0; i < OUTQ && c->outq[i]; i++) {
        }
        if (i == OUTQ) {
            LOG_W("user %08x: send queue full, op %u dropped", c->uid, op);
            return -1;
        }
        o = (outmsg *)malloc(sizeof(*o));
        if (!o) {
            return -1;
        }
        put32(m + 8, c->tx_rel);
        o->seq = c->tx_rel++;
        o->t = s->now;
        o->t_first = s->now;
        o->tries = 1;
        o->len = len;
        memcpy(o->d, m, len);
        c->outq[i] = o;
    } else {
        put32(m + 8, c->tx_unrel++);
    }
    {
        char hx[3 * 32 + 4];
        hex(hx, sizeof(hx), m + HDR, plen);
        LOG_D("-> %08x op %u cmd %u flags %04x seq %u len %u%s%s", c->uid, op, cmdseq, flags | F_ONE, be32(m + 8),
              (unsigned)plen, plen ? ": " : "", hx);
    }
    send_raw(s, c, m, len);
    return 0;
}

static void send_ack(gcs_snap *s, sess *c, gc_u32 seq)
{
    gc_u8 m[HDR];
    put16(m, F_ACK | F_ONE | HDR);
    m[2] = 0;
    m[3] = GCSS_OP_ACK;
    put32(m + 4, c->uid);
    put32(m + 8, c->tx_unrel ? c->tx_unrel - 1 : 0);
    put32(m + 12, seq);
    LOG_D("-> %08x ack %u", c->uid, seq);
    send_raw(s, c, m, HDR);
}

/* result for request op: success {op, value, extra...} or failure {op, reason} */
static void result(gcs_snap *s, sess *c, gc_u16 hflags, gc_u8 cmdseq, gc_u8 op, int ok, gc_u32 value)
{
    gc_u8 p[12];
    put32(p, op);
    put32(p + 4, value);
    put32(p + 8, 0);
    send_msg(s, c, (gc_u16)(F_REL | (hflags & F_LOBBY)), cmdseq, ok ? GCSS_OP_OK : GCSS_OP_FAIL, p, ok ? 12 : 8);
}

/* ---- lobbies and rooms ---- */

static lobby *lobby_by_id(gcs_snap *s, gc_u32 id)
{
    int i;
    for (i = 0; i < GCSS_MAX_LOBBIES; i++) {
        if (s->lobbies[i].used && s->lobbies[i].id == id) {
            return &s->lobbies[i];
        }
    }
    return NULL;
}

/* by name, within one game class: several games use the same lobby
 * names (Worms World Party and both Pathway to Glory games have
 * "Freestyle" and "Ranked"); created on first use so that any lobby a
 * game asks for exists.  gc 0: any game. */
static lobby *lobby_by_name(gcs_snap *s, const char *name, gc_u32 gc, int create)
{
    int i, pass;
    for (pass = 0; pass < 2; pass++) {
        for (i = 0; i < GCSS_MAX_LOBBIES; i++) {
            lobby *l = &s->lobbies[i];
            if (!l->used || !ieq(l->name, name)) {
                continue;
            }
            if (pass == 0 ? (!gc || l->game_class == gc) : !l->game_class) {
                return l;
            }
        }
    }
    if (!create || !name[0]) {
        return NULL;
    }
    for (i = 0; i < GCSS_MAX_LOBBIES && s->lobbies[i].used; i++) {
    }
    if (i == GCSS_MAX_LOBBIES) {
        return NULL;
    }
    s->lobbies[i].used = 1;
    s->lobbies[i].id = s->next_lobby++;
    s->lobbies[i].max = 200;
    s->lobbies[i].game_class = gc;
    snprintf(s->lobbies[i].name, sizeof(s->lobbies[i].name), "%s", name);
    LOG_I("lobby %08x '%s' created (game class %u)", s->lobbies[i].id, s->lobbies[i].name, gc);
    return &s->lobbies[i];
}

static int lobby_members(gcs_snap *s, gc_u32 id)
{
    int i, n = 0;
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        n += s->s[i].used && s->s[i].logged_in && s->s[i].lobby == id;
    }
    return n;
}

static room *room_by_id(gcs_snap *s, gc_u32 id)
{
    int i;
    for (i = 0; i < GCSS_MAX_ROOMS; i++) {
        if (s->rooms[i].used && s->rooms[i].id == id) {
            return &s->rooms[i];
        }
    }
    return NULL;
}

#define FOURCC(a, b, c, d) (((gc_u32)(a) << 24) | ((gc_u32)(b) << 16) | ((gc_u32)(c) << 8) | (gc_u32)(d))
#define A_STAT             FOURCC('S', 'T', 'A', 'T')
#define A_MAXI             FOURCC('M', 'A', 'X', 'I')
#define A_USER             FOURCC('U', 'S', 'E', 'R')
#define A_LOID             FOURCC('L', 'O', 'I', 'D')
#define A_NAME             FOURCC('N', 'A', 'M', 'E')
#define A_HOST             FOURCC('H', 'O', 'S', 'T')

static rattr *room_attr(room *r, gc_u32 name, int create)
{
    int i;
    for (i = 0; i < r->n_attrs; i++) {
        if (r->attrs[i].name == name) {
            return &r->attrs[i];
        }
    }
    if (!create || r->n_attrs >= GCSS_MAX_ATTRS) {
        return NULL;
    }
    memset(&r->attrs[r->n_attrs], 0, sizeof(rattr));
    r->attrs[r->n_attrs].name = name;
    return &r->attrs[r->n_attrs++];
}

/* numeric value of a room attribute (0 when not set) */
static gc_u32 room_attr_u32(room *r, gc_u32 name)
{
    rattr *a = room_attr(r, name, 0);
    return (a && a->len >= 4) ? be32(a->v) : 0;
}

static int room_members(gcs_snap *s, gc_u32 id)
{
    int i, n = 0;
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        n += s->s[i].used && s->s[i].logged_in && s->s[i].room == id;
    }
    return n;
}

/* 36 byte room entry (ops 4, 11, 72 by room attributes): name[16], users, lobby, status,
 * max users, id.  ArenaFramework (2.01.047, parser 0x3954) keeps users,
 * status, max and id (CArenaRoom +8, +0x10, +0xc, +4: IsFull, ordinal 109,
 * is users >= max) and ignores the word at 20. */
static void room_entry(gcs_snap *s, gc_u8 *p, const room *r)
{
    put_name(p, r->name, 16);
    put32(p + 16, (gc_u32)room_members(s, r->id));
    put32(p + 20, r->lobby);
    put32(p + 24, r->status);
    put32(p + 28, r->max);
    put32(p + 32, r->id);
}

/* 40 byte room entry (op 73, rooms of every lobby): the lobby first */
static void room_entry40(gcs_snap *s, gc_u8 *p, const room *r)
{
    put_name(p, r->name, 16);
    put32(p + 16, r->lobby);
    put32(p + 20, (gc_u32)room_members(s, r->id));
    put32(p + 24, 0);
    put32(p + 28, r->status);
    put32(p + 32, r->max);
    put32(p + 36, r->id);
}

/* KK_JOINUSER: name[16], user id, property size (0) */
static void user_entry(gc_u8 *p, const sess *c)
{
    put_name(p, c->name, 16);
    put32(p + 16, c->uid);
    put32(p + 20, 0);
}

static void room_leave(gcs_snap *s, sess *c)
{
    room *r;
    int i;
    gc_u8 p[4];
    if (!c->room) {
        return;
    }
    r = room_by_id(s, c->room);
    if (r) {
        const gcs_snap_game *g = game_of(s, r->game_class);
        if (g && g->left) {
            g->left(g->ctx, s, c->uid);
        }
    }
    put32(p, c->uid);
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        sess *o = &s->s[i];
        if (o != c && o->used && o->logged_in && o->room == c->room) {
            send_msg(s, o, F_REL, 0, GCSS_OP_LEAVE, p, 4); /* user left the room */
        }
    }
    LOG_I("user %08x '%s' left room %08x", c->uid, c->name, c->room);
    c->room = 0;
    if (r && !r->permanent && room_members(s, r->id) == 0) {
        LOG_I("room %08x '%s' closed", r->id, r->name);
        memset(r, 0, sizeof(*r));
    }
}

static void room_enter(gcs_snap *s, sess *c, room *r)
{
    gc_u8 p[24];
    int i;
    const gcs_snap_game *g;
    if (c->room == r->id) {
        return;
    }
    room_leave(s, c);
    c->room = r->id;
    LOG_I("user %08x '%s' entered room %08x '%s'", c->uid, c->name, r->id, r->name);
    user_entry(p, c);
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        sess *o = &s->s[i];
        if (o != c && o->used && o->logged_in && o->room == r->id) {
            send_msg(s, o, F_REL, 0, GCSS_OP_JOIN, p, 24); /* user entered the room */
        }
    }
    g = game_of(s, r->game_class);
    if (g && g->joined) {
        g->joined(g->ctx, s, c->uid, c->name);
    }
}

/* ---- request handlers ---- */

static void h_login(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    char user[41], canon[GCSS_MAX_NAME + 1], extra[61];
    gc_u8 r[12];
    gc_u32 gc = 0;
    if (n < 40) {
        LOG_W("login too short (%u bytes)", (unsigned)n);
        return;
    }
    get_name(user, sizeof(user), p, 40);
    get_name(extra, sizeof(extra), p + 40, n >= 100 ? 60 : n - 40);
    if (n >= 104) {
        size_t off;
        gc = be32(p + 100); /* game class (the "GCID" ArenaFramework logs) */
        /* not verified on hardware: look for a known game class in the rest
         * of the login, too */
        for (off = 100; !game_of(s, gc) && off + 4 <= n; off += 4) {
            if (game_of(s, be32(p + off))) {
                gc = be32(p + off);
                LOG_I("game class %u found at offset %u of the login", gc, (unsigned)off);
            }
        }
    }
    if (!s->io.auth || !s->io.auth(s->ctx, c->key, user, canon)) {
        gc_u8 f[8];
        LOG_W("login '%s' refused (no Arena login with this name on this N-Gage)", user);
        put32(f, 1);
        put32(f + 4, 1);
        if (c->logged_in) {
            /* a refused login ends the earlier one, too: no half session */
            room_leave(s, c);
            c->logged_in = 0;
            c->name[0] = 0;
        }
        c->uid = 0;
        c->t_new = s->now;
        send_msg(s, c, 0, h[2], GCSS_OP_FAIL, f, 8);
        return;
    } else {
        int i;
        /* one session per user: a new login replaces the old one */
        for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
            sess *o = &s->s[i];
            if (o != c && o->used && o->logged_in && ieq(o->name, canon)) {
                sess_free(s, o, "logged in again");
            }
        }
        /* the client starts its sequence numbers again with every login
         * (also when it repeats one whose answer got lost) */
        room_leave(s, c);
        sess_clear_queues(c);
        c->logged_in = 1;
        c->uid = s->next_uid++;
        snprintf(c->name, sizeof(c->name), "%s", canon);
        c->game_class = gc;
        c->lobby = 0;
        c->tx_rel = 0;
        c->rx_next = 0;
        c->seq0_n = 0;
        s->st.logins++;
        LOG_I("user %08x '%s' logged in (game class %u, '%s')", c->uid, c->name, gc, extra);
    }
    put32(r, 0); /* port: keep talking to this one */
    put32(r + 4, 0);
    put32(r + 8, c->uid);
    send_msg(s, c, 0, h[2], GCSS_OP_LOGIN_OK, r, 12);
}

static void h_lobby_info(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    char name[17];
    gc_u8 e[20];
    int i, count = 0;
    get_name(name, sizeof(name), p, n < 16 ? n : 16);
    if (name[0]) {
        lobby *l = lobby_by_name(s, name, c->game_class, 1);
        if (l && !l->game_class) {
            l->game_class = c->game_class;
        }
        if (l) {
            put_name(e, l->name, 16);
            put32(e + 16, l->id);
            send_msg(s, c, F_REL, h[2], GCSS_OP_LOBBY_INFO, e, 20);
            count = 1;
        }
    } else {
        for (i = 0; i < GCSS_MAX_LOBBIES; i++) {
            if (s->lobbies[i].used) {
                put_name(e, s->lobbies[i].name, 16);
                put32(e + 16, s->lobbies[i].id);
                send_msg(s, c, F_REL, h[2], GCSS_OP_LOBBY_INFO, e, 20);
                count++;
            }
        }
    }
    LOG_I("user %08x: lobby '%s': %d found", c->uid, name, count);
    result(s, c, be16(h), h[2], GCSS_OP_LOBBY_INFO, 1, (gc_u32)count);
}

/* next name of a comma separated list (at most 16 characters); returns
 * the rest of the list, NULL at its end */
static const char *next_name(const char *p, char name[17])
{
    size_t k = 0;
    while (p && (*p == ',' || *p == ' ')) {
        p++;
    }
    if (!p || !*p) {
        name[0] = 0;
        return NULL;
    }
    while (*p && *p != ',' && k < 16) {
        name[k++] = *p++;
    }
    while (*p && *p != ',') {
        p++;
    }
    while (k && name[k - 1] == ' ') {
        k--;
    }
    name[k] = 0;
    return p;
}

/* next entry "room[@lobby][#status]" of a comma separated list; status
 * in hex (default 1, KK_GAME_SERVER_START) */
static const char *next_room(const char *p, char room[17], char lob[17], gc_u32 *status)
{
    char both[48];
    char *hash;
    size_t k = 0;
    const char *at;
    while (p && (*p == ',' || *p == ' ')) {
        p++;
    }
    if (!p || !*p) {
        room[0] = lob[0] = 0;
        return NULL;
    }
    while (*p && *p != ',' && k + 1 < sizeof(both)) {
        both[k++] = *p++;
    }
    while (*p && *p != ',') {
        p++;
    }
    both[k] = 0;
    *status = 0x00000001u;
    hash = strchr(both, '#');
    if (hash) {
        *hash = 0;
        *status = (gc_u32)strtoul(hash + 1, NULL, 16);
    }
    at = strchr(both, '@');
    if (at) {
        both[at - both] = 0;
        next_name(at + 1, lob);
    } else {
        lob[0] = 0;
    }
    next_name(both, room);
    return p;
}

/* Creates the lobbies a game asks for (comma separated list), and its
 * fixed rooms (in their lobby, by default the first). */
static void game_lobbies(gcs_snap *s, const gcs_snap_game *g)
{
    const char *p = g->lobby;
    char name[17], lname[17];
    gc_u32 status;
    lobby *first = NULL;
    while ((p = next_name(p, name)) != NULL) {
        if (name[0]) {
            lobby *l = lobby_by_name(s, name, g->game_class, 1);
            if (l && !l->game_class) {
                l->game_class = g->game_class;
            }
            if (!first) {
                first = l;
            }
        }
    }
    p = g->rooms;
    while (first && (p = next_room(p, name, lname, &status)) != NULL) {
        int i, free_slot = -1, found = 0;
        lobby *in = first;
        if (!name[0]) {
            continue;
        }
        if (lname[0]) {
            in = lobby_by_name(s, lname, g->game_class, 1);
            if (!in) {
                continue;
            }
            if (!in->game_class) {
                in->game_class = g->game_class;
            }
        }
        for (i = 0; i < GCSS_MAX_ROOMS; i++) {
            room *r = &s->rooms[i];
            if (r->used && r->lobby == in->id && ieq(r->name, name)) {
                r->permanent = 1;
                found = 1;
                break;
            }
            if (!r->used && free_slot < 0) {
                free_slot = i;
            }
        }
        if (!found && free_slot >= 0) {
            room *r = &s->rooms[free_slot];
            memset(r, 0, sizeof(*r));
            r->used = 1;
            r->permanent = 1;
            r->id = s->next_room++;
            r->lobby = in->id;
            r->game_class = g->game_class;
            snprintf(r->name, sizeof(r->name), "%s", name);
            r->max = GCSS_MAX_SESSIONS;
            r->status = status;
            LOG_I("room %08x '%s' in lobby %08x '%s' created (fixed room of %s, status %08x)", r->id, r->name, in->id,
                  in->name, g->name ? g->name : "a game", status);
        }
    }
}

/* the game of the lobby (or, outside lobbies, of the login) */
static const gcs_snap_game *game_of_lobby(gcs_snap *s, gc_u32 lobby_id, gc_u32 fallback_class)
{
    lobby *l = lobby_by_id(s, lobby_id);
    const gcs_snap_game *g = l && l->game_class ? game_of(s, l->game_class) : NULL;
    return g ? g : game_of(s, fallback_class);
}

static void h_lobbies(gcs_snap *s, sess *c, const gc_u8 *h)
{
    gc_u8 p[12 + GCSS_MAX_LOBBIES * 28];
    const gcs_snap_game *g = game_of(s, c->game_class);
    int i, k = 0;
    if (g && g->lobby) {
        game_lobbies(s, g);
    }
    for (i = 0; i < GCSS_MAX_LOBBIES; i++) {
        lobby *l = &s->lobbies[i];
        if (l->used) {
            gc_u8 *e = p + 12 + 28 * k++;
            put_name(e, l->name, 16);
            put32(e + 16, l->id);
            put32(e + 20, (gc_u32)lobby_members(s, l->id));
            put32(e + 24, l->max);
        }
    }
    put32(p, 0);
    put32(p + 4, (gc_u32)k);
    put32(p + 8, (gc_u32)k);
    send_msg(s, c, F_REL | F_LOBBY, h[2], GCSS_OP_LOBBIES, p, 12 + 28 * (size_t)k);
}

/* op 71 (sent when Rifts creates a challenge): the
 * lobbies of the login's game class. The answer is a list message of
 * op 71 only, no op 40: ArenaFramework hands a result for op 71 to the
 * same callback and would start a new, empty list with it. Header
 * {game class, total, count}, entries of 36 bytes: name [16], users, -,
 * max users, status, lobby id (ArenaFramework keeps all but the second
 * word, finds LobbyToJoin by name and enters it by id). */
/* 36 byte lobby entry (ops 71 and 72, snapcomm.dll 0x38a0): name[16],
 * users, -, max, -, id */
static void lobby_entry(gcs_snap *s, gc_u8 *e, const lobby *l)
{
    memset(e, 0, 36);
    put_name(e, l->name, 16);
    put32(e + 16, (gc_u32)lobby_members(s, l->id));
    put32(e + 24, l->max);
    put32(e + 28, 0);
    put32(e + 32, l->id);
}

static void h_game_lobbies(gcs_snap *s, sess *c, const gc_u8 *h)
{
    gc_u8 out[12 + GCSS_MAX_LOBBIES * 36];
    const gcs_snap_game *g = game_of(s, c->game_class);
    int i, k = 0;
    if (g && g->lobby) {
        game_lobbies(s, g);
    }
    for (i = 0; i < GCSS_MAX_LOBBIES; i++) {
        lobby *l = &s->lobbies[i];
        if (l->used && l->game_class == c->game_class) {
            lobby_entry(s, out + 12 + 36 * k++, l);
        }
    }
    put32(out, c->game_class);
    put32(out + 4, (gc_u32)k);
    put32(out + 8, (gc_u32)k);
    LOG_I("user %08x: lobbies of game class %u: %d", c->uid, c->game_class, k);
    send_msg(s, c, F_REL | (be16(h) & F_LOBBY), h[2], GCSS_OP_GAME_LOBBIES, out, 12 + 36 * (size_t)k);
}

static void h_join(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    gc_u16 fl = be16(h);
    gc_u32 id = n >= 4 ? be32(p) : 0;
    if (fl & F_LOBBY) {
        lobby *l = lobby_by_id(s, id);
        if (!l && n >= 20) { /* by name */
            char name[17];
            get_name(name, sizeof(name), p, 16);
            l = lobby_by_name(s, name, c->game_class, 1);
            if (l && !l->game_class) {
                l->game_class = c->game_class;
            }
            if (!l) {
                l = lobby_by_id(s, be32(p + 16));
            }
        }
        if (!l) {
            LOG_W("user %08x: join lobby %08x: no such lobby", c->uid, id);
            result(s, c, fl, h[2], GCSS_OP_JOIN, 0, 3); /* KK_OBJECT_CAN_NOT_FIND */
            return;
        }
        room_leave(s, c);
        c->lobby = l->id;
        LOG_I("user %08x '%s' entered lobby %08x '%s'", c->uid, c->name, l->id, l->name);
        {
            const gcs_snap_game *g = game_of_lobby(s, l->id, c->game_class);
            if (g && g->lobby) {
                game_lobbies(s, g); /* its fixed rooms */
            }
        }
        result(s, c, fl, h[2], GCSS_OP_JOIN, 1, l->id);
    } else {
        room *r = room_by_id(s, id);
        if (!r) {
            LOG_W("user %08x: join room %08x: no such room", c->uid, id);
            result(s, c, fl, h[2], GCSS_OP_JOIN, 0, 3);
            return;
        }
        if (c->room != r->id && r->max && (gc_u32)room_members(s, r->id) >= r->max) {
            result(s, c, fl, h[2], GCSS_OP_JOIN, 0, 10); /* KK_OBJECT_HAS_MAXIMUM_USER */
            return;
        }
        room_enter(s, c, r);
        result(s, c, fl, h[2], GCSS_OP_JOIN, 1, r->id);
    }
}

static void h_leave(gcs_snap *s, sess *c, const gc_u8 *h)
{
    gc_u16 fl = be16(h);
    gc_u32 id;
    if (fl & F_LOBBY) {
        id = c->lobby;
        room_leave(s, c);
        c->lobby = 0;
        LOG_I("user %08x '%s' left lobby %08x", c->uid, c->name, id);
    } else {
        id = c->room;
        room_leave(s, c);
    }
    result(s, c, fl, h[2], GCSS_OP_LEAVE, 1, id);
}

static void h_create_room(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    gc_u8 e[36];
    room *r;
    int i;
    if (!c->lobby) {
        /* Ranked matchmaking creates its room "in any lobby": use the
         * game's first one */
        const gcs_snap_game *g = game_of(s, c->game_class);
        char name[17];
        if (g && g->lobby && next_name(g->lobby, name) && name[0]) {
            lobby *l = lobby_by_name(s, name, g->game_class, 1);
            if (l) {
                if (!l->game_class) {
                    l->game_class = g->game_class;
                }
                c->lobby = l->id;
            }
        }
    }
    for (i = 0; i < GCSS_MAX_ROOMS && s->rooms[i].used; i++) {
    }
    if (i == GCSS_MAX_ROOMS || !c->lobby) {
        LOG_W("user %08x: create room refused (%s)", c->uid, c->lobby ? "no room left" : "not in a lobby");
        result(s, c, be16(h), h[2], GCSS_OP_CREATE_ROOM, 0, c->lobby ? (gc_u32)-1 : 5);
        return;
    }
    r = &s->rooms[i];
    r->used = 1;
    r->id = s->next_room++;
    r->lobby = c->lobby;
    r->game_class = c->game_class;
    get_name(r->name, sizeof(r->name), p, n < 16 ? n : 16);
    r->max = n >= 20 ? be32(p + 16) : 4;
    if (r->max == 0 || r->max > 64) {
        r->max = 4;
    }
    r->status = 0x00000001u; /* KK_GAME_SERVER_START: a game server is attached */
    r->owner = c->uid;
    LOG_I("user %08x '%s' created room %08x '%s' (max %u) in lobby %08x", c->uid, c->name, r->id, r->name, r->max,
          r->lobby);
    room_entry(s, e, r);
    send_msg(s, c, F_REL | (be16(h) & F_LOBBY), h[2], GCSS_OP_CREATE_ROOM, e, 36);
    result(s, c, be16(h), h[2], GCSS_OP_CREATE_ROOM, 1, r->id);
    /* the creator is in the room now: ArenaFramework takes the result as
     * having entered it and sends no join (CreateRoomToJoin) */
    room_enter(s, c, r);
}

static void h_rooms(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    gc_u8 out[12 + 20 * 36];
    int i, k = 0, total = 0;
    gc_u32 lid = c->lobby;
    const gcs_snap_game *g = game_of_lobby(s, lid, c->game_class);
    (void)p;
    (void)n;
    if (g && g->lobby) {
        game_lobbies(s, g);
    }
    for (i = 0; i < GCSS_MAX_ROOMS; i++) {
        room *r = &s->rooms[i];
        if (r->used && r->lobby == lid) {
            total++;
            if (k < 20) {
                room_entry(s, out + 12 + 36 * k++, r);
            }
        }
    }
    put32(out, lid);
    put32(out + 4, (gc_u32)total);
    put32(out + 8, (gc_u32)k);
    LOG_I("user %08x: room search in lobby %08x: %d", c->uid, lid, total);
    send_msg(s, c, F_REL | (be16(h) & F_LOBBY), h[2], GCSS_OP_ROOMS, out, 12 + 36 * (size_t)k);
}

static void h_users(gcs_snap *s, sess *c, const gc_u8 *h)
{
    gc_u8 out[12 + 24 * 24];
    int i, k = 0;
    gc_u16 fl = be16(h);
    gc_u32 where = (fl & F_LOBBY) ? c->lobby : c->room;
    for (i = 0; i < GCSS_MAX_SESSIONS && k < 24; i++) {
        sess *o = &s->s[i];
        if (o->used && o->logged_in && ((fl & F_LOBBY) ? o->lobby == where : o->room == where)) {
            user_entry(out + 12 + 24 * k++, o);
        }
    }
    put32(out, where);
    put32(out + 4, (gc_u32)k);
    put32(out + 8, (gc_u32)k);
    send_msg(s, c, F_REL | (fl & F_LOBBY), h[2], GCSS_OP_USERS, out, 12 + 24 * (size_t)k);
}

/* op 8 (0xa000): change one attribute of the room the user is in.
 * snapcomm.dll builds {u32 attribute (four letters, BE), value}: four
 * bytes (BE) for numbers, the raw text for NAME.  The other members get
 * op 8 {room id, attribute, value} (parser 0x39a0 of snapcomm.dll; a NAME
 * value stays text).  STAT is the room status of the room lists (the
 * game server bit 1 stays set), MAXI the maximum number of users.  With
 * the lobby flag there is no room to keep it for; the answer is success
 * either way. */
static void h_attr(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    gc_u16 fl = be16(h);
    room *r = (fl & F_LOBBY) ? NULL : room_by_id(s, c->room);
    char hx[3 * 20 + 4];
    hex(hx, sizeof(hx), p, n);
    if (r && n >= 4) {
        gc_u32 name = be32(p);
        size_t vlen = n - 4 > 16 ? 16 : n - 4;
        rattr *a = room_attr(r, name, 1);
        if (a) {
            gc_u8 out[24];
            int i;
            a->len = (gc_u8)vlen;
            memset(a->v, 0, sizeof(a->v));
            memcpy(a->v, p + 4, vlen);
            if (name == A_STAT && vlen >= 4) {
                r->status = be32(a->v) | (r->status & 1u);
            } else if (name == A_MAXI && vlen >= 4 && be32(a->v) > 0 && be32(a->v) <= 64) {
                r->max = be32(a->v);
            }
            put32(out, r->id);
            memcpy(out + 4, p, 4 + vlen);
            for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
                sess *o = &s->s[i];
                if (o != c && o->used && o->logged_in && o->room == r->id) {
                    send_msg(s, o, F_REL, 0, GCSS_OP_ATTR, out, 8 + vlen);
                }
            }
        }
        LOG_I("user %08x: room %08x attribute %c%c%c%c = %s", c->uid, r->id, p[0], p[1], p[2], p[3], hx);
    } else {
        LOG_I("user %08x: attribute %s (flags %04x, not in a room) answered with success", c->uid, hx, fl);
    }
    result(s, c, fl, h[2], GCSS_OP_ATTR, 1, 0);
}

/* op 9 (0xa000): read an attribute, {u32 object id, u32 attribute}.
 * Answered with op 9 {id, attribute, value} like the notification of
 * op 8 (0 when the attribute was never set), then success. */
static void h_get_attr(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    gc_u16 fl = be16(h);
    gc_u32 id = n >= 8 ? be32(p) : c->room;
    gc_u32 name = n >= 8 ? be32(p + 4) : (n >= 4 ? be32(p) : 0);
    room *r = room_by_id(s, id);
    gc_u8 out[24];
    size_t vlen = 4;
    memset(out, 0, sizeof(out));
    put32(out, id);
    put32(out + 4, name);
    if (r) {
        rattr *a = room_attr(r, name, 0);
        if (a) {
            vlen = a->len < 4 ? 4 : a->len;
            memcpy(out + 8, a->v, a->len);
        } else if (name == A_STAT) {
            put32(out + 8, r->status);
        } else if (name == A_MAXI) {
            put32(out + 8, r->max);
        } else if (name == A_USER) {
            put32(out + 8, (gc_u32)room_members(s, r->id));
        } else if (name == A_HOST) {
            /* the creator: ArenaFramework compares it with its own user
             * id (CArenaFramework slot 0x58, IsHost; arenaframework.dll
             * 2.01.080 0x10cb0) */
            put32(out + 8, r->owner);
        }
    } else {
        /* a lobby (0xb000): ArenaFramework's slot 0x6c reads the NAME of
         * the current lobby before it looks for the lobby to switch to */
        lobby *l = lobby_by_id(s, id);
        if (l && name == A_NAME) {
            put_name(out + 8, l->name, 16);
            vlen = 16;
        } else if (l && name == A_MAXI) {
            put32(out + 8, l->max);
        } else if (l && name == A_USER) {
            put32(out + 8, (gc_u32)lobby_members(s, l->id));
        }
    }
    if (name) {
        send_msg(s, c, (gc_u16)(F_REL | (fl & F_LOBBY)), h[2], GCSS_OP_ATTR2, out, 8 + vlen);
    }
    result(s, c, fl, h[2], GCSS_OP_ATTR2, 1, 0);
}

/* the numeric part of a criterion: value and mask (form 1) or one of the
 * comparisons 1..6 */
static int num_ok(gc_u32 have, int op, gc_u32 v, gc_u32 mask)
{
    if ((op >> 5) == 1) {
        return (have & mask) == (v & mask);
    }
    switch (op & 0x1f) {
    case 1:
        return have == v;
    case 2:
        return have != v;
    case 3:
        return have > v;
    case 4:
        return have >= v;
    case 5:
        return have <= v;
    case 6:
        return have < v;
    default:
        return 1;
    }
}

/* One search criterion of a room search (op 73) against a room.  Operators seen in
 * ArenaFramework's SelectGameRooms: 0x21 STAT (value, mask: masked
 * equal), 6 USER (room has fewer users than the value, 0x7fff = any), 1
 * equal (ARNA..ARND, LOID).  The upper three bits give the value form:
 * 1 = two words, 2 = text of 16 bytes, else one word. */
static int criterion_ok(gcs_snap *s, room *r, gc_u32 name, int op, gc_u32 v, gc_u32 mask, const gc_u8 *text)
{
    gc_u32 have;
    int cmp = op & 0x1f;
    if ((op >> 5) == 2) {
        rattr *a = room_attr(r, name, 0);
        char want[17], got[17];
        get_name(want, sizeof(want), text, 16);
        if (name == A_NAME && !a) {
            snprintf(got, sizeof(got), "%s", r->name);
        } else {
            get_name(got, sizeof(got), a ? a->v : (const gc_u8 *)"", a ? a->len : 0);
        }
        return !want[0] || ((cmp == 2) ? !ieq(want, got) : ieq(want, got));
    }
    if (name == A_STAT) {
        have = r->status;
    } else if (name == A_USER) {
        have = (gc_u32)room_members(s, r->id);
    } else if (name == A_MAXI) {
        have = r->max;
    } else if (name == A_LOID) {
        have = r->lobby;
    } else {
        have = room_attr_u32(r, name);
    }
    return num_ok(have, op, v, mask);
}

/* op 73 (0xb000): room search with criteria (snapcomm.dll 0x81f0, used by
 * ArenaFramework's SelectGameRooms, Pocket Kingdom's Ranked and slot 0x6c).
 * Payload {u32 value, u8 count, 3 bytes}, then count criteria {u32
 * attribute, u8 operator, value}.  The answer has 40 byte room entries
 * (with the lobby, parser 0x3c24): open rooms that are not full, of every
 * lobby of the game class.  Op 72 lands here, too, when its criteria name
 * room attributes (see h_select_lobbies), with 36 byte entries of the
 * user's lobby. */
static void h_select_rooms(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    struct
    {
        gc_u32 name, v, mask;
        int op;
        gc_u8 text[16];
    } cr[32];
    gc_u8 out[12 + 20 * 40];
    size_t pos = 8;
    int nc = 0, want = n >= 5 ? p[4] : 0, i, k, total = 0, sent = 0;
    int all = h[3] == GCSS_OP_SELECT_ALL;
    size_t esz = all ? 40 : 36;
    const gcs_snap_game *g = game_of_lobby(s, c->lobby, c->game_class);
    if (g && g->lobby) {
        game_lobbies(s, g);
    }
    while (nc < want && nc < 32 && pos + 5 <= n) {
        int op = p[pos + 4];
        int form = op >> 5;
        size_t vl = form == 1 ? 8 : form == 2 ? 16
                                              : 4;
        if (pos + 5 + vl > n) {
            break;
        }
        memset(&cr[nc], 0, sizeof(cr[nc]));
        cr[nc].name = be32(p + pos);
        cr[nc].op = op;
        if (form == 2) {
            memcpy(cr[nc].text, p + pos + 5, 16);
        } else {
            cr[nc].v = be32(p + pos + 5);
            cr[nc].mask = form == 1 ? be32(p + pos + 9) : 0xffffffffu;
        }
        LOG_D("user %08x: room criterion %c%c%c%c op %02x value %08x mask %08x", c->uid, p[pos], p[pos + 1],
              p[pos + 2], p[pos + 3], op, cr[nc].v, cr[nc].mask);
        pos += 5 + vl;
        nc++;
    }
    for (i = 0; i < GCSS_MAX_ROOMS; i++) {
        room *r = &s->rooms[i];
        int ok;
        if (!r->used) {
            continue;
        }
        if ((c->lobby && !all) ? r->lobby != c->lobby : r->game_class != c->game_class) {
            continue;
        }
        ok = !r->max || (gc_u32)room_members(s, r->id) < r->max;
        for (k = 0; k < nc && ok; k++) {
            ok = criterion_ok(s, r, cr[k].name, cr[k].op, cr[k].v, cr[k].mask, cr[k].text);
        }
        if (ok) {
            total++;
            if (sent < 20) {
                if (all) {
                    room_entry40(s, out + 12 + esz * (size_t)sent++, r);
                } else {
                    room_entry(s, out + 12 + esz * (size_t)sent++, r);
                }
            }
        }
    }
    put32(out, all ? 0 : c->lobby);
    put32(out + 4, (gc_u32)total);
    put32(out + 8, (gc_u32)sent);
    if (all) {
        LOG_I("user %08x: room search with %d criteria in all lobbies of game class %u: %d", c->uid, nc,
              c->game_class, total);
    } else {
        LOG_I("user %08x: room search with %d criteria in lobby %08x: %d", c->uid, nc, c->lobby, total);
    }
    send_msg(s, c, F_REL | (be16(h) & F_LOBBY), h[2], h[3], out, 12 + esz * (size_t)sent);
}

/* op 72 (0xb000): lobby search with criteria (snapcomm.dll 0x7fb4,
 * arenabase slot 0xf0).  ArenaFramework's slot 0x6c (Pocket Kingdom's
 * Global Auction) sends {0, 1, NAME = "Auction"} and needs exactly one
 * lobby back: the id of the first entry (+32) is the lobby it then
 * searches the room in (op 73), no entry is error 0x2b09, more than one
 * 0x2b0a.  The answer is a lobby list like op 71 (36 byte entries, parser
 * 0x3bf0 -> 0x38a0).  Criteria on room attributes (STAT, ARNx, ...) keep
 * the old room search of the user's lobby (Worms World Party's Find Game,
 * not verified on hardware). */
static void h_select_lobbies(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    struct
    {
        gc_u32 name, v, mask;
        int op;
        char text[17];
    } cr[32];
    gc_u8 out[12 + 20 * 36];
    size_t pos = 8;
    int nc = 0, want = n >= 5 ? p[4] : 0, i, k, total = 0, sent = 0;
    const gcs_snap_game *g = game_of(s, c->game_class);
    while (nc < want && nc < 32 && pos + 5 <= n) {
        int op = p[pos + 4];
        int form = op >> 5;
        size_t vl = form == 1 ? 8 : form == 2 ? 16
                                              : 4;
        gc_u32 name = be32(p + pos);
        if (pos + 5 + vl > n) {
            break;
        }
        if (name != A_NAME && name != A_USER && name != A_MAXI && name != A_LOID) {
            h_select_rooms(s, c, h, p, n);
            return;
        }
        memset(&cr[nc], 0, sizeof(cr[nc]));
        cr[nc].name = name;
        cr[nc].op = op;
        if (form == 2) {
            get_name(cr[nc].text, sizeof(cr[nc].text), p + pos + 5, 16);
        } else {
            cr[nc].v = be32(p + pos + 5);
            cr[nc].mask = form == 1 ? be32(p + pos + 9) : 0xffffffffu;
        }
        LOG_D("user %08x: lobby criterion %c%c%c%c op %02x value %08x '%s'", c->uid, p[pos], p[pos + 1], p[pos + 2],
              p[pos + 3], op, cr[nc].v, cr[nc].text);
        pos += 5 + vl;
        nc++;
    }
    if (g && g->lobby) {
        game_lobbies(s, g);
    }
    for (i = 0; i < GCSS_MAX_LOBBIES; i++) {
        lobby *l = &s->lobbies[i];
        int ok = l->used && l->game_class == c->game_class;
        for (k = 0; k < nc && ok; k++) {
            if ((cr[k].op >> 5) == 2) {
                int eq = !cr[k].text[0] || (cr[k].name == A_NAME && ieq(cr[k].text, l->name));
                ok = (cr[k].op & 0x1f) == 2 ? !eq : eq;
            } else {
                gc_u32 have = cr[k].name == A_USER   ? (gc_u32)lobby_members(s, l->id)
                              : cr[k].name == A_MAXI ? l->max
                                                     : l->id;
                ok = num_ok(have, cr[k].op, cr[k].v, cr[k].mask);
            }
        }
        if (ok) {
            total++;
            if (sent < 20) {
                lobby_entry(s, out + 12 + 36 * (size_t)sent++, l);
            }
        }
    }
    put32(out, c->game_class);
    put32(out + 4, (gc_u32)total);
    put32(out + 8, (gc_u32)sent);
    LOG_I("user %08x: lobby search with %d criteria in game class %u: %d", c->uid, nc, c->game_class, total);
    send_msg(s, c, F_REL | (be16(h) & F_LOBBY), h[2], h[3], out, 12 + 36 * (size_t)sent);
}

/* game data from a user to the other members of its room */
static void h_data(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    gc_u16 fl = be16(h);
    gc_u8 op = h[3];
    const gc_u8 *data = p;
    size_t dlen = n;
    gc_u32 targets[32];
    int nt = -1, i, k;
    if (op == GCSS_OP_PDATA) {
        gc_u32 cnt;
        if (n < 4) {
            return;
        }
        cnt = be32(p);
        if (cnt > 32 || n < 4 + 4 * cnt) {
            return;
        }
        for (k = 0; k < (int)cnt; k++) {
            targets[k] = be32(p + 4 + 4 * k);
        }
        nt = (int)cnt;
        data = p + 4 + 4 * cnt;
        dlen = n - 4 - 4 * cnt;
    }
    if (!c->room) {
        return;
    }
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        sess *o = &s->s[i];
        int hit = nt < 0;
        if (o == c || !o->used || !o->logged_in || o->room != c->room) {
            continue;
        }
        for (k = 0; k < nt && !hit; k++) {
            hit = targets[k] == o->uid;
        }
        if (hit) {
            /* receivers see the data as broadcast; private data keeps its list */
            send_msg(s, o, (gc_u16)((fl & (F_REL | F_SET))), 0, op, op == GCSS_OP_PDATA ? p : data,
                     op == GCSS_OP_PDATA ? n : dlen);
        }
    }
}

static void h_to_server(gcs_snap *s, sess *c, const gc_u8 *p, size_t n)
{
    room *r = room_by_id(s, c->room);
    const gcs_snap_game *g = game_of(s, r ? r->game_class : c->game_class);
    if (!g || !g->data) {
        LOG_W("user %08x: %u bytes for a game server, but none for game class %u", c->uid, (unsigned)n,
              r ? r->game_class : c->game_class);
        return;
    }
    g->data(g->ctx, s, c->uid, p, n);
}

/* one message from the game, header already converted */
static void dispatch(gcs_snap *s, sess *c, const gc_u8 *h, const gc_u8 *p, size_t n)
{
    gc_u8 op = h[3];
    gc_u16 fl = be16(h);
    char hx[3 * 24 + 4];
    if (op != GCSS_OP_LOGIN && !c->logged_in) {
        LOG_D("op %u before login ignored", op);
        return;
    }
    switch (op) {
    case GCSS_OP_LOGIN:
        h_login(s, c, h, p, n);
        break;
    case GCSS_OP_LOGOUT:
        LOG_I("user %08x '%s' logged out", c->uid, c->name);
        room_leave(s, c);
        c->logged_in = 0;
        c->lobby = 0;
        break;
    case GCSS_OP_LOBBY_INFO:
        h_lobby_info(s, c, h, p, n);
        break;
    case GCSS_OP_LOBBIES:
        h_lobbies(s, c, h);
        break;
    case GCSS_OP_JOIN:
        h_join(s, c, h, p, n);
        break;
    case GCSS_OP_LEAVE:
        h_leave(s, c, h);
        break;
    case GCSS_OP_CREATE_ROOM:
        h_create_room(s, c, h, p, n);
        break;
    case GCSS_OP_ROOMS:
        h_rooms(s, c, h, p, n);
        break;
    case GCSS_OP_USERS:
        h_users(s, c, h);
        break;
    case GCSS_OP_DATA:
    case GCSS_OP_PDATA:
        h_data(s, c, h, p, n);
        break;
    case GCSS_OP_TO_SERVER:
        h_to_server(s, c, p, n);
        break;
    case GCSS_OP_GAME_LOBBIES:
        h_game_lobbies(s, c, h);
        break;
    case GCSS_OP_ATTR:
        h_attr(s, c, h, p, n);
        break;
    case GCSS_OP_ATTR2:
        h_get_attr(s, c, h, p, n);
        break;
    case GCSS_OP_SELECT_LOBBIES:
        h_select_lobbies(s, c, h, p, n);
        break;
    case GCSS_OP_SELECT_ALL:
        h_select_rooms(s, c, h, p, n);
        break;
    case GCSS_OP_REMOVED:
    case 12:
    case 13:
    case 37:
    case 67:
    case 70:
    case 74:
    case 75:
        hex(hx, sizeof(hx), p, n);
        LOG_I("user %08x: op %u flags %04x (%u bytes: %s) answered with success", c->uid, op, fl, (unsigned)n, hx);
        result(s, c, fl, h[2], op, 1, 0);
        break;
    default:
        hex(hx, sizeof(hx), p, n);
        LOG_W("user %08x: unknown op %u flags %04x (%u bytes: %s)", c->uid, op, fl, (unsigned)n, hx);
        break;
    }
}

/* A reliable unit: one message, or several the client packed with F_MORE
 * (only the first carries the sequence number, the others have 0). */
static void dispatch_unit(gcs_snap *s, sess *c, const gc_u8 *m, size_t len)
{
    size_t pos = 0;
    while (pos + HDR <= len && c->used) {
        size_t l = be16(m + pos) & 0x3ff;
        if (l < HDR || pos + l > len) {
            break;
        }
        dispatch(s, c, m + pos, m + pos + HDR, l - HDR);
        pos += l;
    }
}

/* Reliable messages with sequence number 0 after the first: snapcomm.dll
 * sends some of them on their own (Rifts' room attributes ARNC and ARND
 * after ARNA, ARNB). They are processed when new; repeats are told apart
 * by opcode and command sequence, which is new for every request. 1 if
 * m was seen before (and is remembered now). */
static int seq0_seen(sess *c, const gc_u8 *m)
{
    gc_u16 k = (gc_u16)(m[3] << 8 | m[2]);
    int i;
    for (i = 0; i < c->seq0_n && i < 16; i++) {
        if (c->seq0[i] == k) {
            return 1;
        }
    }
    c->seq0[c->seq0_n++ % 16] = k;
    if (c->seq0_n >= 32) {
        c->seq0_n = 16;
    }
    return 0;
}

/* A series: snapcomm.dll sends several reliable messages queued at once
 * (e.g. the 9 clock pings at the start of a Pathway to Glory battle, or
 * Rifts' room attributes ARNA..ARND) as one numbered message with F_MORE
 * (sometimes with the next one packed behind it), then the rest in
 * datagrams of their own whose sequence and acknowledgement fields hold
 * whatever was in the buffer: 0, 1, 6, 0x03000000, ... (hardware
 * 2026-11-22).  Until the next numbered message, a reliable message
 * without F_MORE whose sequence number is not the next one expected (or
 * an early one) belongs to the series: processed in arrival order when
 * the series was new, dropped when it was a repeat, acknowledged with the
 * series' number.  Game data (op 17) is taken as it comes, even
 * identical copies (the 9 pings are identical); other ops are told
 * apart by opcode and command sequence (seq0_seen). 1 if m was handled. */
#define SERIES_MS 5000

static int series_member(gcs_snap *s, sess *c, const gc_u8 *m, gc_u16 fl, size_t len)
{
    gc_u32 seq = be32(m + 8);
    char hx[3 * 32 + 4];
    if (!c->series || (fl & F_MORE) || (seq >= c->rx_next && seq - c->rx_next < RXWIN)) {
        return 0;
    }
    if ((gc_u32)(s->now - c->series_t) >= SERIES_MS) {
        c->series = 0;
        return 0;
    }
    send_ack(s, c, c->series_seq);
    if (c->series < 0) {
        LOG_D("op %u: rest of a repeated series %u, ignored", m[3], c->series_seq);
    } else if (m[3] != GCSS_OP_TO_SERVER && seq0_seen(c, m)) {
        hex(hx, sizeof(hx), m + HDR, len - HDR);
        LOG_D("op %u command %u of series %u again (%s): repeat, ignored", m[3], m[2], c->series_seq, hx);
    } else {
        LOG_D("op %u: part of series %u", m[3], c->series_seq);
        dispatch_unit(s, c, m, len);
    }
    return 1;
}

/* a reliable message arrived: process in order, buffer what is early */
static void reliable_in(gcs_snap *s, sess *c, const gc_u8 *m, size_t len)
{
    gc_u32 seq = be32(m + 8);
    int i;
    if (seq < c->rx_next) {
        return; /* duplicate */
    }
    if (seq != c->rx_next) {
        if (seq - c->rx_next >= RXWIN) {
            return;
        }
        for (i = 0; i < RXWIN; i++) {
            if (c->rx[i] && c->rx[i]->seq == seq) {
                return;
            }
        }
        for (i = 0; i < RXWIN && c->rx[i]; i++) {
        }
        if (i < RXWIN && (c->rx[i] = (rxmsg *)malloc(sizeof(rxmsg))) != NULL) {
            c->rx[i]->seq = seq;
            c->rx[i]->len = len;
            memcpy(c->rx[i]->d, m, len);
        }
        return;
    }
    dispatch_unit(s, c, m, len);
    c->rx_next++;
    for (;;) {
        rxmsg *r = NULL;
        if (!c->used) {
            return;
        }
        for (i = 0; i < RXWIN; i++) {
            if (c->rx[i] && c->rx[i]->seq == c->rx_next) {
                r = c->rx[i];
                c->rx[i] = NULL;
                break;
            }
        }
        if (!r) {
            break;
        }
        dispatch_unit(s, c, r->d, r->len);
        c->rx_next++;
        free(r);
    }
}

static void acked(sess *c, gc_u32 seq)
{
    int i;
    for (i = 0; i < OUTQ; i++) {
        if (c->outq[i] && c->outq[i]->seq == seq) {
            free(c->outq[i]);
            c->outq[i] = NULL;
        }
    }
}

void gcs_snap_input(gcs_snap *s, void *key, const gc_u8 addr[4], gc_u16 port, gc_u16 peer_port, const gc_u8 *d,
                    size_t n, gc_u32 now)
{
    sess *c;
    size_t pos = 0, end;
    int kick;
    char hx[3 * 32 + 4];
    s->now = now;
    s->st.datagrams++;
    if (n < HDR + 4 || (be32(d + n - 4) & 0xFFFFFF00u) != (TRAILER & 0xFFFFFF00u)) {
        hex(hx, sizeof(hx), d, n);
        LOG_W("datagram to port %u without SNAP trailer (%u bytes: %s)", port, (unsigned)n, hx);
        s->st.bad_datagrams++;
        return;
    }
    end = n - 4;
    c = sess_find(s, key, peer_port);
    if (!c) {
        int i;
        if (d[3] != GCSS_OP_LOGIN) {
            LOG_D("datagram from unknown session (op %u) ignored", d[3]);
            return;
        }
        for (i = 0; i < GCSS_MAX_SESSIONS && s->s[i].used; i++) {
        }
        if (i == GCSS_MAX_SESSIONS) {
            LOG_W("no room for another session");
            return;
        }
        c = &s->s[i];
        memset(c, 0, sizeof(*c));
        c->used = 1;
        c->key = key;
        c->cport = peer_port;
        c->tx_unrel = 1;
        c->t_new = now;
    }
    memcpy(c->saddr, addr, 4);
    c->sport = port;
    /* the client was quiet: whatever is still unacknowledged is resent
     * right after this datagram instead of waiting for the backed-off
     * timer (the game is reading its socket again) */
    kick = c->logged_in && (gc_u32)(now - c->t_last) >= 2 * GCSS_RESEND_MS;
    c->t_last = now;
    c->closed = 0; /* still there */
    while (pos + HDR <= end && c->used) {
        const gc_u8 *m = d + pos;
        gc_u16 fl = be16(m);
        size_t len = fl & 0x3ff;
        if (len < HDR || pos + len > end) {
            hex(hx, sizeof(hx), m, end - pos);
            LOG_W("bad message length %u (%s)", (unsigned)len, hx);
            s->st.bad_datagrams++;
            break;
        }
        hex(hx, sizeof(hx), m + HDR, len - HDR);
        LOG_D("<- %08x op %u cmd %u flags %04x seq %u ack %u len %u%s%s", be32(m + 4), m[3], m[2], fl & 0xfc00,
              be32(m + 8), be32(m + 12), (unsigned)(len - HDR), len > HDR ? ": " : "", hx);
        if (fl & F_ACK) {
            acked(c, be32(m + 12));
        }
        if ((fl & F_REL) && series_member(s, c, m, fl, len)) {
            /* handled */
        } else if (fl & F_REL) {
            /* messages packed behind this one with F_MORE that carry
             * sequence number 0 belong to it (snapcomm.dll numbers the
             * datagram's first reliable message only) */
            size_t ulen = len;
            gc_u16 ufl = fl;
            gc_u32 seq = be32(m + 8);
            if (fl & F_MORE) {
                /* a series starts (or is sent again): see series_member */
                c->series = seq >= c->rx_next ? 1 : -1;
                c->series_seq = seq;
                c->series_t = now;
            } else if (seq >= c->rx_next && seq - c->rx_next < RXWIN) {
                c->series = 0;
            }
            while ((ufl & F_MORE) && pos + ulen + HDR <= end) {
                const gc_u8 *f = d + pos + ulen;
                size_t flen = be16(f) & 0x3ff;
                if (!(be16(f) & F_REL) || be32(f + 8) != 0 || flen < HDR || pos + ulen + flen > end ||
                    ulen + flen > MAX_MSG) {
                    break;
                }
                LOG_D("<- %08x op %u flags %04x (packed with seq %u) len %u", be32(f + 4), f[3], be16(f) & 0xfc00,
                      be32(m + 8), (unsigned)(flen - HDR));
                ufl = be16(f);
                ulen += flen;
            }
            send_ack(s, c, be32(m + 8));
            if (be32(m + 8) == 0 && seq0_seen(c, m) && c->rx_next > 0) {
                hex(hx, sizeof(hx), m + HDR, len - HDR);
                LOG_D("op %u command %u with sequence 0 again (%s): repeat, ignored", m[3], m[2], hx);
            } else if (be32(m + 8) == 0 && c->rx_next > 0) {
                dispatch_unit(s, c, m, ulen); /* unnumbered: in arrival order */
            } else {
                reliable_in(s, c, m, ulen);
            }
            len = ulen;
        } else if (m[3] != GCSS_OP_ACK || len > HDR) {
            dispatch(s, c, m, m + HDR, len - HDR);
        }
        pos += len;
    }
    if (kick && c->used) {
        int k;
        for (k = 0; k < OUTQ; k++) {
            outmsg *o = c->outq[k];
            if (o && o->t != now) {
                o->t = now;
                s->st.resends++;
                LOG_D("-> %08x resend seq %u op %u (client back)", c->uid, o->seq, o->d[3]);
                send_raw(s, c, o->d, o->len);
            }
        }
    }
}

void gcs_snap_poll(gcs_snap *s, gc_u32 now)
{
    int i, k;
    const gcs_snap_game *g;
    s->now = now;
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        sess *c = &s->s[i];
        if (!c->used) {
            continue;
        }
        if ((gc_u32)(now - c->t_last) >= GCSS_IDLE_MS) {
            sess_free(s, c, "silent");
            continue;
        }
        /* a slot is only kept for a login: datagrams that never log in
         * (or whose login was refused) must not hold the table */
        if (!c->logged_in && (gc_u32)(now - c->t_new) >= GCSS_LOGIN_MS) {
            sess_free(s, c, "no login");
            continue;
        }
        if (c->closed && (gc_u32)(now - c->t_closed) >= c->closed_ms) {
            sess_free(s, c, "chat connection closed, then silent");
            continue;
        }
        for (k = 0; k < OUTQ && c->used; k++) {
            outmsg *o = c->outq[k];
            if (!o || (gc_u32)(now - o->t) < resend_interval(o)) {
                continue;
            }
            /* A client that does not acknowledge is usually one whose
             * game is in an offline screen and does not read its socket
             * (see GCSS_IDLE_MS).  Dropping the session here made the
             * game lose the connection as soon as it came back, so keep
             * resending (backing off) until the session falls silent. */
            if (o->tries == GCSS_MAX_TRIES) {
                LOG_I("user %08x '%s': no acknowledgement for %u s, still waiting", c->uid, c->name,
                      (unsigned)((now - o->t_first) / 1000));
            }
            o->tries++;
            o->t = now;
            s->st.resends++;
            LOG_D("-> %08x resend seq %u op %u (try %d)", c->uid, o->seq, o->d[3], o->tries);
            send_raw(s, c, o->d, o->len);
        }
    }
    for (i = 0; i < s->n_games; i++) {
        g = s->games[i];
        if (g->poll) {
            g->poll(g->ctx, s, now);
        }
    }
}

void gcs_snap_peer_gone(gcs_snap *s, void *key)
{
    int i;
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        if (s->s[i].used && s->s[i].key == key) {
            sess_free(s, &s->s[i], "bridge connection lost");
        }
    }
}

void gcs_snap_user_closed(gcs_snap *s, const char *user)
{
    int i;
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        sess *c = &s->s[i];
        if (c->used && c->logged_in && ieq(c->name, user)) {
            const room *r = c->room ? room_by_id(s, c->room) : NULL;
            const gcs_snap_game *g = r ? game_of(s, r->game_class) : NULL;
            c->closed = 1;
            c->t_closed = s->now;
            c->closed_ms = GCSS_CLOSED_MS;
            if (g && g->probe && g->probe(g->ctx, s, c->uid)) {
                c->closed_ms = GCSS_PROBE_MS;
            }
            LOG_I("user %08x '%s': chat connection closed; gone if silent for %u s%s", c->uid, c->name,
                  (unsigned)(c->closed_ms / 1000), c->closed_ms == GCSS_PROBE_MS ? " (asked)" : "");
        }
    }
}

int gcs_snap_send_game_data(gcs_snap *s, gc_u32 uid, const gc_u8 *d, size_t n)
{
    sess *c = sess_by_uid(s, uid);
    if (!c) {
        return -1;
    }
    return send_msg(s, c, F_REL, 0, GCSS_OP_DATA, d, n);
}

int gcs_snap_send_user_data(gcs_snap *s, gc_u32 uid, const gc_u8 *d, size_t n)
{
    gc_u8 m[MAX_MSG];
    sess *c = sess_by_uid(s, uid);
    if (!c || n > sizeof(m) - HDR - 8) {
        return -1;
    }
    put32(m, 1);
    put32(m + 4, uid);
    memcpy(m + 8, d, n);
    return send_msg(s, c, F_REL, 0, GCSS_OP_PDATA, m, 8 + n);
}

int gcs_snap_add_game(gcs_snap *s, const gcs_snap_game *g)
{
    if (s->n_games >= (int)(sizeof(s->games) / sizeof(s->games[0]))) {
        return -1;
    }
    s->games[s->n_games++] = g;
    return 0;
}

gcs_snap *gcs_snap_create(const gcs_snap_io *io, void *ctx)
{
    gcs_snap *s = (gcs_snap *)calloc(1, sizeof(*s));
    if (!s) {
        return NULL;
    }
    s->io = *io;
    s->ctx = ctx;
    s->next_uid = 0x00010001u;
    s->next_lobby = 0x00000101u;
    s->next_room = 0x00100001u;
    return s;
}

void gcs_snap_destroy(gcs_snap *s)
{
    int i;
    if (!s) {
        return;
    }
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        sess_clear_queues(&s->s[i]);
    }
    free(s);
}

void gcs_snap_get_stats(const gcs_snap *s, gcs_snap_stats *st)
{
    int i;
    *st = s->st;
    st->sessions = 0;
    st->rooms = 0;
    for (i = 0; i < GCSS_MAX_SESSIONS; i++) {
        st->sessions += s->s[i].used && s->s[i].logged_in;
    }
    for (i = 0; i < GCSS_MAX_ROOMS; i++) {
        st->rooms += s->rooms[i].used;
    }
}

gc_u32 gcs_snap_room_of(const gcs_snap *s, gc_u32 uid)
{
    int i;
    for (i = 0; uid && i < GCSS_MAX_SESSIONS; i++) {
        if (s->s[i].used && s->s[i].logged_in && s->s[i].uid == uid) {
            return s->s[i].room;
        }
    }
    return 0;
}

const char *gcs_snap_room_lobby_name(const gcs_snap *s, gc_u32 room)
{
    int i, j;
    if (!s || !room) {
        return NULL;
    }
    for (i = 0; i < GCSS_MAX_ROOMS; i++) {
        if (s->rooms[i].used && s->rooms[i].id == room) {
            for (j = 0; j < GCSS_MAX_LOBBIES; j++) {
                if (s->lobbies[j].used && s->lobbies[j].id == s->rooms[i].lobby) {
                    return s->lobbies[j].name;
                }
            }
            break;
        }
    }
    return NULL;
}

gc_u32 gcs_snap_room_owner(const gcs_snap *s, gc_u32 room)
{
    int i;
    for (i = 0; room && i < GCSS_MAX_ROOMS; i++) {
        if (s->rooms[i].used && s->rooms[i].id == room) {
            return s->rooms[i].owner;
        }
    }
    return 0;
}

gc_u32 gcs_snap_room_status(const gcs_snap *s, gc_u32 room)
{
    int i;
    for (i = 0; room && i < GCSS_MAX_ROOMS; i++) {
        if (s->rooms[i].used && s->rooms[i].id == room) {
            return s->rooms[i].status;
        }
    }
    return 0;
}

const char *gcs_snap_user_of(const gcs_snap *s, gc_u32 uid)
{
    int i;
    for (i = 0; uid && i < GCSS_MAX_SESSIONS; i++) {
        if (s->s[i].used && s->s[i].logged_in && s->s[i].uid == uid) {
            return s->s[i].name;
        }
    }
    return NULL;
}

gc_u32 gcs_snap_game_class_of(const gcs_snap *s, const char *user)
{
    int i;
    for (i = 0; user && user[0] && i < GCSS_MAX_SESSIONS; i++) {
        if (s->s[i].used && s->s[i].logged_in && ieq(s->s[i].name, user)) {
            return s->s[i].game_class;
        }
    }
    return 0;
}
