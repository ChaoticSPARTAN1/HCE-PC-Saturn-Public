#ifndef PORTAL_VISIBILITY_H
#define PORTAL_VISIBILITY_H
#include "source_camera_guard.h"
#include "hc/visibility.h"

typedef struct { uint32_t first,count; } PvRange;
typedef struct { int32_t x,y,z; } PvPoint;
typedef struct { uint16_t vertex[3]; } PvSurface;
/* Matches the separately probed packed transform ABI. */
typedef struct { unsigned int xy; int zc; } PvProjected;
typedef struct { int32_t xl,xh,yl,yh; } PvRect;
typedef struct { PvRange direct,subclusters,portals; } PvCluster;
typedef struct { int32_t bounds[6]; PvRange surfaces; } PvSubcluster;
typedef struct { uint16_t front,back; uint32_t flags; PvRange vertices; } PvPortal;
typedef struct {
    const HcVisibilityView *visibility;
    const HcCollisionWireView *collision;
    const PvSurface *surfaces;
    const PvCluster *clusters;
    const PvSubcluster *subclusters;
    const PvPortal *portals;
    const PvPoint *portal_vertices;
    const uint32_t *surface_indices;
    const uint16_t *portal_indices;
    uint32_t points,surface_count,cluster_count,subcluster_count,portal_count;
    uint32_t portal_vertex_count,surface_index_count,portal_index_count;
    int32_t bounds[6];
    const uint8_t *surface_pvs;
    size_t surface_pvs_bytes;
} PvWorld;
typedef struct {
    int32_t matrix[12],eye[3],pd,near_z;
    int32_t cx,cy,right,bottom;
    const PvProjected *projected;
    uint8_t special_texture_path;
} PvFrame;
typedef struct {
    uint8_t *pvs,*direct,*exceptions,*candidate,*queued,*window_valid,*portal_valid;
    uint8_t *union_scratch;
    size_t surface_bytes,cluster_bytes,portal_bytes,union_bytes;
    uint32_t *source_ids,*queue;
    size_t source_capacity,queue_capacity;
    PvRect *windows,*portal_rectangles;
    size_t window_capacity,portal_capacity;
} PvScratch;
typedef struct {
    uint32_t required,pvs_count,direct_count,exceptions,native_rejects;
    uint32_t portal_steps,subcluster_tests,subcluster_rejects,padding,radius;
    uint8_t conservative_pvs;
} PvStats;

/* Immutable compiled descriptors, opened immutable wire tables and disjoint
   naturally aligned buffers. Validate once before use. Optional surface PVS
   rows must be compared against every source membership at startup, using
   ceil(surface_count/8) disjoint scratch bytes. No frame heap/floats.
   Projected vertices must come from the probed native transform/profile. */
HcStatus pv_world_validate(const PvWorld *,uint8_t *scratch,size_t scratch_bytes);
/* Output mask/stats remain unchanged on error; scratch may change. Work-bound
   exhaustion copies complete PVS. Uncertain camera boxes fail NOT_READY. */
HcStatus pv_admit(const PvWorld *,const PvFrame *,PvScratch *,uint32_t max_portal_steps,
    uint32_t max_surface_tests,uint8_t *out,size_t out_bytes,PvStats *);
#endif
