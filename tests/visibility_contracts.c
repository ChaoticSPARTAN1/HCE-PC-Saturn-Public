#include "hc/visibility.h"
#include "hc/map_bank.h"
#include <assert.h>
#include <string.h>
static void put(uint8_t *p,uint32_t n) { p[0]=(uint8_t)(n>>24); p[1]=(uint8_t)(n>>16); p[2]=(uint8_t)(n>>8); p[3]=(uint8_t)n; }
static void put16(uint8_t *p,uint16_t n) { p[0]=(uint8_t)(n>>8); p[1]=(uint8_t)n; }
static void fixture(uint8_t *p) {
    const uint32_t header[]={1,7,3,6,4,1,6,64,80,96,128,164,160,1};
    const uint32_t members[]={0,2,1,2,3,4};
    unsigned i;
    memset(p,0,164); memcpy(p,"HCV1",4);
    for(i=0;i<14;++i) put(p+4+i*4,header[i]);
    put(p+64,3); put(p+68,2); put(p+72,5);
    p[83]=1; p[85]=2; p[86]=255; p[87]=255;
    for(i=0;i<3;++i) { put(p+96+i*8,i*2); put(p+100+i*8,2); }
    for(i=0;i<6;++i) put(p+128+i*4,members[i]);
    put(p+160,5);
}
int main(void) {
    uint8_t bytes[164],copy[164],scratch[4];
    HcVisibilityView view,sentinel,before;
    HcVisibilityLimits limits={164,3,6,4,6};
    uint32_t a[]={0,2},b[]={1},ids[6],required=99,cluster=99;
    HcVisibilityClusterSet sets[]={{a,1},{b,1}};
    size_t need=99,i;
    const struct { size_t at; uint32_t value; } invalid[]={
        {4,2},{12,0},{24,2},{32,65},{36,64},{40,80},{44,96},{48,163},
        {60,1},{64,2},{64,11},{76,1},{96,1},{100,7},{104,1},
        {128,6},{128,1},{132,0},{148,3},{160,0},{160,6},{84,0x0003ffff}
    };
    fixture(bytes); memset(&sentinel,0x55,sizeof(sentinel));
    view=sentinel;
    assert(hc_visibility_open(bytes,sizeof(bytes),&limits,scratch,1,&view)==HC_OK);
    assert(view.bsp==7 && view.clusters==3 && view.always_count==1);
    assert(hc_visibility_scratch_bytes(&view,&need)==HC_OK && need==2);
    assert(hc_visibility_leaf_cluster(&view,3,&cluster)==HC_OK && cluster==65535);
    assert(hc_visibility_leaf_cluster(&view,4,&cluster)==HC_INVALID_ARGUMENT && cluster==65535);
    for(i=0;i<sizeof(invalid)/sizeof(invalid[0]);++i) {
        memcpy(copy,bytes,sizeof(copy)); put(copy+invalid[i].at,invalid[i].value); before=sentinel;
        assert(hc_visibility_open(copy,sizeof(copy),&limits,scratch,sizeof(scratch),&before)!=HC_OK);
        assert(!memcmp(&before,&sentinel,sizeof(before)));
    }
    before=sentinel;
    assert(hc_visibility_open(bytes,sizeof(bytes),&limits,scratch,0,&before)==HC_CAPACITY);
    assert(!memcmp(&before,&sentinel,sizeof(before)));
    --limits.memberships;
    assert(hc_visibility_open(bytes,sizeof(bytes),&limits,scratch,1,&before)==HC_CAPACITY);
    ++limits.memberships;
    assert(hc_visibility_open(bytes,sizeof(bytes),&limits,bytes,1,&before)==HC_INVALID_ARGUMENT);
    assert(hc_visibility_union(&view,sets,1,scratch,2,ids,6,&required)==HC_OK && required==4);
    assert(ids[0]==0 && ids[1]==1 && ids[2]==2 && ids[3]==5);
    a[0]=1;
    assert(hc_visibility_union(&view,sets,1,scratch,2,ids,6,&required)==HC_OK && required==3);
    assert(ids[0]==1 && ids[1]==2 && ids[2]==5); /* Asymmetry preserved. */
    a[0]=2;
    assert(hc_visibility_union(&view,sets,2,scratch,2,ids,6,&required)==HC_OK && required==6);
    for(i=0;i<6;++i) assert(ids[i]==i);
    a[0]=0; sets[0].count=2;
    assert(hc_visibility_union(&view,sets,1,scratch,2,ids,6,&required)==HC_OK && required==6);
    for(i=0;i<6;++i) ids[i]=77;
    assert(hc_visibility_union(&view,sets,1,scratch,2,ids,5,&required)==HC_CAPACITY && required==6);
    for(i=0;i<6;++i) assert(ids[i]==77);
    required=99; a[1]=3;
    assert(hc_visibility_union(&view,sets,1,scratch,2,ids,6,&required)==HC_INVALID_ARGUMENT && required==99);
    a[1]=2;
    assert(hc_visibility_union(&view,sets,1,scratch,1,ids,6,&required)==HC_CAPACITY && required==99);
    assert(hc_visibility_union(&view,sets,1,(uint8_t *)ids,sizeof(ids),ids,6,&required)==HC_INVALID_ARGUMENT);
    assert(hc_visibility_union(&view,sets,1,scratch,2,NULL,0,&required)==HC_CAPACITY && required==6);

    memcpy(copy,bytes,sizeof(copy));
    memcpy(copy,"HCV2",4); put(copy+4,2); put(copy+48,146); put(copy+52,144);
    memset(copy+80,0,16); copy[81]=1; copy[82]=2; copy[83]=255;
    memset(copy+128,0,36); copy[131]=2; copy[133]=1; copy[135]=2;
    copy[137]=3; copy[139]=4; copy[145]=5;
    assert(hc_visibility_open(copy,146,&limits,scratch,1,&view)==HC_OK);
    assert(hc_visibility_leaf_cluster(&view,3,&cluster)==HC_OK && cluster==65535);
    assert(hc_visibility_cluster_mask(&view,0,scratch,1)==HC_OK && scratch[0]==0x27);
    assert(hc_visibility_union(&view,sets,1,scratch,2,ids,6,&required)==HC_OK && required==6);
    for(i=0;i<6;++i) assert(ids[i]==i);
    copy[145]=6;
    assert(hc_visibility_open(copy,146,&limits,scratch,1,&view)==HC_INTEGRITY);
    copy[145]=5; copy[83]=3;
    assert(hc_visibility_open(copy,146,&limits,scratch,1,&view)==HC_INTEGRITY);

    /* Explicit cluster-bitset surface mask (HCV1 and HCV2). */
    assert(hc_visibility_open(bytes,sizeof(bytes),&limits,scratch,1,&view)==HC_OK);
    {
        uint8_t cbits = 0x00u; /* empty cluster set -> only unowned surface 5 */
        assert(hc_visibility_clusters_mask(&view,&cbits,1,scratch,1)==HC_OK && scratch[0]==0x20u);
        cbits = 0x01u; /* cluster 0 -> surfaces 0,2 + always 5 = 0x25 */
        assert(hc_visibility_clusters_mask(&view,&cbits,1,scratch,1)==HC_OK && scratch[0]==0x25u);
        cbits = 0x05u; /* clusters 0,2 -> surfaces 0,2,3,4 + always 5 = 0x3d */
        assert(hc_visibility_clusters_mask(&view,&cbits,1,scratch,1)==HC_OK && scratch[0]==0x3du);
        assert(hc_visibility_clusters_mask(&view,&cbits,0,scratch,1)==HC_CAPACITY);
        assert(hc_visibility_clusters_mask(&view,&cbits,1,scratch,0)==HC_CAPACITY);
        assert(hc_visibility_clusters_mask(&view,scratch,1,scratch,1)==HC_INVALID_ARGUMENT);
    }
    copy[83]=255;
    assert(hc_visibility_open(copy,146,&limits,scratch,1,&view)==HC_OK);
    {
        uint8_t cbits = 0x02u; /* cluster 1 -> surfaces 1,2 + always 5 = 0x26 */
        assert(hc_visibility_clusters_mask(&view,&cbits,1,scratch,1)==HC_OK && scratch[0]==0x26u);
    }

    /* HCPT v1 cluster portals validation contract. */
    {
        /* 2 clusters, 1 portal, 2 portal_indices, 3 vertices = 28 + 8 + 8 + 4 + 18 = 66 bytes */
        uint8_t pbuf[66];
        HcMapEntry pentry = {HC_MAP_PORTALS, 0, 0, 1, 2048, sizeof(pbuf), 0, {0}};
        HcMapPortals portals = {0};
        memset(pbuf, 0, sizeof(pbuf));
        memcpy(pbuf, "HCPT", 4);
        put(pbuf + 4, 1);   /* version */
        put(pbuf + 8, 0);   /* bsp */
        put(pbuf + 12, 2);  /* cluster_count */
        put(pbuf + 16, 1);  /* portal_count */
        put(pbuf + 20, 3);  /* vertex_count */
        put(pbuf + 24, 2);  /* portal_indices_count */
        /* clusters at 28: c0={0,1}, c1={1,1} */
        put16(pbuf + 28, 0); put16(pbuf + 30, 1);
        put16(pbuf + 32, 1); put16(pbuf + 34, 1);
        /* portals at 36: p0={front=0, back=1, first_vert=0, vert_count=3} */
        put16(pbuf + 36, 0); put16(pbuf + 38, 1); put16(pbuf + 40, 0); put16(pbuf + 42, 3);
        /* indices at 44: [0, 0] */
        put16(pbuf + 44, 0); put16(pbuf + 46, 0);
        /* vertices at 48: 3 * (int16 x,y,z) */
        put16(pbuf + 48, 0); put16(pbuf + 50, 0); put16(pbuf + 52, 16);
        put16(pbuf + 54, 32); put16(pbuf + 56, 0); put16(pbuf + 58, 16);
        put16(pbuf + 60, 16); put16(pbuf + 62, 32); put16(pbuf + 64, 16);
        pentry.crc32 = hc_map_crc32(pbuf, sizeof(pbuf));
        assert(hc_map_portals_open(&pentry, pbuf, sizeof(pbuf), &portals) == HC_OK);
        assert(portals.cluster_count == 2 && portals.portal_count == 1 &&
               portals.vertex_count == 3 && portals.portal_indices_count == 2);
        /* Bad portal endpoint must fail closed. */
        put16(pbuf + 38, 2);
        pentry.crc32 = hc_map_crc32(pbuf, sizeof(pbuf));
        assert(hc_map_portals_open(&pentry, pbuf, sizeof(pbuf), &portals) == HC_INTEGRITY);
        /* Non-incident cluster portal index must fail closed. */
        put16(pbuf + 38, 65535);
        pentry.crc32 = hc_map_crc32(pbuf, sizeof(pbuf));
        assert(hc_map_portals_open(&pentry, pbuf, sizeof(pbuf), &portals) == HC_INTEGRITY);
    }
    return 0;
}
