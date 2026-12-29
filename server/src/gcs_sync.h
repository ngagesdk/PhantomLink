#ifndef GCS_SYNC_H
#define GCS_SYNC_H

#include "gc_types.h"
#include <stddef.h>

struct gcs_accounts;
struct gcs_native;
typedef struct gcs_sync gcs_sync;
typedef void (*gcs_sync_log_fn)(void *ctx, int level, const char *line);
typedef void (*gcs_sync_save_fn)(void *ctx, const char *account, const unsigned char *data, size_t len, long modified);

/* Optional loopback-only service. The storage directory must already exist. */
gcs_sync *gcs_sync_create(unsigned port, const char *directory, struct gcs_accounts *accounts, gcs_sync_log_fn log,
                          void *ctx);
/* Register an observer and replay existing saves for known accounts. */
void gcs_sync_set_save_listener(gcs_sync *s, gcs_sync_save_fn fn, void *ctx);
/* Also answer requests that come through a bridge's tunnel (gcs_native.h,
 * GCSN_SYNC_PORT), for clients without TLS. s must outlive the last message to n. */
void gcs_sync_attach(gcs_sync *s, struct gcs_native *n);
void gcs_sync_poll(gcs_sync *s, gc_u32 now);
void gcs_sync_destroy(gcs_sync *s);

#endif
