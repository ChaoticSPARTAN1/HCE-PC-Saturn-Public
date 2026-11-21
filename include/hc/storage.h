#ifndef HC_STORAGE_H
#define HC_STORAGE_H
#include "hc/core.h"
typedef struct { const char *relative_id; HcBytes source; HcBuffer destination; HcHash expected_hash; HcHandle request; } HcStorageRequest;
/* Unimplemented operations leave all caller outputs and runtime state unchanged. */
HcStatus hc_storage_mount(HcRuntime *, const HcStorageRequest *);
HcStatus hc_storage_read_sectors(HcRuntime *, const HcStorageRequest *);
HcStatus hc_storage_arbitrate(HcRuntime *, const HcStorageRequest *);
HcStatus hc_storage_cancel(HcRuntime *, const HcStorageRequest *);
HcStatus hc_storage_load_profile(HcRuntime *, const HcStorageRequest *);
HcStatus hc_storage_save_profile(HcRuntime *, const HcStorageRequest *);
HcStatus hc_storage_flush(HcRuntime *, const HcStorageRequest *);
HcStatus hc_storage_validate_disc_identity(HcRuntime *, const HcStorageRequest *);
#endif
