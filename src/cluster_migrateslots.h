#ifndef __CLUSTER_MIGRATESLOTS_H
#define __CLUSTER_MIGRATESLOTS_H

#include "server.h"
#include "cluster.h"
#include "cluster_legacy.h"

/* Forward declaration to allow use as an argument below */
typedef struct slotMigrationJob slotMigrationJob;

bool isImportSlotMigrationJob(slotMigrationJob *job);
void clusterHandleSlotMigrationClientClose(slotMigrationJob *job);
void clusterHandleSlotMigrationClientOOM(slotMigrationJob *job);
void clusterFeedSlotExportJobs(int dbid, robj **argv, int argc, int slot);
bool clusterIsSlotImporting(int slot);
bool clusterIsSlotExporting(int slot);
bool clusterIsAnySlotImporting(void);
bool clusterIsAnySlotExporting(void);
void clusterMarkImportingSlotsInDb(serverDb *db);
bool clusterSlotMigrationShouldInstallWriteHandler(client *c);
void initClusterSlotMigrationJobList(void);
void clusterSlotMigrationCron(void);
void clusterCommandMigrateSlots(client *c);
void clusterCommandSyncSlots(client *c);
void clusterCommandGetSlotMigrations(client *c);
void clusterCommandCancelSlotMigrations(client *c);
void backgroundSlotMigrationDoneHandler(int exitcode, int bysignal);
void clusterUpdateSlotExportsOnOwnershipChange(void);
void clusterUpdateSlotImportsOnOwnershipChange(void);
void clusterHandleFlushDuringSlotMigration(void);
size_t clusterGetTotalSlotExportBufferMemory(void);
bool clusterSlotFailoverGranted(int slot, clusterNode *sender);
int clusterCheckDurableExportSlotClaim(int slot, clusterNode *sender, uint64_t senderConfigEpoch);
void clusterFailAllSlotExportsWithMessage(char *message);
void clusterHandleSlotMigrationErrorResponse(slotMigrationJob *job);
void killSlotMigrationChild(void);
void clusterCleanSlotImportsOnPromotion(void);
void clusterCleanSlotImportsBeforeLoad(void);
void clusterCleanSlotImportsAfterLoad(void);
int clusterRDBSaveSlotImports(rio *rdb, int rdbver);
int clusterRDBLoadSlotImport(rio *rdb, serverDb **dbarray);
int clusterRDBLoadSlotImportPrepare(rio *rdb, serverDb **dbarray);
int clusterRDBLoadSlotExportPrepare(rio *rdb);
int clusterAOFSaveSlotImports(rio *aof);
bool clusterSlotMigrationNeedsAofFsync(void);
bool clusterSlotMigrationNeedsReplicaAck(void);
bool clusterSlotMigrationBlocksDisablingAof(void);
bool clusterHasOpenDurableHandover(void);
bool clusterSlotMigrationBlocksManualFailover(void);
bool clusterSlotMigrationOverlapsSlot(int slot);
bool clusterIsSlotPreservedByMigration(int slot);
bool clusterIsSlotDurableExporting(int slot);
bool clusterShouldDeferFullShardReplicaMigration(clusterNode *new_primary);
void clusterMaskOmittedSlots(unsigned char *bitmap, bool is_failover_auth_req);
bool clusterGetAdvertisedHiddenSlots(unsigned char *bitmap_out, uint64_t *claim_epoch_out);
int clusterGetSlotHandoverClientAction(int slot);
bool clusterIsSlotImportControlCommand(client *c);
void clusterHandleSlotMigrationResolve(clusterNode *sender, const clusterMsgDataSlotMigrationResolve *req);
void clusterHandleSlotMigrationResolveReply(clusterNode *sender, const clusterMsgDataSlotMigrationResolveReply *reply);
void clusterResetSlotMigrationsOnClusterReset(int hard);
void clusterGetDurableHandoverStats(long long *source_prepared_out, long long *target_prepared_out);

#endif /* __CLUSTER_MIGRATESLOTS_H */
