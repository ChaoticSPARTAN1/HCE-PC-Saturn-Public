/* World-space palette lighting. Immutable patch slots keep their original CLUT.
   Two scratch rows alternate because the preceding VDP1 list can still be live. */
#include <jo/jo.h>
#include "relief.h"
#include "muzzle_layer.h"
#include "disc_io.h"
#include "hc/map_bank.h"
#include <string.h>

typedef struct {
    int16_t center[3];
    int8_t key[3];
    uint8_t specular, tint[3], position_shift;
    uint16_t color[14];
    int8_t normal[14][3];
} ReliefPatch;
typedef struct {
    uint16_t color[14];
    uint8_t selector[7], reserved;
} FallbackLight;
_Static_assert(sizeof(FallbackLight)==36, "Base palette light mapping");
typedef struct { uint16_t radius; uint8_t duration, rgb[3]; } SourceLight;
typedef struct {
    uint32_t magic;
    uint16_t map, patches, count, stride;
    uint32_t crc;
    SourceLight lamps[20];
    uint16_t lookup[];
} ReliefBank;
typedef struct { int32_t p[3]; uint32_t start; SourceLight lamp; uint8_t slot, actor, pending; uint16_t gain, flash; } Pulse;
_Static_assert(sizeof(ReliefPatch)==84 && sizeof(ReliefBank)==136, "Relief wire format");
#ifdef HC_NEAR32
typedef struct { ReliefPatch record; union { uint32_t clut_and_pixels[136]; uint16_t palette[16]; }; } NearTile;
_Static_assert(sizeof(NearTile)==628, "Near tile wire layout");
static const uint16_t *near_ids;
static const NearTile *near_pool;
static const FallbackLight *fallback_lights;
static const uint16_t *fallback_ids;
static const uint8_t *response_ids;
/* The current VDP1 command array stays valid until the batch is submitted.
   Defer optional dimmer surfaces until all primary palettes are bound. */
typedef struct { uint16_t *destination; uint16_t id; } PendingLight;
static PendingLight pending_lights[16];
static unsigned pending_count, fallback_evaluated;
static unsigned near_count;
typedef struct { ReliefPatch record; union { uint32_t clut_and_pixels[520]; uint16_t palette[16]; }; } CloseTile;
_Static_assert(sizeof(CloseTile)==2164, "Close texture wire layout");
static const uint16_t *close_ids;
static const CloseTile *close_pool;
static const uint32_t *close_offsets;
/* The bank is immutable until the next map load. Keep decoded source
   pixels across both views, independent of the two VDP1 upload phases.
   A zero slot means absent. Directory entries use one-based tile IDs. */
enum { DECODE_SLOTS=8, DECODE_LIMIT=224 };
static uint32_t decoded_pixels[DECODE_SLOTS][520];
static uint8_t tile_slot[DECODE_LIMIT+1], slot_tile[DECODE_SLOTS];
static unsigned next_slot;

static void clear_decoded(void)
{
    memset(tile_slot,0,sizeof(tile_slot));
    memset(slot_tile,0,sizeof(slot_tile));
    next_slot=0;
}

/* The first eight words are always literals. Each later clear bit refers
   to exactly eight words earlier. Validate the complete directory and every
   literal count before exposing any compressed tile to the renderer. */
static bool close_valid(const uint32_t *offsets, unsigned count, unsigned available)
{
    unsigned first=(count+1u)*4u;
    if (!count || available<first || offsets[0]!=first) return false;
    for (unsigned i=0;i<count;++i) {
        unsigned next=offsets[i+1];
        if (next<=first || next>available || (next&3u)) return false;
        unsigned bytes=next-first;
        if (bytes!=sizeof(CloseTile)) {
            if (bytes<212u || bytes>2100u) return false;
            const uint32_t *mask=offsets+first/4u+29u;
            if ((mask[0]&255u)!=255u) return false;
            unsigned literals=0;
            for (unsigned j=0;j<16;++j) {
                uint32_t x=mask[j];
                x-= (x>>1)&0x55555555u;
                x=(x&0x33333333u)+((x>>2)&0x33333333u);
                literals+=(((x+(x>>4))&0x0f0f0f0fu)*0x01010101u)>>24;
            }
            if (180u+4u*literals!=bytes) return false;
        }
        first=next;
    }
    return true;
}

static inline const uint32_t *close_data(unsigned k)
{
    return close_offsets ? close_offsets+(close_offsets[k]>>2) :
        (const uint32_t *)(close_pool+k);
}

/* Called only on a VRAM miss, and consumed before requesting another tile.
   The palette and lighting record are always addressable without decoding. */
const uint32_t *hc_close_pixels(uint16_t id)
{
    unsigned tile=close_ids[near_ids[id]-1u];
    unsigned slot=tile_slot[tile];
    if (slot) return decoded_pixels[slot-1u];
    unsigned k=tile-1u;
    const uint32_t *src=close_data(k)+21u;
    if (!close_offsets || close_offsets[k+1]-close_offsets[k]==sizeof(CloseTile)) return src;
    /* FIFO evicts only on a compressed miss. Raw tiles point into the bank. */
    slot=next_slot;
    next_slot=(slot+1u==DECODE_SLOTS) ? 0u : slot+1u;
    tile_slot[slot_tile[slot]]=0;
    uint32_t *close_pixels=decoded_pixels[slot];
    {
        memcpy(close_pixels,src,32u);
        const uint32_t *mask=src+8, *literal=mask+16;
        uint32_t *dst=close_pixels+8;
        for (unsigned i=0;i<16u;++i) {
            uint32_t bits=mask[i];
            for (unsigned j=0;j<32u;++j) {
                *dst=(bits&1u) ? *literal++ : dst[-8];
                ++dst;
                bits>>=1;
            }
        }
    }
    slot_tile[slot]=(uint8_t)tile;
    tile_slot[tile]=(uint8_t)(slot+1u);
    return close_pixels;
}

static const HcLightGeometry *near_geometry;
static unsigned close_count;
_Static_assert(sizeof(HcFloorRegion)==16,"Floor region record");
static const HcFloorRegion *floors;
static const uint16_t *floor_links;
static unsigned floor_count;
static HcCollisionPoint floor_eye[HC_VIEWS];
/* One near draw list has at most twelve fragments. Sharing a changed table
   within the same list prevents a split face losing its highlight halfway
   through when the lighting budget runs out. */
enum { DETAIL_PALETTES = 12 };
static const ReliefPatch *detail_key[DETAIL_PALETTES];
static uint16_t detail_clut[DETAIL_PALETTES];
static unsigned detail_count;
#endif
static const ReliefBank *bank;
/* JRL8 appends ten source attachments after the variable floor list. */
enum { BASE_LIGHTS = 20, EXTRA_LIGHTS = 10 };
static const SourceLight *attachments;
_Static_assert(sizeof(SourceLight)==6, "Source light record");
static const ReliefPatch *records;
static Pulse pulses[4];
static int eye[3];
static uint32_t scratch;
static unsigned phase, used, evaluated, pulse_count;
static uint16_t last_id, last_palette;
static unsigned record_count;
static const uint16_t *lookup;
volatile uint32_t hc_relief_stats[8];
volatile uint32_t hc_relief_seen;
/* Event admission, presentation and quantized output are different stages.
   The last two masks include light groups that share a common direction. */
volatile uint32_t hc_light_audit[6];
volatile uint32_t hc_fallback_audit[2];

/* Reuse only final palette values. Never keep a VDP1 address between
   batches. The material, palette variant, light and highlight inputs
   must all agree even when two views share the same face. */
typedef struct {
    const ReliefPatch *patch;
    uint16_t id;
    uint8_t spec, fallback;
    int half_vector[3];
    HcSurfaceLamp lamp;
    uint16_t palette[16];
    uint32_t contributors, different;
} PaletteResult;
static PaletteResult recent[16];
volatile uint32_t hc_palette_reused;
_Static_assert(sizeof(PaletteResult)<=88u,"Bound palette cache");

static __attribute__((noinline,optimize("Os"))) bool same_inputs(
    PaletteResult *entry, const ReliefPatch *patch, uint16_t id,
    unsigned fallback, unsigned spec, const int view[3], const HcSurfaceLamp *light)
{
    if (entry->patch==patch && entry->id==id && entry->fallback==fallback &&
        entry->spec==spec && (!spec || !memcmp(entry->half_vector,view,sizeof(entry->half_vector))) &&
        (light ? !memcmp(&entry->lamp,light,sizeof(*light)) : !entry->lamp.slots))
        return true;
    entry->patch=patch;
    entry->id=id;
    entry->fallback=fallback;
    entry->spec=spec;
    if (spec) memcpy(entry->half_vector,view,sizeof(entry->half_vector));
    if (light) entry->lamp=*light;
    else entry->lamp.slots=0;
    return false;
}

void hc_relief_load(unsigned map, unsigned patches, HcBuffer *arena)
{
    bank = NULL;
    memset(recent,0,sizeof(recent));
    hc_palette_reused=0;
    attachments = NULL;
#ifdef HC_NEAR32
    near_count=close_count=floor_count=0;
    close_offsets=NULL;
    clear_decoded();
    fallback_lights=NULL;
    fallback_ids=NULL;
    response_ids=NULL;
    detail_count=0;
#endif
    hc_relief_seen=0;
    hc_fallback_audit[0]=hc_fallback_audit[1]=0;
    for (unsigned i=0;i<6;++i) hc_light_audit[i]=0;
    memset(pulses,0,sizeof(pulses));
    for (unsigned i=0;i<8;++i) hc_relief_stats[i]=0;
    if (!arena || !arena->data) return;
    size_t first=(arena->used+3u)&~3u;
    if (first>arena->capacity) return;
    hc_relief_stats[1]=arena->capacity-first;
    HcSaturnDiscFile f={0};
    char name[]="MAP00.HBL";
    name[3]+=(char)(map/10);
    name[4]+=(char)(map%10);
    if (hc_saturn_disc_open(&f,name)!=HC_OK) return;
    unsigned bytes=f.bytes;
#ifdef HC_NEAR32
    const unsigned limit=1048576;
#else
    const unsigned limit=524288;
#endif
    if (bytes<2048 || bytes>limit || (bytes&2047) || bytes>arena->capacity-first) {
        hc_saturn_disc_close(&f);
        return;
    }
    uint8_t *dst=(uint8_t *)arena->data+first;
    for (unsigned i=0;i<bytes;i+=32768u) {
        unsigned n=bytes-i<32768u ? bytes-i : 32768u;
        HcBuffer work={dst+i,n,0};
        if (hc_saturn_disc_read(&f,i,n,&work)!=HC_OK || work.used!=n) {
            hc_saturn_disc_close(&f);
            return;
        }
    }
    hc_saturn_disc_close(&f);
    const ReliefBank *b=(const ReliefBank *)dst;
#ifdef HC_NEAR32
    /* JRLA keeps the original hardware palette and uses the duplicate
       adaptive color row for the unlit material response. */
    const bool packed=b->magic==0x4a524c43u;
    const bool compact=b->magic==0x4a524c42u || packed;
    const bool diffuse=b->magic==0x4a524c41u || compact;
    if (!diffuse && b->magic!=0x4a524c36u && b->magic!=0x4a524c37u && b->magic!=0x4a524c38u && b->magic!=0x4a524c39u) return;
#else
    if (b->magic!=0x4a524c32u) return;
#endif
    if (b->map!=map || b->patches!=patches ||
        b->stride!=sizeof(ReliefPatch) || b->count>4096u) return;
    unsigned len=sizeof(*b)+2u*patches+sizeof(ReliefPatch)*b->count;
#ifdef HC_NEAR32
    len=(len+3u)&~3u;
    if (len+4u+2u*patches>bytes) return;
    unsigned total=*(const uint32_t *)(dst+len);
    if (total>1024u) return;
    near_ids=(const uint16_t *)(dst+len+4u);
    len+=4u+((2u*patches+3u)&~3u);
    near_pool=(const NearTile *)(dst+len);
    len+=total*sizeof(NearTile);
    if (len+4u+2u*total>bytes) return;
    unsigned fine=*(const uint32_t *)(dst+len);
    if (fine>DECODE_LIMIT || fine>total) return;
    close_ids=(const uint16_t *)(dst+len+4u);
    len+=4u+((2u*total+3u)&~3u);
    close_pool=(const CloseTile *)(dst+len);
    if (packed) {
        const uint32_t *offsets=(const uint32_t *)(dst+len);
        if (len>bytes || !close_valid(offsets,fine,bytes-len)) return;
        close_offsets=offsets;
        len+=offsets[fine];
    } else len+=fine*sizeof(CloseTile);
    if (len>bytes || total*sizeof(HcLightGeometry)>bytes-len) return;
    near_geometry=(const HcLightGeometry *)(dst+len);
    len+=total*sizeof(HcLightGeometry);
    unsigned regions=0;
    if (b->magic==0x4a524c37u || b->magic==0x4a524c38u || b->magic==0x4a524c39u || diffuse) {
        if (bytes-len<4u) return;
        const uint16_t *info=(const uint16_t *)(dst+len);
        regions=info[0];
        unsigned links=info[1];
        len+=4;
        if (regions>64u || links>4096u || sizeof(HcFloorRegion)*regions+2u*links>bytes-len) return;
        floors=(const HcFloorRegion *)(dst+len);
        len+=regions*sizeof(HcFloorRegion);
        floor_links=(const uint16_t *)(dst+len);
        len+=2u*links;
        for (unsigned i=0;i<regions;++i) {
            const HcFloorRegion *f=floors+i;
            if (f->patch>=patches || !f->count || (unsigned)f->first+f->count>links ||
                f->left>=f->right || f->bottom>=f->top) return;
            const uint16_t *ids=floor_links+f->first;
            for (unsigned j=0;j<f->count;++j)
                if (ids[j]>=patches || ids[j]==f->patch || (j && ids[j]<=ids[j-1])) return;
        }
    }
    const SourceLight *extra = NULL;
    if (b->magic==0x4a524c38u || b->magic==0x4a524c39u || diffuse) {
        if (len>bytes || EXTRA_LIGHTS*sizeof(SourceLight)>bytes-len) return;
        extra=(const SourceLight *)(dst+len);
        len+=EXTRA_LIGHTS*sizeof(SourceLight);
        for (unsigned i=0;i<EXTRA_LIGHTS;++i)
            if (extra[i].radius>4096u || extra[i].duration) return;
    }
    const FallbackLight *fallback=NULL;
    const uint16_t *ids=NULL;
    const uint8_t *responses=NULL;
    if (compact) {
        /* JRLB uses one-based indices into a dense fallback table and
           stores two diffuse selectors per byte for each retained face. */
        if (len>bytes || bytes-len<2u) return;
        unsigned entries=*(const uint16_t *)(dst+len);
        len+=2;
        if (entries>total || 9u*total+entries*sizeof(FallbackLight)>bytes-len) return;
        ids=(const uint16_t *)(dst+len);
        for (unsigned i=0;i<total;++i) if (ids[i]>entries) return;
        len+=2u*total;
        if (entries) fallback=(const FallbackLight *)(dst+len);
        len+=entries*sizeof(FallbackLight);
        responses=dst+len;
        len+=7u*total;
    } else if (b->magic==0x4a524c39u || diffuse) {
        if (len>bytes || bytes-len<2u) return;
        unsigned entries=*(const uint16_t *)(dst+len);
        len+=2;
        if (entries) {
            if (entries!=total || entries*sizeof(FallbackLight)>bytes-len) return;
            fallback=(const FallbackLight *)(dst+len);
            len+=entries*sizeof(FallbackLight);
        }
    }
#endif
    if (len>bytes || hc_map_crc32(dst+16,len-16)!=b->crc) return;
#ifdef HC_NEAR32
    attachments=extra;
    fallback_lights=fallback;
    fallback_ids=ids;
    response_ids=responses;
    floor_count=regions;
    near_count=total;
    close_count=fine;
#endif
    arena->used=first+bytes;
    records=(const ReliefPatch *)(b->lookup+patches);
    bank=b;
    record_count=b->count;
    lookup=b->lookup;
    hc_relief_stats[0]=b->count;
}

/* Slot meanings match the verified source dependencies in the JRL2 bank. */
enum {
    FRAG = 10, STICKY, SUPERCOMBINE, RIFLE_BOLT, TAP_BOLT, CHARGED_BOLT,
    QUICKFLASH, OVERCHARGE, SHELL, ROCKET,
    FRAG_BODY, PLASMA_BODY, FUEL_EXHAUST, HOG_FLASH, TANK_FLASH, GHOST_BOLT,
    ROCKET_HOG_FLASH, BANSHEE_BOLT, BANSHEE_EXHAUST, SHADE_BOLT
};
_Static_assert(SHADE_BOLT+1==BASE_LIGHTS+EXTRA_LIGHTS && SHADE_BOLT<32, "Light mask width");

static inline bool muzzle_slot(unsigned slot)
{
    return slot<8u || slot==HOG_FLASH || slot==TANK_FLASH || slot==ROCKET_HOG_FLASH;
}

/* Keep short stationary events for one shared presentation. Travelling
   bolts refresh every simulation tick and never leave a trail of lights. */
static bool expired(const Pulse *q, uint32_t tick)
{
    unsigned age=tick-q->start;
    if (!q->lamp.radius) return true;
    if (q->pending && age<HC_MUZZLE_LATCH_TICKS) return false;
    return q->lamp.duration ? age>=q->lamp.duration : age!=0;
}

static void record_pulse(unsigned slot, HcCollisionPoint pos, uint32_t tick, uint8_t actor, bool terminal)
{
    if (!bank || slot>=BASE_LIGHTS+EXTRA_LIGHTS || (slot>=BASE_LIGHTS && !attachments)) return;
    SourceLight lamp=slot<BASE_LIGHTS ? bank->lamps[slot] : attachments[slot-BASE_LIGHTS];
    if (!lamp.radius) return;
    bool muzzle=muzzle_slot(slot);
    bool latch=muzzle || terminal || slot==FRAG;
    unsigned at=4, smallest=0;
    for (unsigned j=0;j<4;j++) {
        const Pulse *q=&pulses[j];
        if (expired(q,tick)) {
            if (at==4) at=j;
        } else if (muzzle && q->actor==actor && muzzle_slot(q->slot)) {
            at=j;
            break;
        }
        if (q->lamp.radius<pulses[smallest].lamp.radius) smallest=j;
    }
    if (at==4) {
        if (lamp.radius<pulses[smallest].lamp.radius) return;
        at=smallest;
    }
    pulses[at]=(Pulse){{pos.x>>9,pos.y>>9,pos.z>>9},tick,lamp,(uint8_t)slot,actor,latch,0,0};
    /* Both frag attachments start on the same tick at the same point.
       Keep them together so a full queue cannot discard just the flash. */
    if (slot==FRAG && bank->lamps[QUICKFLASH].radius) {
        hc_relief_seen|=1u<<QUICKFLASH;
        ++hc_relief_stats[5];
    }
    hc_relief_stats[muzzle?4:((slot>=FRAG && slot<=SUPERCOMBINE) ||
                    slot==SHELL || slot==ROCKET)?5:6]++;
    hc_relief_seen |= 1u<<slot;
}

static void pulse(unsigned slot, HcCollisionPoint pos, uint32_t tick)
{
    record_pulse(slot,pos,tick,HC_MATCH_NO_SLOT,false);
}

void hc_relief_projectile(const HcMatchProjectile *p, HcCollisionPoint pos, uint32_t tick, bool terminal)
{
    if (!bank) return;
    unsigned slot;
    if (p->vehicle_weapon) {
        switch (p->vehicle_weapon) {
            case HC_VEH_WEP_GHOST_PLASMA: slot=GHOST_BOLT; break;
            case HC_VEH_WEP_BANSHEE_PLASMA: slot=BANSHEE_BOLT; break;
            case HC_VEH_WEP_BANSHEE_FUEL_ROD: slot=BANSHEE_EXHAUST; break;
            case HC_VEH_WEP_SHADE_TURRET: slot=SHADE_BOLT; break;
            default: return;
        }
    } else if (p->weapon==HC_PLASMA_PISTOL)
        slot=p->bolt==HC_BOLT_PLASMA_CHARGED ? CHARGED_BOLT : TAP_BOLT;
    else if (p->weapon==HC_PLASMA_RIFLE) slot=RIFLE_BOLT;
    else if (p->weapon==HC_FUEL_ROD) slot=FUEL_EXHAUST;
    else if (p->weapon==HC_FLAMETHROWER && terminal) slot=HC_FLAMETHROWER;
    else return;
    record_pulse(slot,pos,tick,p->owner,terminal);
}

/* Rotate the cooked first-person marker without changing the simulated
   origin, the projectile path or any third-person attachment. */
static HcCollisionPoint plasma_light(const HcMatch *m, unsigned actor,
                                     HcCollisionPoint eye_pos, bool charge)
{
    if (actor>=HC_ACTORS || m->actors[actor].kind!=HC_HUMAN) return eye_pos;
    const int16_t *v=hc_saturn_plasma_offset(charge);
    if (!v) return eye_pos;
    const HcMatchActor *a=&m->actors[actor];
    jo_fixed cy=jo_cos_angle((jo_angle)a->yaw), sy=jo_sin_angle((jo_angle)a->yaw);
    jo_fixed cp=jo_cos_angle((jo_angle)a->pitch), sp=jo_sin_angle((jo_angle)a->pitch);
    int32_t flat=jo_fixed_mult(v[0],cp)-jo_fixed_mult(v[2],sp);
    HcCollisionPoint at=eye_pos;
    at.x+=jo_fixed_mult(flat,cy)-jo_fixed_mult(v[1],sy);
    at.y+=jo_fixed_mult(flat,sy)+jo_fixed_mult(v[1],cy);
    at.z+=jo_fixed_mult(v[0],sp)+jo_fixed_mult(v[2],cp);
    /* A gun sprite can overlap a wall. Do not put the light behind it. */
    HcSweepHit hit;
    if (hc_collision_sweep(m->config.collision,eye_pos,at,(HcSweepBody){0,0},
                           m->config.collision_scratch,&hit)!=HC_OK || hit.hit)
        return eye_pos;
    return at;
}

void hc_relief_events(const HcMatchEvents *events, const HcMatch *match)
{
    if (!bank) return;
    const uint32_t tick=match->tick;
    for (unsigned i=0;i<events->count;i++) {
        const HcMatchEvent *e=&events->items[i];
        unsigned slot;
        HcCollisionPoint pos=e->position;
        if (e->kind==HC_MATCH_SPAWNED || e->kind==HC_MATCH_WEAPON_SELECTED) {
            for (unsigned j=0;j<4;j++)
                if (muzzle_slot(pulses[j].slot) && pulses[j].actor==e->actor) pulses[j].lamp.radius=0;
            continue;
        }
        if (e->vehicle_weapon) {
            if (e->kind==HC_MATCH_DETONATED && e->vehicle_weapon==HC_VEH_WEP_SCORPION_CANNON)
                slot=SHELL;
            else if (!attachments) continue;
            else if (e->kind==HC_MATCH_DETONATED && e->vehicle_weapon==HC_VEH_WEP_ROCKET_WARTHOG)
                slot=ROCKET;
            else if (e->kind==HC_MATCH_FIRED) {
                switch (e->vehicle_weapon) {
                    case HC_VEH_WEP_WARTHOG_CHAINGUN: slot=HOG_FLASH; break;
                    case HC_VEH_WEP_ROCKET_WARTHOG: slot=ROCKET_HOG_FLASH; break;
                    case HC_VEH_WEP_SCORPION_CANNON:
                    case HC_VEH_WEP_SCORPION_COAX: slot=TANK_FLASH; break;
                    default: continue;
                }
            } else continue;
        } else if (e->kind==HC_MATCH_FIRED && e->weapon<8) slot=e->weapon;
        else if (e->kind==HC_MATCH_GRENADE_DETONATED && e->grenade<=1) {
            slot=FRAG+e->grenade;
            /* The grenade sweep is a point. Sample the emitter at the
               source body's center above the actual supporting surface. */
            int radius=match->config.rules->grenades[e->grenade].radius;
            if (radius>0 && radius<=65536) {
                pos.x+=(e->impact_normal[0]*radius)>>15;
                pos.y+=(e->impact_normal[1]*radius)>>15;
                pos.z+=(e->impact_normal[2]*radius)>>15;
            }
        } else if (e->kind==HC_MATCH_SUPERCOMBINE) slot=SUPERCOMBINE;
        else if (e->kind==HC_MATCH_DETONATED && e->weapon==HC_ROCKET_LAUNCHER) slot=ROCKET;
        else continue;
        if (slot==HC_PLASMA_PISTOL) pos=plasma_light(match,e->actor,pos,false);
        record_pulse(slot,pos,tick,e->actor,false);
    }
    /* Grenades have their own projectile attachments. Use the final
       simulation position, including the moving host of a stuck grenade. */
    if (attachments) {
        for (unsigned j=0;j<HC_MATCH_GRENADE_PROJECTILES;++j) {
            const HcMatchGrenadeProjectile *g=&match->thrown[j];
            if (g->state!=HC_GRENADE_FREE && g->type<=1)
                pulse(FRAG_BODY+g->type,g->position,tick);
        }
    }
    const HcMatchPlasmaTrigger *trigger=match->config.rules->plasma_trigger;
    if (!trigger) return;
    for (unsigned i=0;i<HC_ACTORS;i++) {
        const HcMatchActor *a=&match->actors[i];
        if (!a->alive || a->active_weapon>=2) continue;
        const HcMatchWeapon *w=&a->weapons[a->active_weapon];
        HcCollisionPoint origin;
        if (w->id==HC_PLASMA_PISTOL && w->charge_ticks>trigger->charge_ticks &&
            hc_match_camera(match,(uint8_t)i,&origin)==HC_OK)
            pulse(OVERCHARGE,plasma_light(match,i,origin,true),tick);
    }
}

static int reverse_view[3];

void hc_relief_camera(HcCollisionPoint p, HcCollisionPoint reverse, uint32_t tick, unsigned view)
{
    reverse_view[0]=reverse.x;
    reverse_view[1]=reverse.y;
    reverse_view[2]=reverse.z;
    eye[0]=p.x>>9; eye[1]=p.y>>9; eye[2]=p.z>>9;
    evaluated=0;
#ifdef HC_NEAR32
    fallback_evaluated=0;
#endif
#ifdef HC_NEAR32
    if (view<HC_VIEWS) floor_eye[view]=p;
    detail_count=0;
#endif
    if (view) return;
    pulse_count=0;
    for (unsigned j=0;j<4;j++) {
        Pulse *q=pulses+j;
        if (expired(q,tick)) { q->lamp.radius=0; continue; }
        unsigned age=tick-q->start;
        q->gain=hc_light_gain(age,q->lamp.duration,q->pending,HC_MUZZLE_LATCH_TICKS);
        if (q->slot==FRAG && bank->lamps[QUICKFLASH].radius) {
            q->flash=hc_light_gain(age,bank->lamps[QUICKFLASH].duration,q->pending,HC_MUZZLE_LATCH_TICKS);
            if (q->flash) hc_light_audit[0]|=1u<<QUICKFLASH;
        }
        if (q->pending && age) ++hc_light_audit[4];
        q->pending=0;
        pulse_count=j+1;
        hc_light_audit[0]|=1u<<q->slot;
    }
}

void hc_relief_batch(uint32_t offset)
{
    phase^=1u;
    scratch=offset+phase*768u;
    used=0;
#ifdef HC_NEAR32
    pending_count=0;
    detail_count=0;
#endif
    last_id=0xffff;
}

static inline unsigned magnitude(int x) { return x<0 ? (unsigned)-x : (unsigned)x; }
static unsigned unit(int v[3], unsigned radius)
{

    /* Inputs are bounded to a local light or eye neighborhood. */
    unsigned sum=(unsigned)(v[0]*v[0]+v[1]*v[1]+v[2]*v[2]);
    /* A corner of the bounding cube can lie outside the sphere.
       Reject it before either divide. All radii fit in 12 bits plus one. */
    if (radius && sum>=radius*radius) return 0;
    unsigned m=jo_sqrt(sum);
    if (!m) return 0;
    unsigned inv=(unsigned)jo_int_div(32768,(int)m);
    for (int i=0;i<3;i++) v[i]=(v[i]*(int)inv)>>8;
    return m;
}

static __attribute__((optimize("O2"))) uint16_t bind_record(uint16_t id, uint16_t original, const ReliefPatch *detail, const int16_t *crop, uint16_t *defer, const uint16_t *baked)
{
    /* The caller already admitted id against the same patch bank. */
    if (!bank) return original;
    if (id==last_id) return last_palette;
    last_id=id;
    last_palette=original;
    if (used>=24u) return original;
#ifdef HC_NEAR32
    if ((detail || defer) && evaluated>=24u && (detail || !pulse_count || lookup[id])) return original;
#else
    (void)defer;
    if (evaluated>=24u) return original;
#endif
    const ReliefPatch *p=detail;
    const FallbackLight *base_light=NULL;
    if (!p) {
        unsigned idx=lookup[id];
        if (idx>record_count) return original;
        if (idx) p=&records[idx-1];
        else {
#ifdef HC_NEAR32
            /* JRL9 supplies a separate palette for the low-resolution draw.
               Static shading stays baked. Never transfer the larger palette. */
            if (!pulse_count || !fallback_lights) return original;
            unsigned n=near_ids[id]-1u;
            if (n>=near_count) return original;
            unsigned row=n;
            if (fallback_ids) {
                if (!fallback_ids[n]) return original;
                row=fallback_ids[n]-1u;
            }
            if (!fallback_lights[row].color[0]) return original;
            p=&near_pool[n].record;
            base_light=fallback_lights+row;
#else
            return original;
#endif
        }
    }
    const int16_t *center=crop ? crop : p->center;
    unsigned shift=(detail || base_light) ? p->position_shift : 0;
    if (shift>7u) return original;
    const int scale=1<<shift;
    int view[3];
    unsigned extent=0;
    for (unsigned i=0;i<3;i++) {
        view[i]=eye[i]-scale*p->center[i];
        if (!pulse_count && magnitude(view[i])>1280u) return original;
        extent+=magnitude(view[i]);
    }
    unsigned spec=base_light ? 0u : p->specular;
    if (extent>1024u || !(p->key[0]|p->key[1]|p->key[2])) spec=0;
    else if (extent>512u) spec=spec*(1024u-extent)>>9;
    if (!spec && !pulse_count) return original;
    HcSurfaceLamp lamps[4];
    unsigned count=0, contributors=0;
    for (unsigned j=0;j<pulse_count;j++) {
        const Pulse *q=&pulses[j];
        unsigned radius=q->lamp.radius;
        if (!radius || radius>4096u) continue;
        int d[3];
        unsigned i;
        for (i=0;i<3;i++) {
            d[i]=q->p[i]-scale*center[i];
            if (magnitude(d[i])>=radius) break;
        }
        if (i<3) continue;
        unsigned dist=unit(d,radius);
        if (!dist || dist>=radius) continue;
        unsigned k=((256u-(unsigned)jo_int_div((int)(dist<<8),(int)radius))*q->gain)>>8;
        if (!k) continue;
        HcSurfaceLamp *lamp=&lamps[count++];
        lamp->slots=1u<<q->slot;
        for (i=0;i<3;i++) {
            lamp->direction[i]=d[i];
            lamp->rgb[i]=(q->lamp.rgb[i]*k)>>8;
        }
        if (q->flash) {
            const SourceLight *flash=&bank->lamps[QUICKFLASH];
            if (dist<flash->radius) {
                unsigned f=((256u-(unsigned)jo_int_div((int)(dist<<8),flash->radius))*q->flash)>>8;
                if (f) lamp->slots|=1u<<QUICKFLASH;
                /* Sum energy before reducing to the destination RGB555. */
                for (i=0;i<3;i++) lamp->rgb[i]+=(flash->rgb[i]*f)>>8;
            }
        }
    }
    if (!spec && !count) return original;
#ifdef HC_NEAR32
    if (base_light) {
        if (defer) {
            last_id=0xffff;
            if (pending_count<16u)
                pending_lights[pending_count++]=(PendingLight){defer,id};
            return original;
        }
        ++fallback_evaluated;
    } else
#endif
        ++evaluated;
    if (spec) {
        if (!unit(view,0)) spec=0;
        else if (attachments) {
            /* A clipped floor can cover the screen with its center behind
               the eye. Fade the center's highlight by squared alignment
               with this camera. Keep the material normal, light direction,
               baked color and local light response unchanged. */
            int dot=view[0]*reverse_view[0]+view[1]*reverse_view[1]+view[2]*reverse_view[2];
            if (dot<=0) spec=0;
            else if (dot<16384) {
                unsigned k=(unsigned)dot>>6;
                spec=(spec*k*k+32768u)>>16;
            }
        }
        if (spec) {
            for (unsigned i=0;i<3;i++) view[i]+=p->key[i];
            if (!unit(view,0)) spec=0;
        }
    }
    /* With no lamp, even a fully aligned highlight of strength four
       rounds to zero in every RGB555 channel (4*255 < 1024). Keep the
       admission budget and statistics identical to a full evaluation. */
    if (!count && spec<=4u) {
        ++hc_relief_stats[2];
        return original;
    }
    PaletteResult *entry=NULL;
    uint16_t local[16];
    uint16_t *table=local;
    unsigned diff=0, changed=0;
    if (count<=1u) {
        entry=recent+((id^(id>>4))&15u);
        table=entry->palette;
        if (same_inputs(entry,p,id,base_light!=NULL,spec,view,count ? lamps : NULL)) {
            diff=entry->different;
            contributors=entry->contributors;
            changed=contributors!=0;
            ++hc_palette_reused;
            goto submit_palette;
        }
    }
    memset(table,0,sizeof(local));
    const uint8_t *selectors=NULL;
    const ReliefPatch *material=NULL;
#ifdef HC_NEAR32
    if (count && !detail && response_ids) {
        unsigned n=near_ids[id]-1u;
        if (n<near_count) {
            selectors=response_ids+7u*n;
            material=&near_pool[n].record;
        }
    }
#endif
    for (unsigned i=0;i<14;i++) {
        unsigned c=base_light ? base_light->color[i] : baked ? baked[i+1] : p->color[i];
        if (!(c&32768u)) continue;
        unsigned channel=i;
        if (base_light) {
            unsigned pair=base_light->selector[i>>1];
            channel=(i&1u) ? pair&15u : pair>>4;
            if (channel>=14u) { table[i+1]=(uint16_t)c; continue; }
        }
        const int8_t *n=p->normal[channel];
        int s=0;
        if (spec) {
            s=n[0]*view[0]+n[1]*view[1]+n[2]*view[2];
            /* For dot <= 3/4 the sixteenth power times 255 is below 3.
               This shortcut cannot be used when lamp energy participates
               in the same rounding operation. */
            if (!count && s<=12288) {
                table[i+1]=(uint16_t)c;
                continue;
            }
            if (s<0) s=0;
            if (s>16384) s=16384;
            for (unsigned j=0;j<4;j++) s=(s*s)>>14;
            s=(s*spec)>>14;
        }
        if (!count) {
            unsigned out=c;
            if (s>4) {
                unsigned r=(c&31u)+((s*p->tint[0]+1024)>>11);
                unsigned g=((c>>5)&31u)+((s*p->tint[1]+1024)>>11);
                unsigned b=((c>>10)&31u)+((s*p->tint[2]+1024)>>11);
                out=32768u|(r>31u?31u:r)|((g>31u?31u:g)<<5)|((b>31u?31u:b)<<10);
                diff|=out^c;
            }
            table[i+1]=(uint16_t)out;
            continue;
        }
        unsigned energy[3];
        unsigned lit=hc_surface_energy(lamps,count,n,energy);
        /* Static lighting and specular use the existing hardware color.
           An additional light hits the material before static shadowing. */
        unsigned response=baked ? p->color[i] : c;
        if (lit && selectors) {
            unsigned pair=selectors[i>>1];
            unsigned key=(i&1u) ? pair&15u : pair>>4;
            if (key<14u) response=material->color[key];
        }
        unsigned out=32768;
        for (unsigned j=0;j<3;j++) {
            unsigned v=(c>>(j*5))&31;
            unsigned add=(s*p->tint[j]+((energy[j]*((response>>(j*5))&31u))>>11)+1024)>>11;
            if (lit) {
                unsigned base=v+((s*p->tint[j]+1024)>>11);
                if (base<31 && v+add>base) { changed=1; contributors|=lit; }
            }
            v+=add;
            out|=(v>31?31:v)<<(j*5);
        }
        table[i+1]=(uint16_t)out;
        diff|=out^c;
    }
    if (entry) {
        entry->different=diff;
        entry->contributors=contributors;
    }
submit_palette:
    hc_relief_stats[2]++;
    if (!diff) return original;
    hc_relief_stats[3]++;
    if (changed) {
        hc_relief_stats[7]++;
        hc_light_audit[1]|=contributors;
        if (base_light) {
            hc_fallback_audit[0]|=contributors;
            ++hc_fallback_audit[1];
        }
        if (detail) {
            if (crop) ++hc_light_audit[5];
            hc_light_audit[2]|=contributors;
            hc_light_audit[3]++;
        }
    }
    uint32_t at=scratch+32u*used++;
    volatile uint16_t *target=(volatile uint16_t *)(JO_VDP1_VRAM+at);
    for (unsigned i=0;i<16;i++) target[i]=table[i];
    last_palette=(uint16_t)(at>>3);
    return last_palette;
}


uint16_t hc_relief_bind(uint16_t id, uint16_t original, uint16_t *destination)
{
    /* During quiet frames a base patch with no relief record cannot
       change its palette. Avoid opening the lighting loop for every
       visible face. Keep adjacent reuse scoped to the last ID. */
    if (!bank) return original;
    if (!pulse_count && id!=last_id && (evaluated>=24u || !lookup[id])) {
        last_id=id;
        last_palette=original;
        return original;
    }
    return bind_record(id,original,NULL,NULL,destination,NULL);
}

#ifdef HC_NEAR32
void hc_relief_finish_batch(void)
{
    last_id=0xffff;
    for (unsigned i=0;i<pending_count && used<24u && fallback_evaluated<8u;++i) {
        const PendingLight *request=pending_lights+i;
        uint16_t *out=request->destination;
        *out=bind_record(request->id,*out,NULL,NULL,NULL,NULL);
    }
    pending_count=0;
    last_id=0xffff;
}
#endif

#ifdef HC_NEAR32
const HcFloorRegion *hc_relief_floor(unsigned view, const uint16_t **links)
{
    if (!floor_count || view>=HC_VIEWS) return NULL;
    const HcCollisionPoint p=floor_eye[view];
    const int x=p.x>>9, y=p.y>>9, z=p.z>>9;
    const HcFloorRegion *best=NULL;
    for (unsigned j=0;j<floor_count;++j) {
        const HcFloorRegion *f=floors+j;
        if (z<=f->height || (best && best->height>=f->height)) continue;
        if (x>f->left && x<f->right && y>f->bottom && y<f->top) best=f;
    }
    if (best) *links=floor_links+best->first;
    return best;
}

const uint32_t *hc_near_lookup(uint16_t id)
{
    if (!near_count) return NULL;
    unsigned n=near_ids[id];
    return n && n<=near_count ? near_pool[n-1].clut_and_pixels : NULL;
}

/* Called only after a successful near lookup. A missing crop uses the
   original 32-square tile, with its own matching palette and normal table. */
bool hc_close_present(uint16_t id)
{
    if (!close_count) return false;
    unsigned n=near_ids[id];
    if (!n || n>near_count) return false;
    unsigned k=close_ids[n-1];
    return k && k<=close_count;
}

uint16_t hc_near_light(uint16_t id, uint16_t original, bool close_crop,
                       const PackedPatchCoord *corners, bool quad)
{
    unsigned n=near_ids[id]-1;
    const ReliefPatch *p=close_crop ? (const ReliefPatch *)close_data(close_ids[n]-1u) : &near_pool[n].record;
    if (!p->color[0] || (!pulse_count && !p->specular)) return original;
    int16_t sample[3];
    const int16_t *crop=NULL;
    if (pulse_count && corners && hc_crop_center(&near_geometry[n],corners,quad,sample))
        crop=sample;
    /* A pulse can depend on the clipped center. Only share camera lighting
       on the very same immutable record, including its resolution. */
    if (!pulse_count)
        for (unsigned j=0;j<detail_count;++j)
            if (detail_key[j]==p) return detail_clut[j];
    /* A detail palette has different indices from the same ID's fallback. */
    last_id=0xffff;
    const uint16_t *baked=NULL;
    if (bank->magic==0x4a524c41u || bank->magic==0x4a524c42u || bank->magic==0x4a524c43u)
        baked=close_crop ? (const uint16_t *)(close_data(close_ids[n]-1u)+21u) : near_pool[n].palette;
    uint16_t result=bind_record(id,original,p,crop,NULL,baked);
    if (!pulse_count && result!=original && detail_count<DETAIL_PALETTES) {
        detail_key[detail_count]=p;
        detail_clut[detail_count++]=result;
    }
    last_id=0xffff;
    return result;
}
#endif
