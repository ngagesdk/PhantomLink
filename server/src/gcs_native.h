/** @file gcs_native.h
 *
 *  N-Gage Arena back ends in their native protocols, for retail games in
 *  PPP mode and for direct clients over GPRS (gcs_direct.h; docs/ARENA.md).
 *
 *  The bridges terminate the game's TCP/IP traffic (gc_ppp, gc_ip) and
 *  tunnel each TCP connection and UDP datagram to the server in GCN
 *  messages (gc_net.h).  This module is the other end of those tunnels:
 *
 *   - TCP 80: the Community web service (SOAP over HTTP 1.1): login with
 *     the shared accounts (gcs_accounts.h: created on the first login,
 *     bound to the N-Gage's IMEI, the same for every game), the account
 *     and alert operations with per user profile data, the device pages
 *     (profile view, rankings, tournaments, activities and games generated
 *     by gcs_pages.h, other *_x.jsp lists empty, other pages a themed fallback),
 *     and the builds of PhantomOS (gcs_update.h),
 *   - TCP 5222: SegaChat (Jabber): jabber:iq:auth checked against the
 *     same accounts, friends (roster, friend requests, presence with the
 *     Play Now ext_pres data, gcs_roster.h), messages between users (kept
 *     while the receiver is offline) and the score service of games with
 *     online leaderboards (reporter@ / retrieval@ngage-auth, gcs_scores.h),
 *   - UDP 9090: the SNAP lobby and game room service (gcs_snap.h) with
 *     the game servers behind it (Rifts: Promise of Power, gcs_rifts.h);
 *     other datagrams are logged,
 *   - TCP 8080: not Arena, the Habbo Console of Habbo Islands
 *     (gcs_habbo.h), with the same accounts,
 *   - TCP 9843: Pocket Kingdom save sync (gcs_sync.h), only if enabled.
 *
 *  It replaces tools/arena/arena_native.py.  Transport independent like
 *  gcs_core and gcs_arena: the core passes GCN messages in and sends the
 *  answers to the peer identified by key.
 *
 *  Copyright (c) 2023-2027, Michael Fitzmayer. All rights reserved.
 *  SPDX-License-Identifier: MIT
 *
 **/

#ifndef GCS_NATIVE_H
#define GCS_NATIVE_H

#include "gc_net.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gcs_native gcs_native;

typedef struct
{
    /** send one GCN message to the peer identified by key */
    void (*send)(void *ctx, void *key, const gc_u8 *data, size_t len);
    /** log line (level 0 errors .. 3 debug) */
    void (*log)(void *ctx, int level, const char *line);
} gcs_native_io;

#define GCSN_MAX_CONNS   256   /* tunnelled TCP connections, all peers */
#define GCSN_UDP_PARTS   16    /* datagrams being put together from parts */
#define GCSN_MAX_REQUEST 16384 /* one HTTP request / pending XMPP input */
#define GCSN_SYNC_PORT   9843  /* save sync in the tunnel, whatever sync_port is */
#define GCSN_SYNC_CONNS  16    /* its connections, all peers */
#define GCSN_SYNC_PEER   2     /* and those of one peer */
#define GCSN_SYNC_MS     30000 /* until a request and its answer have to be done */
#define GCSN_UPDATES_MS  20000 /* a phone waits at most this long for a look at GitHub; it gives up after 30 s */

/** accounts_file: where the shared Arena accounts and their profile data
 *  are kept (gcs_accounts.h); rifts_file: the Rifts game server's data
 *  (gcs_rifts.h); habbo_file: Habbo Console friends and messages
 *  (gcs_habbo.h); scores_file: the leaderboards (gcs_scores.h); pk_file:
 *  Pocket Kingdom's kingdoms and Global Auction (gcs_pk.h).
 *  NULL or "": memory only. */
gcs_native *gcs_native_create(const gcs_native_io *io, void *ctx, const char *accounts_file, const char *rifts_file,
                              const char *habbo_file, const char *scores_file, const char *pk_file);
void gcs_native_destroy(gcs_native *n);
/** Folder of the Arena device pages (news, support, lists): a request for
 *  /n-gage/... is answered with DIR/<game class>/n-gage/... when it exists
 *  (game class: of the user's SNAP login), else DIR/n-gage/..., else the
 *  built-in placeholder. NULL or "": placeholders only. */
void gcs_native_set_www_root(gcs_native *n, const char *dir);
/** Enable the Pocket Kingdom website and public JSON under /pk/
 *  using assets from dir and writing generated data.json there; NULL or empty
 *  disables it. */
void gcs_native_set_pk_web_root(gcs_native *n, const char *dir);
/** Resolve live Pocket Kingdom area IDs to UTF-8 names; NULL or empty means unknown.
 *  The callback and context must remain valid until replaced or the native server is destroyed. */
void gcs_native_set_pk_area_lookup(gcs_native *n, const char *(*lookup)(void *ctx, int area), void *ctx);

/** What answers connections to GCSN_SYNC_PORT. */
typedef struct
{
    /** a new connection; NULL refuses it */
    void *(*open)(void *ctx);
    /** bytes of the request: 0 more are needed, 1 *answer is to be sent (valid
     *  until close), below 0 an error */
    int (*input)(void *ctx, void *call, const gc_u8 *data, size_t len, const gc_u8 **answer, size_t *answer_len);
    void (*close)(void *ctx, void *call);
} gcs_native_sync;
/** Without this call the port is refused. */
void gcs_native_set_sync(gcs_native *n, const gcs_native_sync *hooks, void *ctx);

/** Where the builds of PhantomOS come from, see gcs_update.h. */
typedef struct
{
    /** a phone asks which build is the newest */
    void (*look)(void *ctx);
    /** not known yet: the phone waits, GCSN_UPDATES_MS at most */
    int (*busy)(void *ctx);
} gcs_native_updates;
/** Answer /nglinux/... from dir; a file in www_root comes first. */
void gcs_native_set_updates(gcs_native *n, const char *dir, const gcs_native_updates *hooks, void *ctx);

/** A GCN message from a registered peer (key: the core's peer). */
void gcs_native_input(gcs_native *n, void *key, const gc_u8 *data, size_t len);
/** The peer is gone: drop its connections. */
void gcs_native_peer_gone(gcs_native *n, void *key);
/** Timers (SNAP retransmissions); now in milliseconds. */
void gcs_native_poll(gcs_native *n, gc_u32 now);

typedef struct
{
    int conns;
    int users;
    gc_u32 http_requests;
    gc_u32 xmpp_logins;
    gc_u32 udp_datagrams;
    gc_u32 score_reports; /* SegaChat score reports (gcs_scores.h) */
    gc_u32 score_queries; /* SegaChat leaderboard queries */
    gc_u32 chat_messages; /* SegaChat messages between users */
} gcs_native_stats;
void gcs_native_get_stats(const gcs_native *n, gcs_native_stats *st);

/** SSX Out of Bounds (gcs_ssx.h): data_file keeps uploaded shadows and
 *  careers (NULL or "": memory only), billing_dll is PhantomLink's
 *  abtesrv.dll that games get (dll/ssx; NULL or "": none).  Returns -1
 *  when out of memory. */
int gcs_native_set_ssx(gcs_native *n, const char *data_file, const char *billing_dll);
struct gcs_ssx *gcs_native_ssx(gcs_native *n);
/** Random source for keys (SSX's RSA key and session IVs). */
typedef gc_u32 (*gcs_random_u32)(void *ctx);
void gcs_native_set_random(gcs_native *n, gcs_random_u32 fn, void *ctx);

/** The shared account store (gcs_accounts.h). */
struct gcs_accounts *gcs_native_accounts(gcs_native *n);
/** The SNAP game server (gcs_snap.h) and the Rifts game server (gcs_rifts.h). */
struct gcs_snap *gcs_native_snap(gcs_native *n);
struct gcs_rifts *gcs_native_rifts(gcs_native *n);
/** The Habbo Console back end (gcs_habbo.h). */
struct gcs_habbo *gcs_native_habbo(gcs_native *n);
/** The Pocket Kingdom game server (gcs_pk.h). */
struct gcs_pk *gcs_native_pk(gcs_native *n);

/** SegaChat friends, requests and offline messages (gcs_roster.h):
 *  file NULL or "" keeps them in memory only.  Call before the first
 *  client; returns -1 when out of memory. */
int gcs_native_set_roster_file(gcs_native *n, const char *file);
struct gcs_roster *gcs_native_roster(gcs_native *n);

/** Tournaments (gcs_tourney.h): the operator's list and the standings
 *  file (NULL or "": none / memory only).  Call before the first client;
 *  returns -1 when out of memory. */
int gcs_native_set_tournament_files(gcs_native *n, const char *defs_file, const char *data_file);
struct gcs_tourney *gcs_native_tourney(gcs_native *n);

/** The SegaChat leaderboards (gcs_scores.h). */
struct gcs_scores *gcs_native_scores(gcs_native *n);

#ifdef __cplusplus
}
#endif

#endif /* GCS_NATIVE_H */
