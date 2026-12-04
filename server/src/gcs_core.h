/** @file gcs_core.h
 *
 *  GameComms endpoint server - session manager core.
 *
 *  The core is transport independent: the network layer hands it
 *  connections and received bytes and the core answers through the
 *  write callback.  This keeps all matchmaking, slot assignment,
 *  routing and timeout logic unit-testable without sockets.
 *
 *  Copyright (c) 2023-2026, Michael Fitzmayer. All rights reserved.
 *  SPDX-License-Identifier: MIT
 *
 **/

#ifndef GCS_CORE_H
#define GCS_CORE_H

#include "gc_link.h"
#include "gc_msg.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gcs_core gcs_core;
typedef struct gcs_peer gcs_peer;
typedef struct gcs_session gcs_session;

#define GCS_CONN_ADDR_MAX 64 /* >= NI_MAXHOST numeric form incl. IPv6 zone */

/** A transport connection owned by the network layer. */
typedef struct gcs_conn
{
    void *net;      /* network layer handle */
    gcs_peer *peer; /* maintained by the core */
    /** Source address of the transport (NUL terminated, may be empty).
     *  Used to decide whether a connection may take over a link that is
     *  still attached elsewhere; leave it zeroed if unknown. */
    char addr[GCS_CONN_ADDR_MAX];
} gcs_conn;
#define GCS_CONN_HAS_ADDR 1

typedef struct
{
    char server_name[GC_MAX_NAME + 1];
    char access_key[GC_MAX_NAME + 1]; /* empty: no key required */
    char arena_accounts[256];         /* shared accounts of retail Arena games (PPP mode); empty: memory only */
    char rifts_data[256];             /* Rifts: Promise of Power game server data; empty: memory only */
    char habbo_data[256];             /* Habbo Console friends and messages (Habbo Islands); empty: memory only */
    char pk_data[256];                /* Pocket Kingdom: kingdoms, Global Auction, waiting chat; empty: memory only */
    char scores_data[256];            /* SegaChat leaderboards (Ashen), skill points (Worms World Party); empty: memory only */
    char www_root[256];               /* Arena device pages (news, support, lists); empty: built-in placeholders */
    char pk_web_root[256];            /* Pocket Kingdom website assets and data.json output; empty: disabled */
    char roster_data[256];            /* SegaChat friends, friend requests, offline messages; empty: memory only */
    char tournaments[256];            /* the operator's tournament list (gcs_tourney.h); empty or missing: none */
    char tournament_data[256];        /* tournament standings and activities; empty: memory only */
    char ssx_data[256];               /* SSX Out of Bounds shadows and careers; empty: memory only */
    char ssx_billing_dll[256];        /* PhantomLink's abtesrv.dll for SSX (dll/ssx); empty: none */
    int max_peers;
    int max_sessions;
    gc_u32 link_grace_ms;    /* keep a silent peer's link for resumption */
    gc_u32 reserve_ms;       /* keep a lost client's slot for rejoin      */
    gc_u32 pending_ms;       /* how long a JOIN may wait for confirmation */
    int max_outq;            /* queued messages per peer before dropping  */
    int log_level;           /* 0 errors .. 3 debug                       */
    gc_u32 hello_timeout_ms; /* drop connections without link handshake */
    int max_auth_failures;   /* bad access keys per connection          */
} gcs_config;

typedef struct
{
    /** write bytes to the connection */
    void (*write)(void *ctx, gcs_conn *conn, const gc_u8 *data, size_t len);
    /** the core wants this connection closed */
    void (*close)(void *ctx, gcs_conn *conn);
    /** log line */
    void (*log)(void *ctx, int level, const char *line);
} gcs_io;

void gcs_default_config(gcs_config *cfg);

gcs_core *gcs_core_create(const gcs_config *cfg, const gcs_io *io, void *io_ctx, gc_u32 seed);

/** Optional source of unpredictable 32-bit values (e.g. the OS CSPRNG)
 *  for session identifiers.  Without it the core falls back to a
 *  deterministic generator seeded from gcs_core_create(), which is fine
 *  for tests but makes session ids predictable. */
typedef gc_u32 (*gcs_random_fn)(void *ctx);
void gcs_core_set_random(gcs_core *core, gcs_random_fn fn, void *ctx);
#define GCS_HAVE_SET_RANDOM 1
void gcs_core_destroy(gcs_core *core);

/** A new transport connection was accepted. */
void gcs_core_conn_open(gcs_core *core, gcs_conn *conn, gc_u32 now);
/** Bytes were received on a connection. */
void gcs_core_conn_input(gcs_core *core, gcs_conn *conn, const gc_u8 *data, size_t len, gc_u32 now);
/** The transport connection is gone; the conn struct may be freed after
 *  this call returns. */
void gcs_core_conn_closed(gcs_core *core, gcs_conn *conn, gc_u32 now);
/** Timers. Call regularly (e.g. every 50-100 ms). */
void gcs_core_poll(gcs_core *core, gc_u32 now);

/* ---- introspection (tests, status output) ---- */

typedef struct
{
    int peers;
    int peers_attached;
    int sessions;
    gc_u32 msgs_routed;
    gc_u32 msgs_dropped;
    gc_u32 resumes;
} gcs_stats;

void gcs_core_stats(const gcs_core *core, gcs_stats *st);
/** The module serving tunnelled retail Arena games (gcs_native.h). */
struct gcs_native *gcs_core_native(gcs_core *core);

/** Direct Arena clients (gcs_direct.h, N-Gages on GPRS): gcs_native's
 *  output for a key that owns() claims goes to send() instead of a bridge
 *  peer.  NULL removes the hook. */
typedef struct
{
    int (*owns)(void *ctx, void *key);
    void (*send)(void *ctx, void *key, const gc_u8 *data, size_t len);
} gcs_direct_hook;
void gcs_core_set_direct(gcs_core *core, const gcs_direct_hook *hook, void *ctx);
/** Writes a human readable status dump via the log callback. */
void gcs_core_dump(gcs_core *core);

#ifdef __cplusplus
}
#endif

#endif /* GCS_CORE_H */
