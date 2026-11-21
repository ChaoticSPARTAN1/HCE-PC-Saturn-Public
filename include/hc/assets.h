#ifndef HC_ASSETS_H
#define HC_ASSETS_H
#include "hc/core.h"
typedef struct { const HcResource *resource; HcBytes package; HcHash expected_hash; HcHandle handle; HcBuffer output; } HcAssetsRequest;
/* Unimplemented operations leave all caller outputs and runtime state unchanged. */
HcStatus hc_assets_verify_manifest(HcRuntime *, const HcAssetsRequest *);
HcStatus hc_assets_open_package(HcRuntime *, const HcAssetsRequest *);
HcStatus hc_assets_resolve_graph(HcRuntime *, const HcAssetsRequest *);
HcStatus hc_assets_admit(HcRuntime *, const HcAssetsRequest *);
HcStatus hc_assets_decode(HcRuntime *, const HcAssetsRequest *);
HcStatus hc_assets_sample_animation(HcRuntime *, const HcAssetsRequest *);
HcStatus hc_assets_pose_attachments(HcRuntime *, const HcAssetsRequest *);
HcStatus hc_assets_select_sprite(HcRuntime *, const HcAssetsRequest *);
HcStatus hc_assets_retire(HcRuntime *, const HcAssetsRequest *);
#endif
