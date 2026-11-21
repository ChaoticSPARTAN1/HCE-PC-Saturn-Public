#ifndef HC_CORE_H
#define HC_CORE_H
#include <stddef.h>
#include <stdint.h>

enum { HC_ACTORS = 4, HC_HUMANS = 2, HC_VIEWS = 2, HC_MAPS = 19,
       HC_WEAPONS = 10, HC_GRENADES = 2, HC_PROFILE_NAME = 11 };
typedef enum { HC_OK, HC_INVALID_ARGUMENT, HC_NOT_IMPLEMENTED,
    HC_MISSING_SOURCE, HC_UNSUPPORTED_VERSION, HC_CAPACITY,
    HC_NOT_READY, HC_IO_ERROR, HC_INTEGRITY, HC_SCOPE_UNRESOLVED } HcStatus;
typedef enum { HC_XBOX, HC_PC } HcEdition;
typedef enum { HC_GAMEPLAY, HC_DIAGNOSTIC } HcSessionKind;
typedef enum { HC_GAME_SLAYER, HC_GAME_CTF } HcGameMode;
typedef enum { HC_EMPTY, HC_HUMAN, HC_BOT } HcActorKind;
typedef struct { uint8_t humans, bots; HcSessionKind kind; } HcRoster;
typedef struct { HcActorKind actors[HC_ACTORS]; uint8_t views; } HcRosterLayout;
typedef struct { const void *data; size_t bytes; } HcBytes;
typedef struct { void *data; size_t capacity; size_t used; } HcBuffer;
typedef struct { uint32_t index, generation; } HcHandle;
typedef struct { uint8_t sha256[32]; } HcHash;
typedef struct {
    HcEdition edition; HcHash cache_hash, dependency_hash, recipe_hash;
    uint32_t tag_id, tag_class; const char *tag_path;
} HcProvenance;
/* Source coordinates remain untouched until a reviewed conversion recipe exists. */
typedef struct { double x, y, z; } HcSourcePoint;
typedef struct { HcSourcePoint position; double rotation[4], scale; } HcSourceTransform;
typedef enum { HC_GEOMETRY, HC_COLLISION, HC_PVS, HC_PLACEMENT, HC_MATERIAL,
    HC_LIGHTMAP, HC_MODEL, HC_SKELETON, HC_ANIMATION, HC_EFFECT,
    HC_AUDIO, HC_TUNING, HC_NAVIGATION, HC_UI_RESOURCE } HcResourceKind;
typedef struct {
    HcProvenance provenance; HcResourceKind kind; HcBytes canonical_payload;
    const HcHandle *dependencies; size_t dependency_count;
} HcResource;
typedef enum { HC_WORK_LOW, HC_WORK_HIGH, HC_VDP1, HC_VDP2, HC_SOUND,
    HC_MEMORY_POOLS } HcMemoryPool;
typedef struct { HcBuffer pools[HC_MEMORY_POOLS]; uint32_t simulation_tick_us;
    uint32_t seed; HcRoster roster; } HcRuntimeConfig;
typedef struct {
    HcRuntimeConfig config; HcRosterLayout layout; uint64_t tick;
    uint8_t configured, resources_ready;
} HcRuntime;
/* No heap ownership: caller supplies persistent arenas before a match. */
HcStatus hc_roster_layout(HcRoster roster, HcRosterLayout *out);
HcStatus hc_runtime_configure(HcRuntime *runtime, const HcRuntimeConfig *config);
const char *hc_status_name(HcStatus status);

typedef struct { const char *name, *cache_id, *filename; HcEdition edition; } HcMap;
extern const HcMap hc_maps[HC_MAPS];
typedef enum { HC_PISTOL, HC_ASSAULT_RIFLE, HC_SNIPER_RIFLE, HC_ROCKET_LAUNCHER,
    HC_NEEDLER, HC_PLASMA_RIFLE, HC_SHOTGUN, HC_PLASMA_PISTOL,
    HC_FUEL_ROD, HC_FLAMETHROWER } HcWeaponId;
typedef enum { HC_FRAG, HC_PLASMA_GRENADE } HcGrenadeId;
typedef enum { HC_WARTHOG_XBOX, HC_WARTHOG_PC, HC_ROCKET_WARTHOG,
    HC_GHOST_XBOX, HC_GHOST_PC, HC_SCORPION, HC_BANSHEE, HC_GUN_TURRET,
    HC_WRAITH, HC_PELICAN, HC_SPIRIT, HC_VEHICLE_COUNT } HcVehicleId;
/* These descriptors identify scope, never numerical tuning or drivable claims. */
typedef struct { const char *id; HcEdition edition; HcStatus source_status; } HcDomain;
extern const HcDomain hc_weapons[HC_WEAPONS];
extern const HcDomain hc_vehicles[HC_VEHICLE_COUNT];
#endif
