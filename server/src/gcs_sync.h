#ifndef GCS_SYNC_H
#define GCS_SYNC_H

#include "gc_types.h"

struct gcs_accounts;
typedef struct gcs_sync gcs_sync;
typedef void (*gcs_sync_log_fn)(void *ctx, int level, const char *line);

/* Optional loopback-only service. The storage directory must already exist. */
gcs_sync *gcs_sync_create(unsigned port, const char *directory, struct gcs_accounts *accounts, gcs_sync_log_fn log,
                          void *ctx);
void gcs_sync_poll(gcs_sync *s, gc_u32 now);
void gcs_sync_destroy(gcs_sync *s);

#endif
