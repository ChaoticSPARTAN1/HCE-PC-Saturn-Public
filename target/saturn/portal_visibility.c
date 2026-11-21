#include "portal_visibility.h"
#include <limits.h>
#include <string.h>
#ifdef PV_PROFILE
extern void pv_profile_stage(unsigned int stage);
#define STAGE(n) pv_profile_stage(n)
#else
#define STAGE(n) ((void)0)
#endif

static uint32_t be32(const uint8_t *p) { return ((uint32_t)p[0]<<24)|((uint32_t)p[1]<<16)|((uint32_t)p[2]<<8)|p[3]; }
static int range_ok(PvRange r,uint32_t n) { return r.first<=n&&r.count<=n-r.first; }
static void setbit(uint8_t *p,uint32_t i) { p[i>>3]|=(uint8_t)(1u<<(i&7)); }
static int bit(const uint8_t *p,uint32_t i) { return (p[i>>3]>>(i&7))&1; }
static uint32_t countbits(const uint8_t *p,uint32_t n) {
    uint32_t i,result=0,bytes=(n+7u)/8u;
    for(i=0;i<bytes;++i) { uint32_t x=p[i];if(i+1u==bytes&&(n&7u)) x&=(1u<<(n&7u))-1u;x-=((x>>1)&85u);x=(x&51u)+((x>>2)&51u);result+=(x+(x>>4))&15u; }
    return result;
}
static int intersection(PvRect a,PvRect b,PvRect *out) {
    PvRect r={a.xl>b.xl?a.xl:b.xl,a.xh<b.xh?a.xh:b.xh,a.yl>b.yl?a.yl:b.yl,a.yh<b.yh?a.yh:b.yh};
    if(r.xl>r.xh||r.yl>r.yh) return 0;
    *out=r;return 1;
}
static int same_rect(PvRect a,PvRect b) { return a.xl==b.xl&&a.xh==b.xh&&a.yl==b.yl&&a.yh==b.yh; }
static int32_t floor16(int64_t value) { return (int32_t)(value/65536-(value<0&&value%65536!=0?1:0)); }
static int64_t floor32(int64_t value) { return value/INT64_C(4294967296)-(value<0&&value%INT64_C(4294967296)!=0?1:0); }
static PvPoint transform(const PvFrame *f,PvPoint p) {
    int32_t v[3];PvPoint out;unsigned i;
    for(i=0;i<3;++i) v[i]=floor16((int64_t)p.x*f->matrix[i]+(int64_t)p.y*f->matrix[3+i]+(int64_t)p.z*f->matrix[6+i])+f->matrix[9+i];
    out.x=v[0];out.y=v[1];out.z=v[2];
    return out;
}
/* Factor the eight source AABB corners before rounding, retaining exactly the
   same signed MAC sum and floor as eight independent point transforms. */
static void transform_box(const PvFrame *f,const int32_t box[6],PvPoint points[8]) {
    unsigned int axis,a,b,c;
    for(axis=0;axis<3;++axis) {
        int64_t base=(int64_t)box[0]*f->matrix[axis]+(int64_t)box[2]*f->matrix[3+axis]+(int64_t)box[4]*f->matrix[6+axis];
        int64_t dx=((int64_t)box[1]-box[0])*f->matrix[axis],dy=((int64_t)box[3]-box[2])*f->matrix[3+axis],dz=((int64_t)box[5]-box[4])*f->matrix[6+axis];
        for(a=0;a<2;++a) for(b=0;b<2;++b) for(c=0;c<2;++c) {
            int32_t v=floor16(base+(a?dx:0)+(b?dy:0)+(c?dz:0))+f->matrix[9+axis];
            PvPoint *p=points+a*4u+b*2u+c;
            if(axis==0) p->x=v;else if(axis==1) p->y=v;else p->z=v;
        }
    }
}
static int32_t quotient(int32_t pd,int32_t z) {
#ifdef __sh__
    *(volatile int32_t *)UINT32_C(0xffffff00)=z;
    *(volatile int32_t *)UINT32_C(0xffffff10)=pd>>16;
    *(volatile uint32_t *)UINT32_C(0xffffff14)=(uint32_t)pd<<16;
    return *(volatile int32_t *)UINT32_C(0xffffff14);
#else
    return (int32_t)((int64_t)pd*65536/z);
#endif
}
static int32_t clamp64(int64_t value,int32_t low,int32_t high) { return value<low?low:value>high?high:(int32_t)value; }

/* Inclusive rectangle of continuous source rays plus initial native rounding.
   Before-near or overflow-uncertain portals expand to the whole viewport. */
static int bounds(const PvFrame *f,const PvPoint *points,uint32_t n,const uint32_t error[3],uint32_t pad,PvRect full,PvRect *out) {
    uint32_t i;int all_behind=1;PvRect r={INT32_MAX,INT32_MIN,INT32_MAX,INT32_MIN};
    if(n<3) { *out=full;return 1; }
    for(i=0;i<n;++i) if((int64_t)points[i].z+error[2]>=0) all_behind=0;
    if(all_behind) return 0;
    for(i=0;i<n;++i) if((int64_t)points[i].z-error[2]<=f->near_z||(int64_t)points[i].z+error[2]>INT32_MAX) { *out=full;return 1; }
    for(i=0;i<n;++i) {
        int dz,sign;
        for(dz=-1;dz<=1;dz+=2) {
            int32_t q=quotient(f->pd,(int32_t)((int64_t)points[i].z+dz*(int64_t)error[2]));
            for(sign=-1;sign<=1;sign+=2) {
                int64_t x=f->cx+floor32(((int64_t)points[i].x+sign*(int64_t)error[0])*q);
                int64_t y=f->cy+floor32(((int64_t)points[i].y+sign*(int64_t)error[1])*q);
                int32_t xl=clamp64(x-pad,full.xl,full.xh+1),xh=clamp64(x+pad,full.xl-1,full.xh);
                int32_t yl=clamp64(y-pad,full.yl,full.yh+1),yh=clamp64(y+pad,full.yl-1,full.yh);
                if(xl<r.xl) r.xl=xl;
                if(xh>r.xh) r.xh=xh;
                if(yl<r.yl) r.yl=yl;
                if(yh>r.yh) r.yh=yh;
            }
        }
    }
    return intersection(r,full,out);
}

HcStatus pv_world_validate(const PvWorld *w,uint8_t *scratch,size_t scratch_bytes) {
    uint32_t i,j;
    if(!w||!w->visibility||!w->collision||!w->surfaces||!w->clusters||
       (!w->subclusters&&w->subcluster_count)||(!w->portals&&w->portal_count)||
       (!w->portal_vertices&&w->portal_vertex_count)||(!w->surface_indices&&w->surface_index_count)||
       (!w->portal_indices&&w->portal_index_count)||w->surface_count!=w->visibility->surfaces||
       w->cluster_count!=w->visibility->clusters||w->visibility->leaves!=w->collision->leaf_count||!w->points||w->points>65535) return HC_INVALID_ARGUMENT;
    for(i=0;i<w->surface_count;++i) for(j=0;j<3;++j) if(w->surfaces[i].vertex[j]>=w->points) return HC_INTEGRITY;
    for(i=0;i<w->surface_index_count;++i) if(w->surface_indices[i]>=w->surface_count) return HC_INTEGRITY;
    for(i=0;i<w->portal_index_count;++i) if(w->portal_indices[i]>=w->portal_count) return HC_INTEGRITY;
    for(i=0;i<w->subcluster_count;++i) {
        if(!range_ok(w->subclusters[i].surfaces,w->surface_index_count)) return HC_INTEGRITY;
        for(j=0;j<3;++j) if(w->subclusters[i].bounds[j*2]>w->subclusters[i].bounds[j*2+1]) return HC_INTEGRITY;
    }
    for(i=0;i<w->portal_count;++i) {
        const PvPortal *p=w->portals+i;
        if((p->front!=65535&&p->front>=w->cluster_count)||(p->back!=65535&&p->back>=w->cluster_count)||
           !range_ok(p->vertices,w->portal_vertex_count)||p->vertices.count>128) return HC_INTEGRITY;
    }
    for(i=0;i<w->cluster_count;++i) {
        const PvCluster *c=w->clusters+i;
        if(!range_ok(c->direct,w->surface_index_count)||!range_ok(c->subclusters,w->subcluster_count)||!range_ok(c->portals,w->portal_index_count)) return HC_INTEGRITY;
        for(j=0;j<c->portals.count;++j) {
            const PvPortal *p=w->portals+w->portal_indices[c->portals.first+j];
            if(p->front!=i&&p->back!=i) return HC_INTEGRITY;
        }
    }
    if(w->surface_pvs) {
        const HcVisibilityView *v=w->visibility;size_t row_bytes=((size_t)w->surface_count+7u)/8u;
        if(row_bytes>SIZE_MAX/w->cluster_count||w->surface_pvs_bytes!=row_bytes*w->cluster_count) return HC_INTEGRITY;
        if(!scratch||scratch_bytes<row_bytes) return HC_CAPACITY;
        for(i=0;i<w->cluster_count;++i) {
            memset(scratch,0,row_bytes);
            for(j=0;j<v->always_count;++j) setbit(scratch,be32(v->data+v->always_offset+j*4u));
            for(j=0;j<w->cluster_count;++j) if(be32(v->data+v->pvs_offset+(i*v->words+j/32u)*4u)&(UINT32_C(1)<<(j&31))) {
                uint32_t first=be32(v->data+v->csr_offset+j*8u),count=be32(v->data+v->csr_offset+j*8u+4u),k;
                for(k=0;k<count;++k) setbit(scratch,be32(v->data+v->member_offset+(first+k)*4u));
            }
            if(memcmp(scratch,w->surface_pvs+i*row_bytes,row_bytes)) return HC_INTEGRITY;
        }
    } else if(w->surface_pvs_bytes) return HC_INTEGRITY;
    return HC_OK;
}

static int32_t source_component(int64_t value) { return value<0?-(int32_t)((-value+8)/16):(int32_t)((value+8)/16); }
static unsigned path(const PvWorld *w,const PvFrame *f,uint32_t surface) {
    const PvSurface *p=w->surfaces+surface;
    unsigned a=(unsigned)f->projected[p->vertex[0]].zc&127u,b=(unsigned)f->projected[p->vertex[1]].zc&127u,c=(unsigned)f->projected[p->vertex[2]].zc&127u;
    if(a&b&c&47u) return 0;
    return f->special_texture_path||((a|b|c)&112u)?2u:1u;
}
static int triangle_visible(const PvWorld *w,const PvFrame *f,uint32_t surface,PvRect window) {
    const PvSurface *p=w->surfaces+surface;PvRect r={INT32_MAX,INT32_MIN,INT32_MAX,INT32_MIN};unsigned i;
    for(i=0;i<3;++i) {
        uint32_t xy=f->projected[p->vertex[i]].xy;
        int32_t x=(int32_t)(xy>>16),y=(int32_t)(xy&65535u);
        if(x&32768) x-=65536;
        if(y&32768) y-=65536;
        if(x<r.xl) r.xl=x;
        if(x>r.xh) r.xh=x;
        if(y<r.yl) r.yl=y;
        if(y>r.yh) r.yh=y;
    }
    return intersection(r,window,&r);
}
static HcStatus finish(const PvWorld *w,PvScratch *s,uint8_t *out,PvStats *stats,PvStats result,int fallback) {
    size_t bytes=((size_t)w->surface_count+7u)/8u;
    if(fallback) { memcpy(s->candidate,s->pvs,bytes);result.conservative_pvs=1; }
    result.required=countbits(s->candidate,w->surface_count);
    memcpy(out,s->candidate,bytes);*stats=result;return HC_OK;
}

HcStatus pv_admit(const PvWorld *w,const PvFrame *f,PvScratch *s,uint32_t max_steps,
    uint32_t max_tests,uint8_t *out,size_t out_bytes,PvStats *stats) {
    HcStatus status;HcCollisionPoint point;HcCollisionLocation location;HcVisibilityClusterSet set;
    uint32_t cluster,i,j,pvs_count,tests=0,head=0,tail=0,queued=0,errors[3],offset,padding;
    uint64_t residual,numerator,denominator;
    size_t surface_bytes,cluster_bytes,portal_bytes,union_bytes;
    PvStats result={0};PvRect full;
    STAGE(0);
    if(!w||!f||!s||!out||!stats||!max_steps||!max_tests||!f->projected||f->right<0||f->bottom<0||f->cx<0||f->cy<0||f->cx>f->right||f->cy>f->bottom||f->right>16384||f->bottom>16384) return HC_INVALID_ARGUMENT;
    surface_bytes=((size_t)w->surface_count+7u)/8u;cluster_bytes=((size_t)w->cluster_count+7u)/8u;portal_bytes=((size_t)w->portal_count+7u)/8u;
    status=hc_visibility_scratch_bytes(w->visibility,&union_bytes);if(status!=HC_OK) return status;
    if(out_bytes<surface_bytes||s->surface_bytes<surface_bytes||s->cluster_bytes<cluster_bytes||s->portal_bytes<portal_bytes||s->union_bytes<union_bytes||
       s->source_capacity<w->surface_count||s->queue_capacity<w->cluster_count||s->window_capacity<w->cluster_count||s->portal_capacity<w->portal_count||
       !s->pvs||!s->direct||!s->exceptions||!s->candidate||!s->queued||!s->window_valid||!s->portal_valid||!s->union_scratch||!s->source_ids||!s->queue||!s->windows||!s->portal_rectangles) return HC_CAPACITY;
    status=source_camera_radius(f->matrix,f->eye,&result.radius,&residual);if(status!=HC_OK) return status;
    status=source_projection_domain(f->matrix,w->bounds,f->pd,f->near_z);if(status!=HC_OK) return status;
    point.x=source_component(f->eye[0]);point.y=source_component(f->eye[2]);point.z=source_component(-(int64_t)f->eye[1]);
    status=source_camera_locate_box(w->collision,point,result.radius,&location);if(status!=HC_OK) return status;
    if(location.kind!=HC_COLLISION_LEAF) return HC_NOT_READY;
    status=hc_visibility_leaf_cluster(w->visibility,location.index,&cluster);if(status!=HC_OK) return status;if(cluster==65535) return HC_NOT_READY;
    set.clusters=&cluster;set.count=1;
    STAGE(1);
    if(w->surface_pvs) {
        memcpy(s->pvs,w->surface_pvs+cluster*surface_bytes,surface_bytes);pvs_count=countbits(s->pvs,w->surface_count);
    } else {
        status=hc_visibility_union(w->visibility,&set,1,s->union_scratch,s->union_bytes,s->source_ids,s->source_capacity,&pvs_count);if(status!=HC_OK) return status;
        memset(s->pvs,0,surface_bytes);for(i=0;i<pvs_count;++i) setbit(s->pvs,s->source_ids[i]);
    }
    result.pvs_count=pvs_count;
    memset(s->direct,0,surface_bytes);memset(s->exceptions,0,surface_bytes);memset(s->candidate,0,surface_bytes);
    memset(s->queued,0,cluster_bytes);memset(s->window_valid,0,cluster_bytes);memset(s->portal_valid,0,portal_bytes);
    for(i=0;i<w->visibility->always_count;++i) { uint32_t id=be32(w->visibility->data+w->visibility->always_offset+i*4u);setbit(s->exceptions,id);setbit(s->candidate,id); }
    result.exceptions=w->visibility->always_count;
    for(i=0;i<(w->surface_pvs?w->surface_count:pvs_count);++i) {
        uint32_t id=w->surface_pvs?i:s->source_ids[i];unsigned p;
        if(w->surface_pvs&&!bit(s->pvs,id)) continue;
        if(bit(s->exceptions,id)) continue;
        p=path(w,f,id);
        if(p==1) setbit(s->direct,id);
        else if(p==2) { setbit(s->exceptions,id);setbit(s->candidate,id);++result.exceptions; }
        else ++result.native_rejects;
    }
    STAGE(2);
    for(i=0;i<3;++i) {
        uint32_t sum=0;
        for(j=0;j<3;++j) { int32_t value=f->matrix[j*3+i];sum+=(uint32_t)(value<0?-value:value); }
        errors[i]=(sum+131071u)/131072u+1u;
    }
    if((int64_t)f->near_z+1<=errors[2]) return finish(w,s,out,stats,result,1);
    offset=(uint32_t)f->cx+512u;if((uint32_t)(f->right-f->cx)+512u>offset) offset=(uint32_t)(f->right-f->cx)+512u;
    if((uint32_t)f->cy+512u>offset) offset=(uint32_t)f->cy+512u;
    if((uint32_t)(f->bottom-f->cy)+512u>offset) offset=(uint32_t)(f->bottom-f->cy)+512u;
    offset+=2u;
    numerator=(uint64_t)f->pd*(errors[0]>errors[1]?errors[0]:errors[1])+(uint64_t)offset*errors[2]*65536u;
    denominator=((uint64_t)f->near_z+1u-errors[2])*65536u;padding=5u+(uint32_t)((numerator+denominator-1u)/denominator);result.padding=padding;
    if(padding>=(uint32_t)(f->right+1)||padding>=(uint32_t)(f->bottom+1)) return finish(w,s,out,stats,result,1);
    full.xl=-(int32_t)padding;full.xh=f->right+(int32_t)padding;full.yl=-(int32_t)padding;full.yh=f->bottom+(int32_t)padding;
    s->windows[cluster]=full;setbit(s->window_valid,cluster);setbit(s->queued,cluster);s->queue[tail++]=cluster;if(tail==w->cluster_count) tail=0;++queued;
    while(queued) {
        uint32_t current=s->queue[head++];const PvCluster *c=w->clusters+current;
        if(head==w->cluster_count) head=0;
        --queued;s->queued[current>>3]&=(uint8_t)~(1u<<(current&7));
        for(i=0;i<c->portals.count;++i) {
            uint32_t id=w->portal_indices[c->portals.first+i],other;const PvPortal *p=w->portals+id;PvRect bound,aperture;
            if(++result.portal_steps>max_steps) return finish(w,s,out,stats,result,1);
            if(!bit(s->portal_valid,id)) {
                PvPoint vertices[128];
                for(j=0;j<p->vertices.count;++j) vertices[j]=transform(f,w->portal_vertices[p->vertices.first+j]);
                if(!bounds(f,vertices,p->vertices.count,errors,padding,full,&bound)) { bound.xl=1;bound.xh=0;bound.yl=1;bound.yh=0; }
                s->portal_rectangles[id]=bound;setbit(s->portal_valid,id);
            }
            bound=s->portal_rectangles[id];if(bound.xl>bound.xh||bound.yl>bound.yh) continue;
            other=p->front==current?p->back:p->front;if(other==65535) continue;
            if(!(be32(w->visibility->data+w->visibility->pvs_offset+(cluster*w->visibility->words+other/32u)*4u)&(UINT32_C(1)<<(other&31)))) continue;
            if(!intersection(s->windows[current],bound,&aperture)) continue;
            if(bit(s->window_valid,other)) {
                PvRect old=s->windows[other];if(old.xl<aperture.xl) aperture.xl=old.xl;if(old.xh>aperture.xh) aperture.xh=old.xh;if(old.yl<aperture.yl) aperture.yl=old.yl;if(old.yh>aperture.yh) aperture.yh=old.yh;
                if(same_rect(old,aperture)) continue;
            }
            s->windows[other]=aperture;setbit(s->window_valid,other);
            if(!bit(s->queued,other)) { if(queued>=w->cluster_count) return finish(w,s,out,stats,result,1);s->queue[tail++]=other;if(tail==w->cluster_count) tail=0;++queued;setbit(s->queued,other); }
        }
    }
    STAGE(3);
    for(cluster=0;cluster<w->cluster_count;++cluster) if(bit(s->window_valid,cluster)) {
        const PvCluster *c=w->clusters+cluster;PvRect window=s->windows[cluster];uint32_t pass;
        for(pass=0;pass<=c->subclusters.count;++pass) {
            PvRange members=c->direct;
            if(pass) {
                const PvSubcluster *sub=w->subclusters+c->subclusters.first+pass-1u;PvPoint vertices[8];PvRect bound;uint32_t error[3]={1,1,1};
                ++result.subcluster_tests;
                transform_box(f,sub->bounds,vertices);
                if(!bounds(f,vertices,8,error,padding,full,&bound)||!intersection(bound,window,&bound)) { ++result.subcluster_rejects;continue; }
                members=sub->surfaces;
            }
            for(i=0;i<members.count;++i) {
                uint32_t id=w->surface_indices[members.first+i];
                if(++tests>max_tests) return finish(w,s,out,stats,result,1);
                if(!bit(s->direct,id)||bit(s->candidate,id)) continue;
                if(triangle_visible(w,f,id,window)) { setbit(s->candidate,id);++result.direct_count; }
            }
        }
    }
    STAGE(4);
    return finish(w,s,out,stats,result,0);
}
