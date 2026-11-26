#include "hc/game_sfx.h"
#include "hc/map_bank.h"
#include <string.h>

enum { HEADER_BYTES = 32, MAP_BYTES = 16, V1_BINDING_BYTES = 40, V2_BINDING_BYTES = 44, MAX_BINDINGS = 4096 };

static uint32_t be32(const uint8_t *bytes) {
    return (uint32_t)bytes[0] << 24 | (uint32_t)bytes[1] << 16 |
           (uint32_t)bytes[2] << 8 | bytes[3];
}

static uint32_t sectors(uint32_t bytes) {
    return (bytes + HC_GAME_SFX_SECTOR - 1) & ~(uint32_t)(HC_GAME_SFX_SECTOR - 1);
}

static HcGameSfxSection section_at(const uint8_t *index, unsigned map) {
    const uint8_t *row = index + HEADER_BYTES + map * MAP_BYTES;
    return (HcGameSfxSection){be32(row), be32(row + 4), be32(row + 8), be32(row + 12)};
}

HcStatus hc_game_sfx_index_open(const void *index, size_t bytes, size_t file_bytes, HcGameSfxIndex *out) {
    const uint8_t *data = index;
    uint32_t next, clips_start, row_bytes, version;
    if (!data || !out) return HC_INVALID_ARGUMENT;
    if (bytes != HC_GAME_SFX_SECTOR || file_bytes > (128u << 20) || file_bytes < bytes ||
        memcmp(data, "HCSF", 4) || be32(data + 8) != bytes ||
        be32(data + 12) != file_bytes || be32(data + 16) != HC_MAPS ||
        be32(data + 24) || be32(data + 28)) return HC_INTEGRITY;
    version = be32(data + 4);
    if (version < 1 || version > 8) return HC_UNSUPPORTED_VERSION;
    row_bytes = version == 1 ? V1_BINDING_BYTES : V2_BINDING_BYTES;
    clips_start = be32(data + 20);
    if (clips_start > file_bytes || clips_start < bytes || clips_start % HC_GAME_SFX_SECTOR ||
        file_bytes % HC_GAME_SFX_SECTOR) return HC_INTEGRITY;
    next = HC_GAME_SFX_SECTOR;
    for (unsigned map = 0; map < HC_MAPS; ++map) {
        HcGameSfxSection section = section_at(data, map);
        if (section.offset != next || section.entries > MAX_BINDINGS ||
            section.bytes != section.entries * row_bytes ||
            sectors(section.bytes) > clips_start - next) return HC_INTEGRITY;
        next += sectors(section.bytes);
    }
    if (next != clips_start) return HC_INTEGRITY;
    for (unsigned i = HEADER_BYTES + HC_MAPS * MAP_BYTES; i < HC_GAME_SFX_SECTOR; ++i) {
        if (data[i]) return HC_INTEGRITY;
    }
    *out = (HcGameSfxIndex){data, (uint32_t)file_bytes, clips_start, row_bytes, version};
    return HC_OK;
}

HcStatus hc_game_sfx_map_section(const HcGameSfxIndex *index, unsigned map, HcGameSfxSection *out) {
    if (!index || !index->index || !out || map >= HC_MAPS) return HC_INVALID_ARGUMENT;
    *out = section_at(index->index, map);
    return HC_OK;
}

enum { SFX_EVENT_COUNT = HC_SFX_VEH_TURRET_LOOP + 1 };

static uint32_t row_key(const uint8_t *row) {
    return be32(row) * SFX_EVENT_COUNT + be32(row + 4);
}

static int valid_event(unsigned subject, unsigned event) {
    if (subject < HC_WEAPONS) return event <= HC_SFX_DETONATE ||
        (subject == HC_PLASMA_PISTOL && event >= HC_SFX_CHARGE_START && event <= HC_SFX_OVERHEAT_RECOIL) ||
        (subject == HC_SHOTGUN && event >= HC_SFX_RELOAD_ENTER && event <= HC_SFX_RELOAD_EXIT_FULL) ||
        (subject == HC_NEEDLER && event == HC_SFX_SUPERCOMBINE);
    if (subject == HC_SFX_WORLD) return event == HC_SFX_TELEPORT;
    if (subject >= HC_SFX_GRENADE_BASE && subject < HC_SFX_GRENADE_BASE + HC_GRENADES)
        return event >= HC_SFX_GRENADE_THROW && event <= HC_SFX_GRENADE_SURFACE_DETONATE;
    if (subject == HC_SFX_VEHICLE)
        return event >= HC_SFX_VEH_CHAINGUN_FIRE && event <= HC_SFX_VEH_TURRET_LOOP;
    return 0;
}

HcStatus hc_game_sfx_page_open(const HcGameSfxIndex *index, const HcGameSfxSection *section,
    const void *page, size_t bytes, HcGameSfxMap *out) {
    const uint8_t *rows = page;
    uint32_t last = 0;
    if (!index || !section || !out) return HC_INVALID_ARGUMENT;
    if ((index->row_bytes != V1_BINDING_BYTES && index->row_bytes != V2_BINDING_BYTES) ||
        section->entries > MAX_BINDINGS || section->bytes != section->entries * index->row_bytes ||
        section->offset < HC_GAME_SFX_SECTOR || section->offset % HC_GAME_SFX_SECTOR ||
        section->offset > index->clips_start || bytes > index->clips_start - section->offset ||
        bytes != sectors(section->bytes) || (!rows && bytes) ||
        hc_map_crc32(rows, section->bytes) != section->crc32) return HC_INTEGRITY;
    for (uint32_t i = 0; i < section->entries; ++i) {
        const uint8_t *row = rows + i * index->row_bytes;
        uint32_t offset = be32(row + 28), clip_bytes = be32(row + 32);
        uint32_t key;
        unsigned subject = be32(row), event = be32(row + 4);
        int is_grenade = subject >= HC_SFX_GRENADE_BASE && subject < HC_SFX_GRENADE_BASE + HC_GRENADES;
        if (!valid_event(subject, event) || (index->version == 1 && event > HC_SFX_MISFIRE) ||
            (index->version < 5 && event >= HC_SFX_CHARGE_START) ||
            (event >= HC_SFX_RELOAD_ENTER && index->version < 7) ||
            (event >= HC_SFX_SUPERCOMBINE && index->version < 8) ||
            (event >= HC_SFX_OVERHEAT_EXIT && event <= HC_SFX_RELOAD_EXIT_FULL &&
                (index->version < 6 || be32(row+8) || be32(row+12) || be32(row+16) || be32(row+40))) ||
            (event == HC_SFX_SUPERCOMBINE && (be32(row+8) || be32(row+12) || be32(row+16) || be32(row+40))) ||
            (subject == HC_SFX_VEHICLE && (index->version < 8 || be32(row + 8) || be32(row + 12) ||
                                           be32(row + 16) || be32(row + 40))) ||
            (subject == HC_SFX_WORLD && (index->version < 3 || be32(row + 8) || be32(row + 12) ||
                                        be32(row + 16) || be32(row + 40))) ||
            (is_grenade && (index->version < 4 || be32(row+12) > 1 || be32(row+40) ||
                ((event == HC_SFX_GRENADE_THROW || event == HC_SFX_GRENADE_DETONATE) &&
                 (be32(row+8) || be32(row+12))))) ||
            be32(row + 8) >= (is_grenade ? 33u : 16u) || be32(row + 12) >= 64 ||
            be32(row + 16) >= 65536 || be32(row + 20) >= 64 || be32(row + 24) >= 256 ||
            offset < index->clips_start || offset > index->file_bytes || offset % HC_GAME_SFX_SECTOR ||
            clip_bytes <= 32 || clip_bytes > 32 + 65535 * 4 ||
            sectors(clip_bytes) > index->file_bytes - offset) return HC_INTEGRITY;
        key = row_key(row);
        if (key < last) return HC_INTEGRITY;
        last = key;
    }
    for (uint32_t i = section->bytes; i < bytes; ++i) {
        if (rows[i]) return HC_INTEGRITY;
    }
    *out = (HcGameSfxMap){rows, section->entries, index->file_bytes, index->clips_start, index->row_bytes};
    return HC_OK;
}

HcStatus hc_game_sfx_map_open(const HcGameSfxIndex *index, unsigned map,
    const void *page, size_t bytes, HcGameSfxMap *out) {
    HcGameSfxSection section;
    HcStatus status = hc_game_sfx_map_section(index,map,&section);
    return status == HC_OK ? hc_game_sfx_page_open(index,&section,page,bytes,out) : status;
}

static uint32_t lower_key(const HcGameSfxMap *map, uint32_t key) {
    uint32_t lower = 0, upper = map->count;
    while (lower < upper) {
        uint32_t middle = lower + (upper - lower) / 2;
        if (row_key(map->rows + middle * map->row_bytes) < key) lower = middle + 1;
        else upper = middle;
    }
    return lower;
}

HcStatus hc_game_sfx_range(const HcGameSfxMap *map, unsigned subject, HcGameSfxEvent event,
                          uint32_t *first, uint32_t *count) {
    uint32_t key, begin, end;
    if (!map || !first || !count || first == count || !valid_event(subject, (unsigned)event))
        return HC_INVALID_ARGUMENT;
    key = subject * SFX_EVENT_COUNT + (uint32_t)event;
    begin = lower_key(map, key);
    end = lower_key(map, key + 1);
    *first = begin;
    *count = end - begin;
    return HC_OK;
}

HcStatus hc_game_sfx_binding_at(const HcGameSfxMap *map, uint32_t index, HcGameSfxBinding *out) {
    const uint8_t *row;
    if (!map || !out || index >= map->count) return HC_INVALID_ARGUMENT;
    row = map->rows + index * map->row_bytes;
    *out = (HcGameSfxBinding){be32(row), be32(row + 4), be32(row + 8), be32(row + 12),
        be32(row + 16), be32(row + 20), be32(row + 24), be32(row + 28), be32(row + 32), be32(row + 36),
        map->row_bytes == V2_BINDING_BYTES ? be32(row + 40) : 0};
    return HC_OK;
}

HcStatus hc_game_sfx_clip_open(const HcGameSfxBinding *binding, const void *data, size_t bytes,
                              HcAudioPcmView *out) {
    const uint8_t *clip = data;
    if (!binding || !clip || !out) return HC_INVALID_ARGUMENT;
    if (binding->bytes <= 32 || binding->bytes > 32 + 65535 * 4 || bytes != sectors(binding->bytes) ||
        hc_map_crc32(clip, binding->bytes) != binding->crc32) return HC_INTEGRITY;
    for (size_t i = binding->bytes; i < bytes; ++i) if (clip[i]) return HC_INTEGRITY;
    return hc_audio_pcm_open(clip, binding->bytes, out);
}

uint32_t hc_game_sfx_half_rate_frames(uint32_t total_frames) {
    return total_frames ? (total_frames - 1u) / 2u + 1u : 0u;
}

HcStatus hc_game_sfx_half_rate_init(HcGameSfxHalfRate *state, uint32_t total_frames) {
    if (!state || !total_frames) return HC_INVALID_ARGUMENT;
    memset(state, 0, sizeof(*state));
    state->total_frames = total_frames;
    return HC_OK;
}

static int16_t decode_be16(const uint8_t *p) {
    uint16_t bits = (uint16_t)((uint16_t)p[0] << 8 | p[1]);
    return bits <= INT16_MAX ? (int16_t)bits : (int16_t)(-1 - (int32_t)(UINT16_MAX - bits));
}

static void encode_be16(uint8_t *p, int16_t value) {
    uint16_t bits = (uint16_t)value;
    p[0] = (uint8_t)(bits >> 8);
    p[1] = (uint8_t)bits;
}

static int16_t binomial_filter(const int16_t w[7]) {
    int32_t acc = (int32_t)w[0] + 6 * (int32_t)w[1] + 15 * (int32_t)w[2] +
                  20 * (int32_t)w[3] + 15 * (int32_t)w[4] + 6 * (int32_t)w[5] + (int32_t)w[6];
    int32_t num = acc + 32;
    int32_t q = num >= 0 ? num / 64 : -((-num + 63) / 64);
    if (q < INT16_MIN) q = INT16_MIN;
    if (q > INT16_MAX) q = INT16_MAX;
    return (int16_t)q;
}

static HcStatus half_rate_push(HcGameSfxHalfRate *state, int16_t sample, uint32_t virtual_index,
                               uint8_t *be16_out, uint32_t out_capacity, uint32_t *written) {
    if (!state->filled) {
        state->window[0] = sample;
        state->window[1] = sample;
        state->window[2] = sample;
        state->filled = 3;
    }
    if (state->filled < 7) {
        state->window[state->filled++] = sample;
    } else {
        for (unsigned i = 0; i < 6; ++i) state->window[i] = state->window[i + 1];
        state->window[6] = sample;
    }
    if (state->filled == 7 && virtual_index >= 3) {
        uint32_t center = virtual_index - 3u;
        if (center < state->total_frames && (center & 1u) == 0u) {
            if (*written >= out_capacity) return HC_CAPACITY;
            encode_be16(be16_out + (*written) * 2u, binomial_filter(state->window));
            ++(*written);
            ++state->emitted_frames;
        }
    }
    return HC_OK;
}

HcStatus hc_game_sfx_half_rate_step(HcGameSfxHalfRate *state, const uint8_t *be16_in, uint32_t in_frames,
                                    uint8_t *be16_out, uint32_t out_capacity, uint32_t *out_written) {
    uint32_t written = 0;
    if (!state || !state->total_frames || !out_written || (in_frames && !be16_in) ||
        (out_capacity && !be16_out))
        return HC_INVALID_ARGUMENT;
    if (in_frames > state->total_frames - state->fed_frames) return HC_INTEGRITY;
    for (uint32_t i = 0; i < in_frames; ++i) {
        int16_t sample = decode_be16(be16_in + i * 2u);
        HcStatus status = half_rate_push(state, sample, state->fed_frames, be16_out, out_capacity, &written);
        if (status != HC_OK) return status;
        ++state->fed_frames;
    }
    *out_written = written;
    return HC_OK;
}

HcStatus hc_game_sfx_half_rate_finish(HcGameSfxHalfRate *state, uint8_t *be16_out, uint32_t out_capacity,
                                      uint32_t *out_written) {
    uint32_t written = 0;
    int16_t last;
    if (!state || !state->total_frames || !out_written || (out_capacity && !be16_out))
        return HC_INVALID_ARGUMENT;
    if (state->fed_frames != state->total_frames || !state->filled) return HC_NOT_READY;
    last = state->window[state->filled - 1u];
    for (uint32_t pad = 0; pad < 3u; ++pad) {
        HcStatus status = half_rate_push(state, last, state->total_frames + pad,
                                         be16_out, out_capacity, &written);
        if (status != HC_OK) return status;
    }
    if (state->emitted_frames != hc_game_sfx_half_rate_frames(state->total_frames)) return HC_INTEGRITY;
    *out_written = written;
    return HC_OK;
}

static uint32_t align32(uint32_t bytes) {
    return (bytes + 31u) & ~UINT32_C(31);
}

static uint32_t half_aligned_bytes(uint32_t raw_binding_bytes) {
    uint32_t frames = (raw_binding_bytes - 32u) / 2u;
    return align32(hc_game_sfx_half_rate_frames(frames) * 2u);
}

enum { PLAN_MAX_CLIPS = 48 };
typedef struct {
    uint32_t offset, bytes, crc32;
    uint8_t fire_used, fixed_rate;
} PlanClip;

static HcStatus plan_add_clip(PlanClip clips[PLAN_MAX_CLIPS], uint32_t *count,
                              const HcGameSfxBinding *binding, uint8_t fire_used, uint8_t fixed_rate) {
    for (uint32_t i = 0; i < *count; ++i) {
        if (clips[i].offset != binding->offset) continue;
        if (clips[i].bytes != binding->bytes || clips[i].crc32 != binding->crc32) return HC_INTEGRITY;
        clips[i].fire_used |= fire_used;
        clips[i].fixed_rate |= fixed_rate;
        return HC_OK;
    }
    if (*count == PLAN_MAX_CLIPS) return HC_CAPACITY;
    clips[(*count)++] = (PlanClip){binding->offset, binding->bytes, binding->crc32, fire_used, fixed_rate};
    return HC_OK;
}

static HcStatus plan_weapon_cue(const HcGameSfxMap *map, PlanClip clips[PLAN_MAX_CLIPS], uint32_t *clip_count,
                                unsigned weapon, HcGameSfxEvent event, uint32_t trigger,
                                uint8_t fire_used, uint8_t fixed_rate) {
    uint32_t first, count;
    HcGameSfxBinding first_match = {0}, shortest = {0};
    int has_first = 0, single_part = 1;
    HcStatus status = hc_game_sfx_range(map, weapon, event, &first, &count);
    if (status != HC_OK) return status;
    for (uint32_t i = 0; i < count; ++i) {
        HcGameSfxBinding binding;
        status = hc_game_sfx_binding_at(map, first + i, &binding);
        if (status != HC_OK) return status;
        if ((trigger != UINT32_MAX && binding.trigger != trigger) ||
            (weapon == HC_SHOTGUN && binding.source_frame)) continue;
        if (!has_first) {
            first_match = shortest = binding;
            has_first = 1;
        } else {
            if (binding.part != first_match.part) single_part = 0;
            if (binding.bytes < shortest.bytes) shortest = binding;
        }
    }
    if (!has_first) return HC_MISSING_SOURCE;
    if (single_part) return plan_add_clip(clips, clip_count, &shortest, fire_used, fixed_rate);
    uint32_t parts = 0, last_part = 0;
    for (uint32_t i = 0; i < count; ++i) {
        HcGameSfxBinding binding;
        status = hc_game_sfx_binding_at(map, first + i, &binding);
        if (status != HC_OK) return status;
        if (binding.trigger != first_match.trigger || binding.effect != first_match.effect ||
            binding.pitch_range != first_match.pitch_range || binding.permutation != first_match.permutation ||
            binding.source_frame != first_match.source_frame) continue;
        if (parts == 2u) return HC_CAPACITY;
        if (parts && binding.part <= last_part) return HC_INTEGRITY;
        status = plan_add_clip(clips, clip_count, &binding, fire_used, fixed_rate);
        if (status != HC_OK) return status;
        last_part = binding.part;
        ++parts;
    }
    return parts ? HC_OK : HC_MISSING_SOURCE;
}

HcStatus hc_game_sfx_plan_arena(const HcGameSfxMap *map, uint16_t weapons, int include_plasma_charge,
                                uint32_t weapon_budget_bytes, HcGameSfxArenaPlan *out) {
    PlanClip clips[PLAN_MAX_CLIPS];
    uint32_t clip_count = 0;
    HcGameSfxArenaPlan plan;
    if (!map || !out || !weapons || (weapons >> HC_WEAPONS)) return HC_INVALID_ARGUMENT;
    memset(&plan, 0, sizeof(plan));
    for (unsigned weapon = 0; weapon < HC_WEAPONS; ++weapon) {
        if (!(weapons & (1u << weapon))) continue;
        HcGameSfxEvent fire = HC_SFX_FIRE;
        if (weapon == HC_FLAMETHROWER) {
            uint32_t f_first = 0, f_count = 0;
            if (hc_game_sfx_range(map, HC_FLAMETHROWER, HC_SFX_FIRE, &f_first, &f_count) != HC_OK || !f_count)
                fire = HC_SFX_DETONATE;
        }
        uint8_t fixed = weapon == HC_SNIPER_RIFLE ? 1u : 0u;
        HcStatus status = plan_weapon_cue(map, clips, &clip_count, weapon, fire,
                                          weapon == HC_PLASMA_PISTOL ? 0u : UINT32_MAX, 1u, fixed);
        if (status != HC_OK) return status;
        if (weapon == HC_SHOTGUN) {
            static const HcGameSfxEvent roles[6] = {HC_SFX_RELOAD_ENTER, HC_SFX_RELOAD_EMPTY,
                HC_SFX_RELOAD_EXIT_EMPTY, HC_SFX_RELOAD_EXIT_FULL, HC_SFX_DRY, HC_SFX_MELEE};
            for (unsigned i = 0; i < 6u; ++i) {
                status = plan_weapon_cue(map, clips, &clip_count, weapon, roles[i], 0u, 0u, 0u);
                if (status != HC_OK) return status;
            }
        }
        if (weapon == HC_ROCKET_LAUNCHER) {
            status = plan_weapon_cue(map, clips, &clip_count, weapon, HC_SFX_DETONATE, 0u, 0u, 0u);
            if (status != HC_OK) return status;
        }
        if (weapon == HC_PLASMA_PISTOL) {
            status = plan_weapon_cue(map, clips, &clip_count, weapon, HC_SFX_FIRE, 1u, 1u, 0u);
            if (status == HC_OK)
                status = plan_weapon_cue(map, clips, &clip_count, weapon, HC_SFX_DRY, 0u, 0u, 0u);
            if (status == HC_OK)
                status = plan_weapon_cue(map, clips, &clip_count, weapon, HC_SFX_MISFIRE, 0u, 0u, 0u);
            if (status != HC_OK) return status;
        }
    }
    plan.weapon_clips = clip_count;
    for (uint32_t i = 0; i < clip_count; ++i) {
        uint32_t full = align32(clips[i].bytes - 32u);
        uint32_t half = clips[i].fixed_rate ? full : half_aligned_bytes(clips[i].bytes);
        plan.weapon_bytes_full += full;
        plan.weapon_bytes_aux_half += clips[i].fire_used ? full : half;
        plan.weapon_bytes_all_half += half;
    }
    if (!weapon_budget_bytes || plan.weapon_bytes_full <= weapon_budget_bytes) {
        plan.weapon_tier = HC_GAME_SFX_TIER_FULL;
        plan.weapon_bytes_selected = plan.weapon_bytes_full;
    } else if (plan.weapon_bytes_aux_half <= weapon_budget_bytes) {
        plan.weapon_tier = HC_GAME_SFX_TIER_AUX_HALF;
        plan.weapon_bytes_selected = plan.weapon_bytes_aux_half;
    } else {
        plan.weapon_tier = HC_GAME_SFX_TIER_ALL_HALF;
        plan.weapon_bytes_selected = plan.weapon_bytes_all_half;
    }
    if (include_plasma_charge) {
        static const HcGameSfxEvent charge_events[4] = {
            HC_SFX_CHARGE_START, HC_SFX_CHARGE_LOOP, HC_SFX_OVERHEAT_EXIT, HC_SFX_OVERHEAT_RECOIL
        };
        for (unsigned i = 0; i < 4u; ++i) {
            uint32_t first, count;
            HcGameSfxBinding binding;
            HcStatus status = hc_game_sfx_range(map, HC_PLASMA_PISTOL, charge_events[i], &first, &count);
            if (status != HC_OK) return status;
            if (!count) {
                if (i < 2u) return HC_MISSING_SOURCE;
                continue;
            }
            status = hc_game_sfx_binding_at(map, first, &binding);
            if (status != HC_OK) return status;
            plan.charge_bytes_full += align32(binding.bytes - 32u);
            plan.charge_bytes_half += half_aligned_bytes(binding.bytes);
        }
    }
    {
        uint32_t g_offsets[4] = {0};
        uint32_t g_count = 0;
        for (unsigned type = 0; type < HC_GRENADES; ++type) {
            static const HcGameSfxEvent req[2] = {HC_SFX_GRENADE_THROW, HC_SFX_GRENADE_DETONATE};
            for (unsigned r = 0; r < 2u; ++r) {
                uint32_t first, count;
                HcGameSfxBinding selected = {0};
                HcStatus status = hc_game_sfx_range(map, HC_SFX_GRENADE_BASE + type, req[r], &first, &count);
                if (status != HC_OK) return status;
                for (uint32_t j = 0; j < count; ++j) {
                    HcGameSfxBinding b;
                    status = hc_game_sfx_binding_at(map, first + j, &b);
                    if (status != HC_OK) return status;
                    if (b.trigger || b.effect) continue;
                    if (!selected.bytes || b.bytes < selected.bytes) selected = b;
                }
                if (!selected.bytes) continue;
                int dup = 0;
                for (uint32_t k = 0; k < g_count; ++k) if (g_offsets[k] == selected.offset) dup = 1;
                if (dup) continue;
                g_offsets[g_count++] = selected.offset;
                uint32_t full = align32(selected.bytes - 32u);
                uint32_t half = half_aligned_bytes(selected.bytes);
                plan.grenade_required_bytes += full;
                int shared = 0;
                for (uint32_t k = 0; k < clip_count; ++k) if (clips[k].offset == selected.offset) shared = 1;
                if (!shared) {
                    plan.grenade_required_shared_bytes += full;
                    plan.grenade_required_half_bytes += half;
                }
            }
        }
    }
    *out = plan;
    return HC_OK;
}
