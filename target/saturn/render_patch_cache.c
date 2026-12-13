#include "render_patch_cache.h"
#ifdef HC_RELIEF
#include "relief.h"
#ifdef HC_NEAR32
#define RELIEF_ROWS 19
#else
#define RELIEF_ROWS 2
#endif
#else
#define RELIEF_ROWS 0
#endif

#include <string.h>

enum { POOL_WIDTH = 384, PATCHES_PER_POOL_ROW = POOL_WIDTH * 2 / HC_RENDER_PATCH_BYTES };
enum {
    PATCH_WORKSPACE = 1, PATCH_SPRITES, PATCH_BATCH, PATCH_EVICTION, PATCH_READ,
    PATCH_INDEX, PATCH_SECTOR_CRC, PATCH_RECORD_CRC, PATCH_COMMAND, PATCH_SLOT
};
volatile uint32_t hc_render_patch_fault[5];
static const HcSaturnPatchCache *active_patch_cache;

_Static_assert(HC_RENDER_PATCH_BYTES % 8u == 0u, "Patch byte stride must be 8-byte aligned");

static void record_fault(unsigned operation, unsigned slots, unsigned patches,
                         unsigned argument, unsigned offset)
{
    hc_render_patch_fault[0] = operation;
    hc_render_patch_fault[1] = slots;
    hc_render_patch_fault[2] = patches;
    hc_render_patch_fault[3] = argument;
    hc_render_patch_fault[4] = offset;
}

#ifdef HC_RENDER_WORLD_CLIP
#include "world_clip.h"
enum {
    CLIP_PATCH_BYTES = HC_RENDER_PATCH_WIDTH * HC_RENDER_PATCH_HEIGHT / 2,
    CLIP_SPRITE_ROWS = (HC_SATURN_PATCHES_PER_CLIP_BATCH * CLIP_PATCH_BYTES + POOL_WIDTH * 2 - 1) / (POOL_WIDTH * 2),
    CLIP_PRIMITIVES = 192, CLIP_CACHE_COUNT = 8,
    CLIP_QUAD_FLAG = 0x8000u
};
_Static_assert(CLIP_SPRITE_ROWS * POOL_WIDTH * 2 >= HC_SATURN_PATCHES_PER_CLIP_BATCH * CLIP_PATCH_BYTES,
               "Clip sprite reservation must fit its last patch");
/* Q7 (0..128) stores 1/8-texel barycentrics/UVs for a 16x16 patch in 2 bytes.
   clip_coordinates lives in the Low WRAM patch-cache workspace (0 B High WRAM .bss). */
#include "surface_light.h"
typedef struct {
    PackedPatchCoord corners[4];
    uint32_t pixels[CLIP_PATCH_BYTES / sizeof(uint32_t)];
    uint16_t source_patch;
    uint8_t valid; /* 0 = empty, 1 = triangle, 2 = quad */
} ClipCacheEntry;
static PackedPatchCoord (*clip_coordinates)[4];
static ClipCacheEntry *clip_cache;
static unsigned clip_count;
#ifdef HC_NEAR32
/* Keep the first eight entries in the existing map allocation. Both
   views may reuse the remaining entries until the next bank load. */
enum { CLIP_INDEX_SIZE = 128 };
static ClipCacheEntry extra_clips[CLIP_INDEX_SIZE - CLIP_CACHE_COUNT];
_Static_assert(sizeof(extra_clips) <= 10u * 1024u, "Clipped texture budget");
_Static_assert(!(CLIP_INDEX_SIZE & (CLIP_INDEX_SIZE - 1)), "Power of two index");
#endif
_Static_assert(sizeof(clip_coordinates) + sizeof(clip_cache) + sizeof(clip_count) <= 16u,
               "Clip cache static .bss must stay bounded in High WRAM");


#ifdef HC_NEAR32
enum { NEAR_SLOTS=12, NEAR_BYTES=544 };
_Static_assert(2u*NEAR_SLOTS*NEAR_BYTES == 17u*768u, "Detail texture reservation");
typedef struct {
    PackedPatchCoord corners[4];
    uint16_t id, kind;
} NearResident;
static NearResident near_slots[2][NEAR_SLOTS];
static uint8_t clip_depth[CLIP_PRIMITIVES][4];
static uint8_t resident_depth[2][NEAR_SLOTS][4];

void hc_saturn_patch_clip_depth(int32_t minimum, int32_t a, int32_t b, int32_t c, int32_t d)
{
    const int32_t z[4]={a,b,c,d};
    const int32_t numerator=(minimum>>9)*255;
    for (unsigned j=0;j<4;++j) {
        int32_t divisor=z[j]>>9;
        unsigned q=jo_int_div(numerator+(divisor>>1),divisor);
        clip_depth[clip_count-1][j]=(uint8_t)(q ? q : 1u);
    }
}
static unsigned near_phase, near_used, near_start;
volatile uint32_t hc_near_stats[6];
volatile uint32_t hc_close_stats[3];
volatile uint32_t hc_shape_stats[6];
_Static_assert(4u*NEAR_BYTES >= 32u + 64u*64u/2u, "Complete close texture must fit");

typedef struct {
    jo_vdp1_command *cmd;
    const uint32_t *tex;
    unsigned score;
} NearRequest;
static NearRequest near_queue[NEAR_SLOTS];
static unsigned near_min;

/* Keep the largest projected faces in this physical VDP1 list. A displaced
   command still resolves through the normal cache and never changes draw order. */
static inline jo_vdp1_command *near_consider(jo_vdp1_command *cmd)
{
    int dx=(int16_t)cmd->xc-(int16_t)cmd->xa, dy=(int16_t)cmd->yc-(int16_t)cmd->ya;
    int ex=(int16_t)cmd->xd-(int16_t)cmd->xb, ey=(int16_t)cmd->yd-(int16_t)cmd->yb;
    int area=dx*ey-dy*ex;
    unsigned score=area<0 ? (unsigned)-area : (unsigned)area;
    if (score<4608u) return cmd;
    const uint32_t *tex=hc_near_lookup(cmd->colr);
    if (!tex) return cmd;
    unsigned tag=cmd->reserved, index=tag&~CLIP_QUAD_FLAG;
    if (tag && (!index || index>clip_count || !clip_coordinates)) return cmd;
    ++hc_near_stats[0];
    if (near_used<NEAR_SLOTS) {
        unsigned slot=near_used++;
        near_queue[slot]=(NearRequest){cmd,tex,score};
        if (!slot || score<near_queue[near_min].score) near_min=slot;
        return NULL;
    }
    ++hc_near_stats[4];
    if (score<=near_queue[near_min].score) return cmd;
    jo_vdp1_command *small=near_queue[near_min].cmd;
    near_queue[near_min]=(NearRequest){cmd,tex,score};
    for (unsigned i=0;i<NEAR_SLOTS;++i)
        if (near_queue[i].score<near_queue[near_min].score) near_min=i;
    return small;
}

static inline unsigned edge_span(PackedPatchCoord a, PackedPatchCoord b)
{
    unsigned u=a.b>b.b ? a.b-b.b : b.b-a.b;
    unsigned v=a.c>b.c ? a.c-b.c : b.c-a.c;
    return u>v ? u : v;
}

/* Reserve a second contiguous slot for at most one large, elongated
   close-up. Never evict another visible near tile to do this. */
static unsigned large_shape(const NearRequest *r)
{
    unsigned tag=r->cmd->reserved;
    if (!tag) return 32;
    const PackedPatchCoord *c=clip_coordinates[(tag&~CLIP_QUAD_FLAG)-1u];
    unsigned a=edge_span(c[0],c[1]), b=edge_span(c[3],c[2]);
    unsigned d=edge_span(c[0],c[3]), e=edge_span(c[1],c[2]);
    /* A clipped trapezoid can span more than 32 source texels on
       just one of the parallel edges. Preserve the longer footprint. */
    unsigned u=a>b ? a : b, v=d>e ? d : e;
    if (u<=64 && v>64 && 4*v>=5*u) return 16;
    if (v<=64 && u>64 && 4*u>=5*v) return 64;
    return 32;
}

/* Reuse a matching upload even if the visibility order changed. Reserve
   hits before assigning misses so an early miss cannot overwrite a later hit.
   The usual full resident check below still guards every skipped transfer. */
static void near_flush(void)
{
  NearResident *pool=near_slots[near_phase];
  uint8_t target[NEAR_SLOTS];
  unsigned free_mask=(1u<<NEAR_SLOTS)-1u;
  unsigned large=NEAR_SLOTS, shape_hint=32;
  if (near_used<NEAR_SLOTS) {
    unsigned best=24576u;
    for (unsigned i=0;i<near_used;++i) {
        if (near_queue[i].score<best) continue;
        unsigned candidate=large_shape(near_queue+i);
        if (candidate==32 || !hc_close_present(near_queue[i].cmd->colr)) continue;
        best=near_queue[i].score;
        large=i;
        shape_hint=candidate;
    }
  }
  /* An intact tile needs no resampling. Borrow four contiguous slots
     only when the cropped pass did not request a pair and every other
     visible tile still fits. Invalidate the covered entries on both
     transitions so a later 32-square upload can never reuse stale data. */
  bool intact=false;
  if (large==NEAR_SLOTS && near_used+3u<=NEAR_SLOTS) {
    unsigned best=16384u;
    for (unsigned i=0;i<near_used;++i) {
        const NearRequest *r=near_queue+i;
        if (r->score<best || r->cmd->reserved || !hc_close_present(r->cmd->colr)) continue;
        best=r->score;
        large=i;
        intact=true;
    }
  }
  if (large!=NEAR_SLOTS) {
    free_mask&=intact ? ~15u : ~3u;
    pool[1].kind=0;
    if (intact) pool[2].kind=pool[3].kind=0;
  } else if (pool[0].kind&8u) pool[0].kind=0;
  for (unsigned i=0;i<near_used;++i) {
    if (i==large) { target[i]=0; continue; }
    const jo_vdp1_command *cmd=near_queue[i].cmd;
    unsigned tag=cmd->reserved;
    unsigned shape=tag ? (tag&CLIP_QUAD_FLAG ? 3u : 2u) : 1u;
    const PackedPatchCoord *corners=tag ? clip_coordinates[(tag&~CLIP_QUAD_FLAG)-1u] : NULL;
    unsigned j=0;
    for (;j<NEAR_SLOTS;++j) {
        NearResident *r=pool+j;
        if (r->id!=cmd->colr || !(free_mask&(1u<<j)) || (r->kind&3u)!=shape) continue;
        if (tag && memcmp(corners,r->corners,sizeof(r->corners))) continue;
        free_mask&=~(1u<<j);
        break;
    }
    target[i]=(uint8_t)j;
  }
  unsigned first=0;
  for (unsigned slot=0;slot<near_used;++slot) {
    jo_vdp1_command *cmd=near_queue[slot].cmd;
    const uint32_t *tex=near_queue[slot].tex;
    unsigned tag=cmd->reserved, index=tag&~CLIP_QUAD_FLAG;
    uint16_t id=cmd->colr;
    unsigned kind=tag ? (tag&CLIP_QUAD_FLAG ? 3u : 2u) : 1u;
    const PackedPatchCoord *corners=tag ? clip_coordinates[index-1] : NULL;
    /* Measure the fraction of the source face retained by near clipping.
       A full quad has twice the Q7 area of a full triangle. A small crop
       magnified to a large footprint benefits most from the finer mip. */
    bool close_crop=false;
    const bool full=intact && slot==large;
    if (full) {
        close_crop=true;
        kind|=12u;
    } else if (tag) {
        int db=corners[2].b-corners[0].b, dc=corners[2].c-corners[0].c;
        int eb=corners[3].b-corners[1].b, ec=corners[3].c-corners[1].c;
        int area=db*ec-dc*eb;
        if (area<0) area=-area;
        if (area && area<=(kind==3u ? 16384 : 8192)) {
            ++hc_close_stats[0];
            if (hc_close_present(id)) {
                ++hc_close_stats[1];
                close_crop=true;
                kind|=4u;
            }
        }
    }
    unsigned index_in_pool=target[slot];
    if (index_in_pool==NEAR_SLOTS) {
        while (!(free_mask&(1u<<first))) ++first;
        index_in_pool=first++;
    }
    NearResident *r=pool+index_in_pool;
    unsigned at=near_start+index_in_pool*NEAR_BYTES;
    const uint8_t *depth=(tag&CLIP_QUAD_FLAG) ? clip_depth[index-1] : NULL;
    uint8_t *prior=resident_depth[near_phase][index_in_pool];
    uint8_t weighted[4];
    if (depth && depth[0] && near_queue[slot].score<32768u) {
        /* Ease in the correction as the projected area grows. */
        unsigned area=near_queue[slot].score;
        unsigned weight=area>16384u ? (area-16384u)>>6 : 0;
        for (unsigned j=0;j<4;++j)
            weighted[j]=(uint8_t)(255u-((weight*(255u-depth[j])+128u)>>8));
        depth=weighted;
    }
    const unsigned width=(kind==6u || kind==7u) && slot==large ? shape_hint : 32u;
    if (width!=32) kind|=8u;
    if (width==64) kind|=16u;
    unsigned shape_stat=full ? 0u : width==16 ? 1u : 2u;
    if (full || width!=32) ++hc_shape_stats[shape_stat];
    if (width!=32 && depth && !depth[0]) {
        static const uint8_t uniform[4]={255,255,255,255};
        depth=uniform;
    }
    bool projective=depth && depth[0];
    if (r->kind!=kind || r->id!=id || (tag && memcmp(corners,r->corners,sizeof(r->corners))) ||
        (projective ? memcmp(depth,prior,4)!=0 : prior[0]!=0)) {
        if (close_crop) tex=hc_close_pixels(id);
        if (projective) memcpy(prior,depth,4);
        else prior[0]=0;
        volatile uint32_t *out=(volatile uint32_t *)(JO_VDP1_VRAM+at);
        if (tag) {
            HcSaturnPatchCoordinate c[4];
            uint32_t sample[256];
            for (unsigned j=0;j<4;++j) c[j]=(HcSaturnPatchCoordinate){corners[j].b,corners[j].c};
            if (width!=32 && !(tag&CLIP_QUAD_FLAG)) {
                /* A clipped triangle has barycentric coordinates. Its apex
                   must use the triangular source mapping even on a long tile. */
                hc_saturn_world_clip_long_triangle((const uint8_t *)(tex+8),c,(uint8_t *)sample,width);
                ++hc_close_stats[2];
            } else if (projective) {
                hc_saturn_world_clip_projective((const uint8_t *)(tex+8),c,(uint8_t *)sample,
                                                 close_crop ? 64u : 32u,depth,width);
                if (close_crop) ++hc_close_stats[2];
            } else if (close_crop) {
                hc_saturn_world_clip_close64((const uint8_t *)(tex+8),c,(uint8_t *)sample,kind==7u);
                ++hc_close_stats[2];
            } else hc_saturn_world_clip_near32((const uint8_t *)(tex+8),c,(uint8_t *)sample,kind==3u);
            for (unsigned j=0;j<8;++j) out[j]=tex[j];
            for (unsigned j=0;j<(width==32 ? 128u : 256u);++j) out[j+8]=sample[j];
            memcpy(r->corners,corners,sizeof(r->corners));
        } else {
            const unsigned words=full ? 520u : 136u;
            for (unsigned j=0;j<words;++j) out[j]=tex[j];
        }
        r->kind=kind;
        r->id=id;
        if (full || width!=32) ++hc_shape_stats[shape_stat+3];
        ++hc_near_stats[2];
    } else ++hc_near_stats[3];
    cmd->size=full ? 0x0840u : width==16 ? 0x0440u : width==64 ? 0x0820u : 0x0420u;
    cmd->srca=(uint16_t)((at+32u)>>3);
    cmd->colr=hc_near_light(id,(uint16_t)(at>>3),close_crop,corners,(tag&CLIP_QUAD_FLAG)!=0);
    cmd->reserved=0;
    ++hc_near_stats[1];
    if (tag) ++hc_near_stats[5];
  }
}
#endif

static void pack_corners(const HcSaturnPatchCoordinate in[4], PackedPatchCoord out[4], bool is_quad)
{
    for (unsigned i = 0; i < 4; ++i) {
        unsigned b = in[i].b >= HC_SATURN_PATCH_COORDINATE_ONE ? 128u : ((unsigned)in[i].b + 128u) >> 8;
        unsigned c = in[i].c >= HC_SATURN_PATCH_COORDINATE_ONE ? 128u : ((unsigned)in[i].c + 128u) >> 8;
        if (!is_quad && b + c > 128u) b = 128u - c;
        out[i] = (PackedPatchCoord){(uint8_t)b, (uint8_t)c};
    }
}

static void unpack_corners(const PackedPatchCoord in[4], HcSaturnPatchCoordinate out[4])
{
    for (unsigned i = 0; i < 4; ++i)
        out[i] = (HcSaturnPatchCoordinate){(uint16_t)((unsigned)in[i].b << 8),
                                           (uint16_t)((unsigned)in[i].c << 8)};
}

void hc_saturn_patch_clip_reset(void)
{
    clip_count = 0;
}

bool hc_saturn_patch_clip_has_slot(void)
{
    return clip_coordinates != NULL && clip_count < CLIP_PRIMITIVES;
}

bool hc_saturn_patch_clip_has_slots(unsigned need)
{
    return clip_coordinates != NULL && need <= CLIP_PRIMITIVES && clip_count <= CLIP_PRIMITIVES - need;
}

bool hc_saturn_patch_clip_mark_bc(jo_vdp1_command *command, const HcSaturnPatchCoordinate corners[4])
{
    if (!clip_coordinates || clip_count == CLIP_PRIMITIVES) return false;
    pack_corners(corners, clip_coordinates[clip_count], false);
    command->reserved = (uint16_t)++clip_count;
    return true;
}

bool hc_saturn_patch_clip_mark_quad(jo_vdp1_command *command, const HcSaturnPatchCoordinate corners[4])
{
    if (!clip_coordinates || clip_count == CLIP_PRIMITIVES) return false;
#ifdef HC_NEAR32
    clip_depth[clip_count][0]=0;
#endif
    pack_corners(corners, clip_coordinates[clip_count], true);
    command->reserved = (uint16_t)(CLIP_QUAD_FLAG | ++clip_count);
    return true;
}

bool hc_saturn_patch_clip_mark(jo_vdp1_command *command, const int32_t coordinates[4][2])
{
    HcSaturnPatchCoordinate out[4];
    for (unsigned i = 0; i < 4; ++i) {
        const int32_t u = coordinates[i][0];
        const int32_t v = coordinates[i][1];
        const uint16_t c = v < 0 ? 0 : v >= 65536 ? 32768 : (uint16_t)(v / 2);
        const uint16_t b = u <= v ? 0 : u >= 65536 ? 32768 - c : (uint16_t)((u - v) / 2);
        out[i] = (HcSaturnPatchCoordinate){b,c};
    }
    return hc_saturn_patch_clip_mark_bc(command, out);
}
#endif

#define HC_PATCH_COLD __attribute__((cold, optimize("Os")))

HC_PATCH_COLD size_t hc_saturn_patch_cache_workspace(const HcRenderPatchBank *bank, uint32_t slots)
{
    if (!bank || !bank->index || !slots || slots > 4700u || slots > bank->patches)
        return 0;
    size_t bytes = HC_MAP_SECTOR_BYTES + 2u * (slots + bank->patches) + (bank->patches + 7u) / 8u;
#ifdef HC_RENDER_WORLD_CLIP
    bytes = ((bytes + 3u) & ~(size_t)3u) + CLIP_PRIMITIVES * 4u * sizeof(PackedPatchCoord) +
            CLIP_CACHE_COUNT * sizeof(ClipCacheEntry);
#endif
    return bytes;
}

HC_PATCH_COLD uint32_t hc_saturn_patch_cache_fit(uint32_t patches, size_t later_bytes, unsigned later_sprites)
{
    size_t available = jo_sprite_free_memory();
    const size_t overhead = 1024u
#ifdef HC_RENDER_WORLD_CLIP
        + (CLIP_SPRITE_ROWS + RELIEF_ROWS) * POOL_WIDTH * 2u
#endif
        ;
    unsigned ids = JO_MAX_SPRITE - jo_sprite_count();
    const unsigned fixed_ids = 1u
#ifdef HC_RENDER_WORLD_CLIP
        + 1u
#endif
        ;
    if (available < overhead || later_bytes > available - overhead ||
        ids < fixed_ids || later_sprites > ids - fixed_ids)
        return 0;
    available -= overhead + later_bytes;
    ids -= fixed_ids + later_sprites;
    size_t rows = available / (POOL_WIDTH * 2u);
    if (rows > (size_t)ids*255u) rows = (size_t)ids*255u;
    uint32_t slots = rows * PATCHES_PER_POOL_ROW;
    if (slots > 4700u) slots = 4700u;
    return slots < patches ? slots : patches;
}

HC_PATCH_COLD HcStatus hc_saturn_patch_cache_open(HcSaturnPatchCache *out, const HcRenderPatchBank *bank,
                                   HcSaturnMapRead read, void *read_context, HcBuffer arena,
                                   uint32_t slots, uint8_t default_plane)
{
    HcSaturnPatchCache cache = {0};
    size_t required = hc_saturn_patch_cache_workspace(bank, slots);
    uint32_t remaining, offset = 0;
    if (!out || !read || !arena.data || ((uintptr_t)arena.data & 3u) ||
        default_plane > JO_3D_DUAL_PLANE || !required || hc_saturn_scene_is_building())
        return HC_INVALID_ARGUMENT;
    if (arena.capacity < required || hc_saturn_patch_cache_fit(slots, 0, 0) < slots) {
        record_fault(PATCH_WORKSPACE, slots, bank->patches, arena.capacity, jo_sprite_free_memory());
        return HC_CAPACITY;
    }
    cache.bank = bank;
    cache.read = read;
    cache.read_context = read_context;
    cache.sector = arena.data;
    cache.sector_offset = UINT32_MAX;
    cache.patch_slot = (uint16_t *)(cache.sector + HC_MAP_SECTOR_BYTES);
    cache.slot_patch = cache.patch_slot + bank->patches;
    cache.needed = (uint8_t *)(cache.slot_patch + slots);
    cache.slots = slots;
    cache.default_plane = default_plane;
    cache.first_sprite = jo_sprite_count();
    remaining = slots;
    while (remaining) {
        uint32_t rows = (remaining + PATCHES_PER_POOL_ROW - 1u) / PATCHES_PER_POOL_ROW;
        uint32_t span;
        int id;
        if (rows > 255)
            rows = 255;
        jo_img pool = {.width = POOL_WIDTH, .height = rows, .data = NULL};
        id = jo_sprite_add(&pool);
        if (id < 0)
            goto allocation_failed;
        if (remaining == slots)
            cache.vram_offset = (uint32_t)__jo_sprite_def[id].adr * 8u;
        if ((uint32_t)__jo_sprite_def[id].adr * 8u != cache.vram_offset + offset)
            goto allocation_failed;
        span = rows * PATCHES_PER_POOL_ROW;
        offset += span * HC_RENDER_PATCH_BYTES;
        remaining = span < remaining ? remaining - span : 0;
    }
#ifdef HC_RENDER_WORLD_CLIP
    clip_count = 0;
#ifdef HC_NEAR32
    memset(near_slots,0,sizeof(near_slots));
    for (unsigned i=0;i<3;++i) hc_close_stats[i]=0;
    for (unsigned i=0;i<6;++i) hc_shape_stats[i]=0;
    for (unsigned i=0;i<6;++i) hc_near_stats[i]=0;
#endif
    jo_img clip = {.width = POOL_WIDTH, .height = CLIP_SPRITE_ROWS + RELIEF_ROWS, .data = NULL};
    const int clip_sprite = jo_sprite_add(&clip);
    if (clip_sprite < 0)
        goto allocation_failed;
    cache.clip_vram_offset = (uint32_t)__jo_sprite_def[clip_sprite].adr * 8u;
#endif
    cache.proxy = __jo_sprite_add_4bits(NULL, HC_RENDER_PATCH_WIDTH, HC_RENDER_PATCH_HEIGHT, 0);
    if (cache.proxy < 0)
        goto allocation_failed;
    memset(cache.patch_slot, 255, bank->patches * sizeof(*cache.patch_slot));
    memset(cache.slot_patch, 255, slots * sizeof(*cache.slot_patch));
#ifdef HC_RENDER_WORLD_CLIP
    const size_t clip_offset = ((HC_MAP_SECTOR_BYTES + 2u * (slots + bank->patches) +
                                (bank->patches + 7u) / 8u) + 3u) & ~(size_t)3u;
    clip_coordinates = (PackedPatchCoord (*)[4])((uint8_t *)arena.data + clip_offset);
    clip_cache = (ClipCacheEntry *)((uint8_t *)clip_coordinates + CLIP_PRIMITIVES * 4u * sizeof(PackedPatchCoord));
    memset(clip_cache, 0, CLIP_CACHE_COUNT * sizeof(*clip_cache));
#ifdef HC_NEAR32
    memset(extra_clips, 0, sizeof(extra_clips));
#endif
#endif
    *out = cache;
    active_patch_cache = out;
    return HC_OK;

allocation_failed:
    record_fault(PATCH_SPRITES, slots, bank->patches, remaining, offset);
    if (jo_sprite_count() > cache.first_sprite)
        jo_sprite_free_from(cache.first_sprite);
    return HC_CAPACITY;
}

HC_PATCH_COLD HcStatus hc_saturn_patch_cache_close(HcSaturnPatchCache *cache)
{
    if (!cache || !cache->bank)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || jo_sprite_count() != cache->proxy + 1)
        return HC_NOT_READY;
    jo_sprite_free_from(cache->first_sprite);
#ifdef HC_RENDER_WORLD_CLIP
    clip_count = 0;
    if (active_patch_cache == cache) {
        clip_coordinates = NULL;
        clip_cache = NULL;
    }
#endif
    if (active_patch_cache == cache)
        active_patch_cache = NULL;
    memset(cache, 0, sizeof(*cache));
    return HC_OK;
}

HC_PATCH_COLD void hc_saturn_patch_cache_set_validated_bytes(HcSaturnPatchCache *cache, uint32_t verified_bytes)
{
    if (!cache || !cache->bank)
        return;
#ifdef HC_NEAR32
    cache->verified_high = cache->verified_low = NULL;
    cache->high_bytes = 0;
#endif
    const uint32_t payload_bytes = cache->bank->file_bytes - cache->bank->index_bytes;
    if (verified_bytes > payload_bytes)
        verified_bytes = payload_bytes;
    cache->validated_ram_bytes = verified_bytes & ~(uint32_t)(HC_MAP_SECTOR_BYTES - 1u);
}

uint32_t hc_saturn_patch_cache_active_budget(uint8_t *resident_out, uint32_t *evictions_out)
{
    const HcSaturnPatchCache *cache = active_patch_cache;
    if (!cache || !cache->bank) {
        if (resident_out) *resident_out = 1u;
        if (evictions_out) *evictions_out = 0u;
        return 0u;
    }
    if (resident_out) *resident_out = cache->resident;
    if (evictions_out) *evictions_out = cache->evictions;
    return cache->slots;
}

HcStatus hc_saturn_patch_style(void *context, const HcMapMaterial *material, uint32_t surface,
                              jo_3d_polygon_attribute *out)
{
    HcSaturnPatchCache *cache = context;
    uint16_t patch;
    uint8_t plane;
    HcStatus status;
    if (!cache || !cache->bank || !material || !out)
        return HC_INVALID_ARGUMENT;
    status = hc_render_patch_find(cache->bank, material->bsp, surface, &patch);
    if (status != HC_OK)
        return status;
    plane = cache->default_plane;
    if (material->flags & HC_MAP_MATERIAL_SIDEDNESS_PRESENT)
        plane = material->flags & HC_MAP_MATERIAL_TWO_SIDED ? JO_3D_DUAL_PLANE : JO_3D_SINGLE_PLANE;
    *out = (jo_3d_polygon_attribute)JO_3D_ATTRIBUTE(
        plane, JO_3D_SORT_CENTER, cache->proxy, patch, JO_VDP1_NO_GOURAUD,
        JO_VDP1_COLOR_MODE_16_LOOKUP | JO_VDP1_END_CODE_DISABLE, JO_VDP1_SPRITE_NO_FLIP, JO_3D_NO_OPTION);
    return HC_OK;
}

/* SH-2 has single-bit shifts. Keep the byte layout and ascending ID
   order of the eviction scan, skipping unset bits without a shift loop. */
static const uint8_t patch_bit[8] = {1,2,4,8,16,32,64,128};
static const uint8_t first_bit[16] = {0,0,1,0,2,0,1,0,3,0,1,0,2,0,1,0};

static inline int needed(const HcSaturnPatchCache *cache, uint16_t id)
{
    return id != HC_RENDER_NO_PATCH && (cache->needed[id >> 3] & patch_bit[id & 7u]);
}

static inline int proxy(uint16_t address, const jo_vdp1_command *command)
{
    return command->srca == address &&
           (command->ctrl & 15u) == JO_VDP1_CMD_DISTORTED_SPRITE;
}

/* Consecutive destination slots can share one synchronous copy. Only
   verified RAM reads use the staging area. A sector read must drain it
   first, as must wraparound or a slot protected by the current draw. */
typedef struct { uint32_t first, count; } PatchRun;

static inline void flush_run(HcSaturnPatchCache *cache, PatchRun *run)
{
    if (!run->count) return;
    jo_dma_copy(cache->sector,
        (void *)(JO_VDP1_VRAM + cache->vram_offset + run->first * HC_RENDER_PATCH_BYTES),
        run->count * HC_RENDER_PATCH_BYTES);
    run->count=0;
}

static __attribute__((optimize("O2"))) HcStatus load_patch(HcSaturnPatchCache *cache, uint16_t id, PatchRun *run)
{
    HcRenderPatch patch;
    const uint8_t *pixels;
    uint16_t evicted;
    uint32_t slot = cache->cursor;
    HcStatus status;
    const uint8_t *direct = NULL;
    bool ram_verified = false;
#ifdef HC_NEAR32
    /* The index is immutable. A sector contains complete fixed-size patches
       followed by padding. Never span the split between RAM regions. */
    if (cache->validated_ram_bytes && cache->slots < cache->bank->patches &&
        id < cache->bank->patches && cache->bank->index) {
        const uint32_t sector = (uint32_t)id / HC_RENDER_PATCH_PER_SECTOR;
        const uint32_t offset = (uint32_t)id * HC_RENDER_PATCH_BYTES +
            sector * (HC_MAP_SECTOR_BYTES - HC_RENDER_PATCH_PER_SECTOR * HC_RENDER_PATCH_BYTES);
        if (offset < cache->validated_ram_bytes) {
            if (offset < cache->high_bytes && cache->verified_high)
                direct = cache->verified_high + offset;
            else if (offset >= cache->high_bytes && cache->verified_low)
                direct = cache->verified_low + (offset-cache->high_bytes);
        }
    }
#endif
    if (direct) ram_verified = true;
    else {
        status = hc_render_patch_at(cache->bank, id, &patch);
        if (status != HC_OK) {
            record_fault(PATCH_INDEX, cache->slots, cache->bank->patches, id, status);
            return status;
        }
        ram_verified = (patch.sector_offset - cache->bank->index_bytes) < cache->validated_ram_bytes;
    }
    for (uint32_t i = 0; needed(cache, cache->slot_patch[slot]); ++i) {
        if (i >= cache->slots) {
            record_fault(PATCH_EVICTION, cache->slots, cache->bank->patches, id, slot);
            return HC_CAPACITY;
        }
        if (++slot == cache->slots)
            slot = 0;
    }
    const bool stage=ram_verified && cache->slots < cache->bank->patches;
    if (run->count && (!stage || slot!=run->first+run->count ||
                       run->count>=HC_MAP_SECTOR_BYTES/HC_RENDER_PATCH_BYTES))
        flush_run(cache,run);
    if (stage) {
        uint8_t *dst=cache->sector+run->count*HC_RENDER_PATCH_BYTES;
        cache->sector_offset = UINT32_MAX;
        if (direct) {
            /* The arena is word aligned. Retain the general copy for
               unaligned source banks and different patch formats. */
            if (HC_RENDER_PATCH_BYTES == 96u && !((uintptr_t)direct & 3u)) {
                typedef uint32_t PatchWord __attribute__((may_alias));
                const PatchWord *src = (const PatchWord *)direct;
                PatchWord *out = (PatchWord *)dst;
                for (unsigned j = 0; j < 24; j += 8) {
                    out[j] = src[j]; out[j+1] = src[j+1];
                    out[j+2] = src[j+2]; out[j+3] = src[j+3];
                    out[j+4] = src[j+4]; out[j+5] = src[j+5];
                    out[j+6] = src[j+6]; out[j+7] = src[j+7];
                }
            } else {
                memcpy(dst,direct,HC_RENDER_PATCH_BYTES);
            }
        } else {
            HcBuffer buffer = {dst, HC_RENDER_PATCH_BYTES, 0};
            status = cache->read(cache->read_context, patch.sector_offset + patch.patch_offset,
                                 HC_RENDER_PATCH_BYTES, &buffer);
            if (status != HC_OK || buffer.data != dst ||
                buffer.used != HC_RENDER_PATCH_BYTES) {
                record_fault(PATCH_READ, cache->slots, cache->bank->patches, id, patch.sector_offset);
                return status == HC_OK ? HC_IO_ERROR : status;
            }
        }
    } else if (cache->sector_offset != patch.sector_offset) {
        HcBuffer buffer = {cache->sector, HC_MAP_SECTOR_BYTES, 0};
        cache->sector_offset = UINT32_MAX;
        status = cache->read(cache->read_context, patch.sector_offset, HC_MAP_SECTOR_BYTES, &buffer);
        if (status != HC_OK) {
            record_fault(PATCH_READ, cache->slots, cache->bank->patches, id, patch.sector_offset);
            return status;
        }
        if (buffer.data != cache->sector || buffer.used != HC_MAP_SECTOR_BYTES) {
            record_fault(PATCH_READ, cache->slots, cache->bank->patches, id, patch.sector_offset);
            return HC_IO_ERROR;
        }
        if (!ram_verified) {
            status = hc_render_patch_validate_sector(cache->bank, patch.sector_offset, cache->sector, buffer.used);
            if (status != HC_OK) {
                record_fault(PATCH_SECTOR_CRC, cache->slots, cache->bank->patches, id, patch.sector_offset);
                return status;
            }
        }
        cache->sector_offset = patch.sector_offset;
        ++cache->sector_reads;
    }
    pixels = stage ? NULL : cache->sector + patch.patch_offset;
    if (!ram_verified) {
        status = hc_render_patch_validate(&patch, pixels, HC_RENDER_PATCH_BYTES);
        if (status != HC_OK) {
            record_fault(PATCH_RECORD_CRC, cache->slots, cache->bank->patches, id, patch.sector_offset);
            return status;
        }
    }
    evicted = cache->slot_patch[slot];
    if (stage) {
        if (!run->count) run->first=slot;
        ++run->count;
    } else {
        jo_dma_copy(pixels, (void *)(JO_VDP1_VRAM + cache->vram_offset + slot * HC_RENDER_PATCH_BYTES),
                    HC_RENDER_PATCH_BYTES);
    }
    if (evicted != HC_RENDER_NO_PATCH) {
        cache->patch_slot[evicted] = HC_RENDER_NO_PATCH;
        ++cache->evictions;
    }
    cache->slot_patch[slot] = id;
    cache->patch_slot[id] = (uint16_t)slot;
    cache->cursor = slot + 1 == cache->slots ? 0 : slot + 1;
    ++cache->uploads;
    return HC_OK;
}

HC_PATCH_COLD HcStatus hc_saturn_patch_cache_prefill(HcSaturnPatchCache *cache)
{
    if (!cache || !cache->bank || hc_saturn_scene_is_building())
        return HC_INVALID_ARGUMENT;
    if (cache->resident)
        return HC_OK;
    if (cache->slots < cache->bank->patches)
        return HC_CAPACITY;
    memset(cache->needed, 0, (cache->bank->patches + 7u) / 8u);
    for (uint32_t i = 0; i < cache->bank->patches; ++i) {
        HcStatus status;
        if (cache->patch_slot[i] != HC_RENDER_NO_PATCH)
            continue;
        /* Prefill requires slots >= patches and always uses whole sectors. */
        PatchRun run={0};
        status = load_patch(cache, (uint16_t)i, &run);
        if (status != HC_OK)
            return status;
    }
    jo_dma_wait();
    cache->resident = 1;
    cache->read = NULL;
    cache->read_context = NULL;
    return HC_OK;
}

#ifdef HC_RENDER_WORLD_CLIP
static __attribute__((noinline, optimize("Os"))) HcStatus bind_clipped_patch(const HcSaturnPatchCache *cache, jo_vdp1_command *command,
                                   uint16_t id, uint32_t address, unsigned *clip_slot)
{
    const uint16_t tag = command->reserved;
    const bool is_quad = (tag & CLIP_QUAD_FLAG) != 0u;
    const unsigned slot_index = (unsigned)(tag & ~CLIP_QUAD_FLAG);
    if (!clip_coordinates || !clip_cache || !slot_index || slot_index > clip_count)
        return HC_INTEGRITY;
    if (*clip_slot >= HC_SATURN_PATCHES_PER_CLIP_BATCH) {
        command->reserved = 0;
        return HC_OK;
    }
    const PackedPatchCoord *corners = clip_coordinates[slot_index - 1u];
    const uint8_t kind = is_quad ? 2u : 1u;
    uint32_t hash = (uint32_t)id ^ ((uint32_t)kind << 16);
    for (unsigned i = 0; i < 4; ++i)
        hash = hash * 31u + (uint32_t)corners[i].b * 3u + corners[i].c;
    hash ^= hash >> 12;
#ifdef HC_NEAR32
    const unsigned at = hash & (CLIP_INDEX_SIZE - 1u);
    ClipCacheEntry *entry = at < CLIP_CACHE_COUNT ? clip_cache + at : extra_clips + (at - CLIP_CACHE_COUNT);
#else
    ClipCacheEntry *entry = &clip_cache[hash & (CLIP_CACHE_COUNT - 1u)];
#endif
    if (entry->valid != kind || entry->source_patch != id || memcmp(entry->corners, corners, sizeof(entry->corners))) {
        const volatile uint32_t *source = (const volatile uint32_t *)(JO_VDP1_VRAM + address + 32u);
        uint32_t patch[CLIP_PATCH_BYTES / sizeof(uint32_t)];
        HcSaturnPatchCoordinate full_corners[4];
        for (unsigned i = 0; i < sizeof(patch) / sizeof(*patch); ++i)
            patch[i] = source[i];
        unpack_corners(corners, full_corners);
        if (is_quad)
            hc_saturn_world_clip_quad_patch((const uint8_t *)patch, full_corners, (uint8_t *)entry->pixels);
        else
            hc_saturn_world_clip_patch((const uint8_t *)patch, full_corners, (uint8_t *)entry->pixels);
        memcpy(entry->corners, corners, sizeof(entry->corners));
        entry->source_patch = id;
        entry->valid = kind;
    }
    const uint32_t clipped = cache->clip_vram_offset + (*clip_slot)++ * CLIP_PATCH_BYTES;
    volatile uint32_t *dst = (volatile uint32_t *)(JO_VDP1_VRAM + clipped);
    for (unsigned i = 0; i < CLIP_PATCH_BYTES / sizeof(uint32_t); ++i)
        dst[i] = entry->pixels[i];
    command->srca = (uint16_t)(clipped >> 3);
    command->reserved = 0;
    return HC_OK;
}
#endif

static inline HcStatus bind_patch(const HcSaturnPatchCache *cache, jo_vdp1_command *command,
                                  uint32_t vram_base_div8, uint32_t slots
#ifdef HC_RENDER_WORLD_CLIP
                                  , unsigned *clip_slot
#endif
                                  )
{
    const uint16_t id = command->colr;
    const uint16_t slot = cache->patch_slot[id];
    if (slot >= slots) {
        record_fault(PATCH_SLOT, slots, cache->bank->patches, id, slot);
        return HC_INTEGRITY;
    }
    const uint32_t patch_div8 = vram_base_div8 + (uint32_t)slot * (HC_RENDER_PATCH_BYTES / 8u);
    command->colr = (uint16_t)patch_div8;
#ifdef HC_RELIEF
    command->colr = hc_relief_bind(id,command->colr,&command->colr);
#endif
    command->srca = (uint16_t)(patch_div8 + 4u);
#ifdef HC_RENDER_WORLD_CLIP
    if (__builtin_expect(command->reserved != 0u, 0))
        return bind_clipped_patch(cache, command, id, patch_div8 << 3, clip_slot);
#endif
    return HC_OK;
}

static __attribute__((optimize("O2"),noinline)) HcStatus bind_batch(void *context, jo_vdp1_command *commands, size_t count, bool ready)
{
    HcSaturnPatchCache *cache = context;
    uint32_t distinct = 0;
    size_t mask_bytes;
#ifdef HC_RENDER_WORLD_CLIP
    unsigned clip_slot = 0;
# define BIND_PATCH(command) bind_patch(cache, command, vram_base_div8, slots, &clip_slot)
#else
# define BIND_PATCH(command) bind_patch(cache, command, vram_base_div8, slots)
#endif
    if (!cache || !cache->bank || !commands || count > HC_SATURN_SCENE_LIST_LIMIT)
        return HC_INVALID_ARGUMENT;
    const uint16_t proxy_address = __jo_sprite_def[cache->proxy].adr;
    const uint16_t proxy_size = __jo_sprite_def[cache->proxy].size;
    const uint32_t patches = cache->bank->patches;
    const uint32_t slots = cache->slots;
    const uint32_t vram_base_div8 = cache->vram_offset >> 3;
#ifdef HC_RELIEF
#ifdef HC_NEAR32
    near_phase^=1u;
    near_used=0;
    near_start=cache->clip_vram_offset+(CLIP_SPRITE_ROWS+2u)*768u+near_phase*NEAR_SLOTS*NEAR_BYTES;
#endif
    hc_relief_batch(cache->clip_vram_offset + CLIP_SPRITE_ROWS * POOL_WIDTH * 2u);
#endif
    if (ready || cache->resident) {
        const uint16_t *const patch_slot = cache->patch_slot;
        for (size_t i = 0; i < count; ++i) {
            jo_vdp1_command *command = &commands[i];
            if (!proxy(proxy_address, command))
                continue;
            uint16_t id = command->colr;
            if (__builtin_expect(id >= patches || command->size != proxy_size ||
                                 (command->pmod & JO_VDP1_COLOR_MODE_MASK) != JO_VDP1_COLOR_MODE_16_LOOKUP, 0)) {
                record_fault(PATCH_COMMAND, slots, patches, id, i);
                return HC_INTEGRITY;
            }
#ifdef HC_NEAR32
            command=near_consider(command);
            if (!command) continue;
            id=command->colr;
#endif
            const uint16_t slot = patch_slot[command->colr];
            if (__builtin_expect(slot >= slots, 0)) {
                record_fault(PATCH_SLOT, slots, patches, id, slot);
                return HC_INTEGRITY;
            }
            const uint32_t patch_div8 = vram_base_div8 + (uint32_t)slot * (HC_RENDER_PATCH_BYTES / 8u);
            command->colr = (uint16_t)patch_div8;
#ifdef HC_RELIEF
    command->colr = hc_relief_bind(id,command->colr,&command->colr);
#endif
            command->srca = (uint16_t)(patch_div8 + 4u);
#ifdef HC_RENDER_WORLD_CLIP
            if (__builtin_expect(command->reserved != 0u, 0)) {
                const HcStatus status = bind_clipped_patch(cache, command, id, patch_div8 << 3, &clip_slot);
                if (status != HC_OK)
                    return status;
            }
#endif
        }
#ifdef HC_NEAR32
        near_flush();
        hc_relief_finish_batch();
#endif
        return HC_OK;
    }
    mask_bytes = (patches + 7u) / 8u;
    memset(cache->needed, 0, mask_bytes);
    uint8_t *const needed_bits = cache->needed;
    /* Fully validated memory banks have no sector seek cost. Keep only the
       first encounter of a missing ID in this physical list. All visible
       slots must still be pinned before loading any of these requests. */
#ifdef HC_NEAR32
    static uint16_t requests[256];
    const bool direct_list=count<=256u && patches>1024u &&
        cache->validated_ram_bytes==cache->bank->file_bytes-cache->bank->index_bytes &&
        cache->verified_high && cache->high_bytes>=cache->validated_ram_bytes;
    unsigned misses=0;
#endif
    size_t first = mask_bytes, end = 0;
    for (size_t i = 0; i < count; ++i) {
        jo_vdp1_command *command = &commands[i];
        if (!proxy(proxy_address, command))
            continue;
        const uint16_t id = command->colr;
        if (__builtin_expect(id >= patches || command->size != proxy_size ||
                             (command->pmod & JO_VDP1_COLOR_MODE_MASK) != JO_VDP1_COLOR_MODE_16_LOOKUP, 0)) {
            record_fault(PATCH_COMMAND, slots, patches, id, i);
            return HC_INTEGRITY;
        }
        const uint8_t bit = patch_bit[id & 7u];
        const size_t at = id >> 3;
        if (!(needed_bits[at] & bit)) {
            needed_bits[at] |= bit;
            ++distinct;
            /* Every hit is pinned by needed_bits before the first load. */
            if (cache->patch_slot[id] == HC_RENDER_NO_PATCH) {
#ifdef HC_NEAR32
                if (direct_list) {
                    requests[misses++]=id;
                    continue;
                }
#endif
                if (at < first) first = at;
                if (at >= end) end = at + 1;
            }
        }
    }
    if (distinct > slots) {
        record_fault(PATCH_BATCH, slots, patches, distinct, 0);
        return HC_CAPACITY;
    }
    int loaded = 0;
#ifdef HC_NEAR32
    const uint32_t batch_cursor=cache->cursor;
#endif
    PatchRun run={0};
#ifdef HC_NEAR32
    for (unsigned j=0;j<misses;++j) {
        const HcStatus status=load_patch(cache,requests[j],&run);
        if (status!=HC_OK) {
            flush_run(cache,&run);
            return status;
        }
        loaded=1;
    }
#endif
    for (size_t b = first; b < end; ++b) {
        uint8_t bits = needed_bits[b];
        if (!bits)
            continue;
        const uint16_t base_id = (uint16_t)(b << 3);
        while (bits) {
            const unsigned bit = (bits & 15u) ? first_bit[bits & 15u] : 4u + first_bit[bits >> 4];
            bits &= bits - 1u;
            const uint16_t id = (uint16_t)(base_id + bit);
            if (cache->patch_slot[id] != HC_RENDER_NO_PATCH)
                continue;
            const HcStatus status = load_patch(cache, id, &run);
            if (status != HC_OK) {
                /* Earlier successful reads already own slots. Keep those
                   mappings valid even if the current read failed. */
                flush_run(cache,&run);
                return status;
            }
            loaded = 1;
        }
    }
    flush_run(cache,&run);
#ifdef HC_NEAR32
    /* On long scans reuse the previous transfer area first. The current
       draw's needed bits remain authoritative and allow overflow to every
       other slot. Only the eviction order changes. */
    if (cache->reuse_window) cache->cursor=batch_cursor;
#endif
#ifdef HC_RENDER_WORLD_CLIP
    if (loaded)
        jo_dma_wait();
#else
    (void)loaded;
#endif
    for (size_t i = 0; i < count; ++i) {
        jo_vdp1_command *command = &commands[i];
        if (!proxy(proxy_address, command))
            continue;
#ifdef HC_NEAR32
        command=near_consider(command);
        if (!command) continue;
#endif
        const HcStatus status = BIND_PATCH(command);
        if (status != HC_OK)
            return status;
    }
#ifdef HC_NEAR32
    near_flush();
    hc_relief_finish_batch();
#endif
    return HC_OK;
#undef BIND_PATCH
}

HcStatus hc_saturn_patch_bind_ready(void *context, jo_vdp1_command *commands, size_t count)
{
    return bind_batch(context,commands,count,true);
}

HcStatus hc_saturn_patch_bind_batch(void *context, jo_vdp1_command *commands, size_t count)
{
    return bind_batch(context,commands,count,false);
}
