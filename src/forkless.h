#ifndef __FORKLESS_H__
#define __FORKLESS_H__

#include "server.h"

#define FORKLESS_SAVE_FILE_ITER_NAME "forkless_save_file"
#define FORKLESS_SOCKET_ITER_NAME "forkless_socket"

/* Why a forkless save or sync can't be used and falls back to fork. */
typedef enum {
    FORKLESS_FALLBACK_NONE = 0,
    /* Server-wide reasons, the same for every save and sync. */
    FORKLESS_FALLBACK_MODULE,
    FORKLESS_FALLBACK_SLOT_IMPORT,
    /* Per-sync reasons, which depend on the replicas being synced. */
    FORKLESS_FALLBACK_EXCLUDE_DATA,
    FORKLESS_FALLBACK_MISSING_INBAND_REPL,
    FORKLESS_FALLBACK_COMPRESSION,
} forklessFallbackReason;

int forklessSaveToDisk(const char *filename);
int forklessSaveToSockets(int req, int rdbver);
forklessFallbackReason forklessSaveFallbackReason(void);
forklessFallbackReason forklessSyncFallbackReason(int socket_target, int req, int mincapa, compressionAlgo compr);
void forklessSaveCancel(void);
void forklessSaveCancelReplicaSync(void);
int isForklessSaveInProgress(void);
sds forkless_catInfo(sds info);
sds forkless_catDebugInfo(sds info);
int forklessIteratorOwnsIncomingReplication(void);
void retireForklessManagedReplica(client *c);

#endif
