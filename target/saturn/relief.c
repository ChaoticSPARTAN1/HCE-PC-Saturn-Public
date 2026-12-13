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
typedef struct { ReliefPatch record; uint32_t clut_and_pixels[136]; } NearTile;
_Static_assert(sizeof(NearTile)==628, "Near tile wire layout");
static const uint16_t *near_ids;
static const NearTile *near_pool;
static const FallbackLight *fallback_lights;
/* The current VDP1 command array stays valid until the batch is submitted.
   Defer optional dimmer surfaces until all primary palettes are bound. */
typedef struct { uint16_t *destination; uint16_t id; } PendingLight;
static PendingLight pending_lights[16];
static unsigned pending_count, fallback_evaluated;
static unsigned near_count;
typedef struct { ReliefPatch record; uint32_t clut_and_pixels[520]; } CloseTile;
_Static_assert(sizeof(CloseTile)==2164, "Close texture wire layout");
static const uint16_t *close_ids;
static const CloseTile *close_pool;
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

void hc_relief_load(unsigned map, unsigned patches, HcBuffer *arena)
{
    bank = NULL;
    attachments = NULL;
#ifdef HC_NEAR32
    near_count=close_count=floor_count=0;
    fallback_lights=NULL;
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
    if (b->magic!=0x4a524c36u && b->magic!=0x4a524c37u && b->magic!=0x4a524c38u && b->magic!=0x4a524c39u) return;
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
    if (fine>224u || fine>total) return;
    close_ids=(const uint16_t *)(dst+len+4u);
    len+=4u+((2u*total+3u)&~3u);
    close_pool=(const CloseTile *)(dst+len);
    len+=fine*sizeof(CloseTile);
    if (len>bytes || total*sizeof(HcLightGeometry)>bytes-len) return;
    near_geometry=(const HcLightGeometry *)(dst+len);
    len+=total*sizeof(HcLightGeometry);
    unsigned regions=0;
    if (b->magic==0x4a524c37u || b->magic==0x4a524c38u || b->magic==0x4a524c39u) {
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
    if (b->magic==0x4a524c38u || b->magic==0x4a524c39u) {
        if (len>bytes || EXTRA_LIGHTS*sizeof(SourceLight)>bytes-len) return;
        extra=(const SourceLight *)(dst+len);
        len+=EXTRA_LIGHTS*sizeof(SourceLight);
        for (unsigned i=0;i<EXTRA_LIGHTS;++i)
            if (extra[i].radius>4096u || extra[i].duration) return;
    }
    const FallbackLight *fallback=NULL;
    if (b->magic==0x4a524c39u) {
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
            hc_match_camera(match,(uint8_t)i,&origin)==HC_OK) pulse(OVERCHARGE,origin,tick);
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
static unsigned unit(int v[3])
{

    /* Inputs are bounded to a local light or eye neighborhood. */
    unsigned sum=(unsigned)(v[0]*v[0]+v[1]*v[1]+v[2]*v[2]);
    unsigned m=jo_sqrt(sum);
    if (!m) return 0;
    JO_SH2_DVSR=(int)m;
    JO_SH2_DVDNT=32768;
    unsigned inv=(unsigned)JO_SH2_DVDNT;
    for (int i=0;i<3;i++) v[i]=(v[i]*(int)inv)>>8;
    return m;
}

static __attribute__((optimize("O2"))) uint16_t bind_record(uint16_t id, uint16_t original, const ReliefPatch *detail, const int16_t *crop, uint16_t *defer)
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
            if (n>=near_count || !fallback_lights[n].color[0]) return original;
            p=&near_pool[n].record;
            base_light=fallback_lights+n;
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
    int light[3]={0,0,0};
    unsigned power=0, rgb[3]={0,0,0}, contributors=0;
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
        unsigned dist=unit(d);
        if (!dist || dist>=radius) continue;
        unsigned k=((256u-((dist<<8)/radius))*q->gain)>>8;
        if (!k) continue;
        bool shared=power && d[0]==light[0] && d[1]==light[1] && d[2]==light[2];
        if (!shared && k<=power) continue;
        if (!shared) contributors=0;
        if (k>power) power=k;
        contributors|=1u<<q->slot;
        for (i=0;i<3;i++) {
            light[i]=d[i];
            unsigned value=(q->lamp.rgb[i]*k)>>8;
            rgb[i]=shared ? rgb[i]+value : value;
        }
        if (q->flash) {
            const SourceLight *flash=&bank->lamps[QUICKFLASH];
            if (dist<flash->radius) {
                unsigned f=((256u-((dist<<8)/flash->radius))*q->flash)>>8;
                if (f) contributors|=1u<<QUICKFLASH;
                /* Sum energy before reducing to the destination RGB555. */
                for (i=0;i<3;i++) rgb[i]+=(flash->rgb[i]*f)>>8;
            }
        }
    }
    if (!spec && !power) return original;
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
        if (!unit(view)) spec=0;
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
            if (!unit(view)) spec=0;
        }
    }
    uint16_t table[16]={0};
    unsigned diff=0, changed=0;
    for (unsigned i=0;i<14;i++) {
        unsigned c=base_light ? base_light->color[i] : p->color[i];
        if (!(c&32768u)) continue;
        unsigned channel=i;
        if (base_light) {
            unsigned pair=base_light->selector[i>>1];
            channel=(i&1u) ? pair&15u : pair>>4;
            if (channel>=14u) { table[i+1]=(uint16_t)c; continue; }
        }
        const int8_t *n=p->normal[channel];
        int s=0,d=0;
        if (spec) {
            s=n[0]*view[0]+n[1]*view[1]+n[2]*view[2];
            if (s<0) s=0;
            if (s>16384) s=16384;
            for (unsigned j=0;j<4;j++) s=(s*s)>>14;
            s=(s*spec)>>14;
        }
        if (power) {
            d=n[0]*light[0]+n[1]*light[1]+n[2]*light[2];
            if (d<0) d=0;
        }
        unsigned out=32768;
        for (unsigned j=0;j<3;j++) {
            unsigned v=(c>>(j*5))&31;
            unsigned add=(s*p->tint[j]+((d*rgb[j]*v)>>11)+1024)>>11;
            if (d) {
                unsigned base=v+((s*p->tint[j]+1024)>>11);
                if (base<31 && v+add>base) changed=1;
            }
            v+=add;
            out|=(v>31?31:v)<<(j*5);
        }
        table[i+1]=(uint16_t)out;
        diff|=out^c;
    }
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
    return bind_record(id,original,NULL,NULL,destination);
}

#ifdef HC_NEAR32
void hc_relief_finish_batch(void)
{
    last_id=0xffff;
    for (unsigned i=0;i<pending_count && used<24u && fallback_evaluated<8u;++i) {
        const PendingLight *request=pending_lights+i;
        uint16_t *out=request->destination;
        *out=bind_record(request->id,*out,NULL,NULL,NULL);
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
const uint32_t *hc_close_lookup(uint16_t id)
{
    if (!close_count) return NULL;
    unsigned n=near_ids[id];
    if (!n || n>near_count) return NULL;
    unsigned k=close_ids[n-1];
    return k && k<=close_count ? close_pool[k-1].clut_and_pixels : NULL;
}

uint16_t hc_near_light(uint16_t id, uint16_t original, bool close_crop,
                       const PackedPatchCoord *corners, bool quad)
{
    unsigned n=near_ids[id]-1;
    const ReliefPatch *p=close_crop ? &close_pool[close_ids[n]-1].record : &near_pool[n].record;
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
    uint16_t result=bind_record(id,original,p,crop,NULL);
    if (!pulse_count && result!=original && detail_count<DETAIL_PALETTES) {
        detail_key[detail_count]=p;
        detail_clut[detail_count++]=result;
    }
    last_id=0xffff;
    return result;
}
#endif
