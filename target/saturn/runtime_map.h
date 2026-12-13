#ifndef HC_SATURN_RUNTIME_MAP_H
#define HC_SATURN_RUNTIME_MAP_H

#include "disc_io.h"
#include "hc/map_bank.h"
#include "hc/collision_materials.h"
#include "hc/sim.h"
#include "hc/visibility.h"

typedef struct {
    HcSaturnDiscFile geometry_file, texture_file;
    HcMapBank bank;
    HcMapTextures textures;
    HcCollisionWireView collision;
    HcCollisionMaterials contact_materials;
    HcVisibilityView visibility;
    HcMapPortals portals;
    HcMapTable materials, ladders, source_spawns;
    HcMapPickupTable pickups;
    const HcMatchSpawn *spawns;
    size_t spawn_count;
    const HcMapTeleporter *teleporters;
    size_t teleporter_count;
    HcMapFlag ctf_bases[HC_CTF_TEAMS];
    HcMatchObjectives objectives;
    uint8_t ctf_available;
} HcSaturnRuntimeMap;

typedef struct {
    HcMapPickupTable pickups;
    HcMapTable flags, objects;
} HcSaturnMapPlacements;

/* Open into a fresh map and exclusive, four-byte-aligned Work RAM arena.
   The caller supplies source identity from the installer-verified catalogue.
   Scratch is disjoint and needs ceil(surface_count / 8) bytes. On failure,
   no handles or arena space are committed, though scratch/arena bytes can change. */
HcStatus hc_saturn_runtime_map_open(HcSaturnRuntimeMap *, uint32_t map, const HcHash *,
                                   const HcMapBankLimits *, HcBuffer *arena, HcBuffer scratch);
/* Open geometry and gameplay tables for a renderer using a separate native
   texture bank. Source HCT planes stay on disc. The optional service runs
   between reads and receives no ownership of the staged map or its arenas. */
HcStatus hc_saturn_runtime_map_open_world(HcSaturnRuntimeMap *, uint32_t map, const HcHash *,
                                         const HcMapBankLimits *, HcBuffer *arena, HcBuffer scratch,
                                         const HcSaturnDiscStream *service);
/* The disjoint contact arena owns the immutable contact-material section.
   Neither arena's used count changes if opening fails. */
HcStatus hc_saturn_runtime_map_open_world_split(HcSaturnRuntimeMap *, uint32_t map, const HcHash *,
                                               const HcMapBankLimits *, HcBuffer *arena, HcBuffer *contacts,
                                               HcBuffer scratch, const HcSaturnDiscStream *service);
/* Load original placements on demand. Keep the disjoint aligned arena live
   while using the tables. A failed read commits neither output nor arena use. */
HcStatus hc_saturn_runtime_map_placements(HcSaturnRuntimeMap *, HcBuffer *arena,
                                         const HcSaturnDiscStream *service, HcSaturnMapPlacements *);
/* Release only file handles. The caller controls the lifetime of the arena. */
void hc_saturn_runtime_map_close(HcSaturnRuntimeMap *);

#endif
