/** @file gcs_update.h
 *
 *  PhantomOS updates: the newest build from GitHub for N-Gages with Linux.
 *
 *  A phone asks for /nglinux/index.txt through its bridge (System, Options,
 *  Update Linux). The server then asks GitHub whether the release changed,
 *  downloads it if so, and only then answers. What it has fetched is kept
 *  in a folder, which also answers while GitHub cannot be reached.
 *
 *  The release also has patches, from the systems of some builds before to
 *  the new one. A phone with one of these gets only the patch.
 *
 *  All of it is done by a child process: curl for the download, as the
 *  server itself has no TLS, then the archive is unpacked and checked. The
 *  server goes on with everything else meanwhile. POSIX only.
 *
 *  Copyright (c) 2026-2027, Michael Fitzmayer. All rights reserved.
 *  SPDX-License-Identifier: MIT
 *
 **/

#ifndef GCS_UPDATE_H
#define GCS_UPDATE_H

#include "gc_types.h"

#define GCS_UPDATE_URL "https://github.com/ngagesdk/PhantomOS/releases/download/continuous-integration/nglinux.zip"

struct gcs_native;
typedef struct gcs_update gcs_update;
typedef void (*gcs_update_log_fn)(void *ctx, int level, const char *line);

/** dir is created with the first request, nothing is fetched before that. */
gcs_update *gcs_update_create(const char *dir, const char *url, gcs_update_log_fn log, void *ctx);
/** Answer the phones that come through n; u must outlive the last message to n. */
void gcs_update_attach(gcs_update *u, struct gcs_native *n);
void gcs_update_poll(gcs_update *u, gc_u32 now);
void gcs_update_destroy(gcs_update *u);

#endif
