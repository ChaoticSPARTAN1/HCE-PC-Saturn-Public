#include "actor_layer.h"
#ifdef HC_RENDER_PROBE_CTF_FLAGS
#include "ctf_flag_layer.h"
#endif
#include "disc_io.h"
#include "hc/grenade_vfx.h"
#include "scene_transaction.h"
#if defined(HC_RENDER_PROBE_MUZZLE) || defined(HC_SATURN_WEAPFX_LINKED)
#include "muzzle_layer.h"
#endif
#include <string.h>

/* Reads only the sectors covering the requested range. */
static HcStatus read_at(HcSaturnDiscFile *file, uint32_t offset, uint32_t bytes,
                        HcBuffer scratch, const uint8_t **data)
{
    uint32_t relative = offset % HC_DISC_SECTOR_BYTES;
    HcStatus status = hc_saturn_disc_read(file, offset - relative, relative + bytes, &scratch);
    if (status == HC_OK) *data = (const uint8_t *)scratch.data + relative;
    return status;
}

/* Reads arbitrary byte spans safely even with a single-sector scratch buffer. */
static __attribute__((optimize("Os"))) HcStatus read_small(HcSaturnDiscFile *file, uint32_t offset,
                                                           uint32_t bytes, HcBuffer scratch, uint8_t *out)
{
    uint32_t copied = 0u;
    while (copied < bytes) {
        uint32_t pos = offset + copied;
        uint32_t relative = pos % HC_DISC_SECTOR_BYTES;
        uint32_t chunk = HC_DISC_SECTOR_BYTES - relative;
        if (chunk > bytes - copied) chunk = bytes - copied;
        const uint8_t *data;
        HcStatus status = read_at(file, pos, chunk, scratch, &data);
        if (status != HC_OK) return status;
        memcpy(out + copied, data, chunk);
        copied += chunk;
    }
    return HC_OK;
}

static uint16_t read_be16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static jo_color pack_rgb555(unsigned r, unsigned g, unsigned b)
{
    if (r > 31u) r = 31u;
    if (g > 31u) g = 31u;
    if (b > 31u) b = 31u;
    return (jo_color)(0x8000u | r | (g << 5) | (b << 10));
}

static jo_color blend_rgb555(jo_color base, unsigned tr, unsigned tg, unsigned tb,
                             unsigned num, unsigned den)
{
    const unsigned br = (unsigned)(base & 31u);
    const unsigned bg = (unsigned)((base >> 5) & 31u);
    const unsigned bb = (unsigned)((base >> 10) & 31u);
    const unsigned inv = den - num;
    return pack_rgb555(
        (br * inv + tr * num + (den >> 1)) / den,
        (bg * inv + tg * num + (den >> 1)) / den,
        (bb * inv + tb * num + (den >> 1)) / den
    );
}

static jo_color lift_rgb555(jo_color base, unsigned add_r, unsigned add_g, unsigned add_b)
{
    const unsigned br = (unsigned)(base & 31u);
    const unsigned bg = (unsigned)((base >> 5) & 31u);
    const unsigned bb = (unsigned)((base >> 10) & 31u);
    return pack_rgb555(br + add_r, bg + add_g, bb + add_b);
}

/* Build all 13 dynamic VDP1 CLUT variants from an actor's authentic normal CLUT:
   - NORMAL: clean owned armor + cubemap Fresnel specular shading
   - HIT_0..3: 4 animated Fresnel static noise phases (spla: shield hit orange + electric blue)
   - DEPLETE_0..2: 3 crackling yellow/cyan edge break phases
   - RECHARGE_0..1: 2 animated sky-blue/cyan recharge wipe phases
   - OVERSHIELD_0..1: 2 pulsing additive golden-white Fresnel sheen phases (visible even on Black armor)
   - CAMO: armor-color-independent luminous refractive glass (paired with VDP1 HALF_TRANSPARENT) */
static __attribute__((optimize("Os"))) void build_actor_clut_variants(
    const jo_color normal[16], jo_color out[HC_ACTOR_CLUT_SLOTS][16])
{
    /* Authentic Halo CE spla: characters\cyborg\shaders\shield hit endpoints */
    const jo_color hit_rim[4] = {
        pack_rgb555(31u, 28u, 20u), /* hot white-gold static flash */
        pack_rgb555(31u, 17u,  8u), /* spla perpendicular golden-orange [1.0, 0.545, 0.243] */
        pack_rgb555( 6u, 12u, 31u), /* spla parallel electric blue [0.067, 0.067, 1.0] lifted */
        pack_rgb555(30u, 14u,  5u)  /* warm amber edge */
    };
    const jo_color dep_rim[4] = {
        pack_rgb555(31u, 30u, 18u), /* crackling white-yellow spark */
        pack_rgb555( 6u, 29u, 31u), /* crackling electric cyan */
        pack_rgb555(31u, 24u,  6u), /* hot golden-yellow arc */
        normal[15]                  /* dark break gap */
    };
    const jo_color rech_rim[4] = {
        pack_rgb555(24u, 31u, 31u), /* cyan-white crest */
        pack_rgb555( 8u, 22u, 31u), /* electric sky-blue */
        pack_rgb555( 4u, 12u, 31u), /* deep plasma blue */
        pack_rgb555(16u, 28u, 31u)  /* bright cyan shimmer */
    };
    const jo_color os_rim_hi[4] = {
        pack_rgb555(31u, 31u, 26u), /* luminous white-gold */
        pack_rgb555(31u, 28u, 13u), /* rich Halo gold */
        pack_rgb555(31u, 31u, 24u), /* bright white-gold */
        pack_rgb555(31u, 25u,  9u)  /* warm amber-gold */
    };
    const jo_color os_rim_lo[4] = {
        pack_rgb555(31u, 28u, 12u),
        pack_rgb555(30u, 23u,  8u),
        pack_rgb555(31u, 29u, 16u),
        pack_rgb555(31u, 30u, 22u)
    };
    /* Armor-color-independent luminous refractive glass for Active Camo:
       indices 1..4 crevices, 5..11 armor ramp, 12..15 Fresnel glass glint. */
    static const uint8_t camo_rgb[15][3] = {
        {11u, 14u, 17u}, {13u, 16u, 19u}, {15u, 18u, 21u}, {17u, 20u, 23u},
        {14u, 17u, 20u}, {16u, 19u, 22u}, {18u, 22u, 24u}, {20u, 24u, 27u},
        {22u, 26u, 28u}, {24u, 28u, 30u}, {27u, 30u, 31u},
        {26u, 29u, 31u}, {28u, 30u, 31u}, {30u, 31u, 31u}, {31u, 31u, 31u}
    };

    /* Slot 0: Normal */
    memcpy(out[HC_ACTOR_CLUT_NORMAL], normal, HC_ACTOR_CLUT4_BYTES);

    /* Slots 1..4: Shield Hit Fresnel Static (4 noise phases) */
    for (unsigned f = 0u; f < 4u; ++f) {
        jo_color *dst = out[HC_ACTOR_CLUT_HIT_0 + f];
        dst[0] = 0u;
        for (unsigned i = 1u; i <= 8u; ++i)
            dst[i] = blend_rgb555(normal[i], 31u, 18u, 9u, 2u, 16u);
        for (unsigned i = 9u; i <= 11u; ++i) {
            if (f & 1u)
                dst[i] = blend_rgb555(normal[i], 31u, 17u, 8u, 6u, 16u);
            else
                dst[i] = blend_rgb555(normal[i], 10u, 16u, 31u, 6u, 16u);
        }
        for (unsigned k = 0u; k < 4u; ++k)
            dst[12u + k] = hit_rim[(k + f) & 3u];
    }

    /* Slots 5..7: Shield Depleted Crackling Edges (3 frames) */
    for (unsigned f = 0u; f < 3u; ++f) {
        jo_color *dst = out[HC_ACTOR_CLUT_DEPLETE_0 + f];
        dst[0] = 0u;
        for (unsigned i = 1u; i <= 8u; ++i)
            dst[i] = blend_rgb555(normal[i], 24u, 28u, 22u, 2u, 16u);
        for (unsigned i = 9u; i <= 11u; ++i)
            dst[i] = blend_rgb555(normal[i], 28u, 30u, 20u, 5u, 16u);
        for (unsigned k = 0u; k < 4u; ++k)
            dst[12u + k] = dep_rim[(k + f) & 3u];
    }

    /* Slots 8..9: Shield Recharge Bottom-to-Top Wipe (2 frames) */
    for (unsigned f = 0u; f < 2u; ++f) {
        jo_color *dst = out[HC_ACTOR_CLUT_RECHARGE_0 + f];
        dst[0] = 0u;
        for (unsigned i = 1u; i <= 5u; ++i)
            dst[i] = blend_rgb555(normal[i], 8u, 20u, 31u, 3u, 16u);
        for (unsigned i = 6u; i <= 11u; ++i)
            dst[i] = blend_rgb555(normal[i], 10u, 23u, 31u, 5u, 16u);
        for (unsigned k = 0u; k < 4u; ++k)
            dst[12u + k] = rech_rim[(k + f * 2u) & 3u];
    }

    /* Slots 10..11: 3P Overshield Bright Additive Golden-White Fresnel Sheen (2 frames) */
    for (unsigned f = 0u; f < 2u; ++f) {
        jo_color *dst = out[HC_ACTOR_CLUT_OVERSHIELD_0 + f];
        dst[0] = 0u;
        for (unsigned i = 1u; i <= 4u; ++i)
            dst[i] = lift_rgb555(normal[i], f ? 8u : 11u, f ? 6u : 9u, f ? 2u : 4u);
        for (unsigned i = 5u; i <= 11u; ++i) {
            const unsigned step = i - 5u;
            const unsigned ar = (f ? 12u : 15u) + step;
            const unsigned ag = (f ? 10u : 13u) + step;
            const unsigned ab = (f ? 4u : 6u) + (step >> 1);
            dst[i] = lift_rgb555(normal[i], ar, ag, ab);
        }
        for (unsigned k = 0u; k < 4u; ++k)
            dst[12u + k] = f ? os_rim_lo[k] : os_rim_hi[k];
    }

    /* Slot 12: 3P Active Camo Armor-Color-Independent Luminous Refractive Glass */
    {
        jo_color *dst = out[HC_ACTOR_CLUT_CAMO];
        dst[0] = 0u;
        for (unsigned i = 1u; i <= 15u; ++i)
            dst[i] = pack_rgb555(camo_rgb[i - 1u][0], camo_rgb[i - 1u][1], camo_rgb[i - 1u][2]);
    }
}

typedef struct {
    uint16_t pose_w[HC_ACTOR_V4_POSES];
    uint16_t pose_h[HC_ACTOR_V4_POSES];
    uint32_t pose_offset[HC_ACTOR_V4_POSES];
    uint32_t pose_bytes[HC_ACTOR_V4_POSES];
    uint32_t frames_at, teams_at, color_stride;
    uint32_t v4_tiles_at, v4_tiles_bytes;
    uint16_t ref_height;
    uint8_t pose_count, angle_count, is_clut4, is_shared_clut4;
} ActorFrames;

static __attribute__((optimize("Os"))) HcStatus read_actor_frames_v4(
    HcSaturnDiscFile *file, const uint8_t hdr[16], HcEdition edition,
    HcBuffer scratch, ActorFrames *out)
{
    uint16_t pose_count, angle_count, flags, ref_height;
    HcStatus status = hc_actor_color_v4_header(hdr, &pose_count, &angle_count, &flags, &ref_height);
    if (status != HC_OK) return status;
    const uint32_t header_bytes = 16u + 8u * (uint32_t)pose_count;
    if (header_bytes > file->bytes || header_bytes > 256u) return HC_INTEGRITY;
    uint8_t header_buf[256];
    status = read_small(file, 0u, header_bytes, scratch, header_buf);
    if (status != HC_OK) return status;

    ActorFrames frames[2] = {0};
    uint32_t at = 16u;
    for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
        uint32_t tile_off = 0u;
        frames[e].pose_count = (uint8_t)pose_count;
        frames[e].angle_count = (uint8_t)angle_count;
        frames[e].is_clut4 = 1u;
        frames[e].is_shared_clut4 = 1u;
        frames[e].ref_height = ref_height;
        for (unsigned p = 0u; p < pose_count; ++p) {
            uint16_t w, h;
            status = hc_actor_color_dimensions(header_buf + at, &w, &h);
            if (status != HC_OK) return status;
            at += 4u;
            const uint32_t tbytes = ((uint32_t)w * (uint32_t)h) / 2u;
            if ((tbytes & 31u) != 0u) return HC_INTEGRITY;
            frames[e].pose_w[p] = w;
            frames[e].pose_h[p] = h;
            frames[e].pose_offset[p] = tile_off;
            frames[e].pose_bytes[p] = tbytes;
            tile_off += tbytes * (uint32_t)angle_count;
        }
        frames[e].v4_tiles_bytes = tile_off;
    }

    uint32_t offset = header_bytes;
    for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
        if (frames[e].v4_tiles_bytes > file->bytes - offset) return HC_INTEGRITY;
        frames[e].v4_tiles_at = offset;
        offset += frames[e].v4_tiles_bytes;
    }
    const uint32_t profile_bytes = (uint32_t)HC_MENU_COLORS * HC_ACTOR_CLUT4_BYTES;
    for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
        if (profile_bytes > file->bytes - offset) return HC_INTEGRITY;
        frames[e].frames_at = offset;
        frames[e].color_stride = HC_ACTOR_CLUT4_BYTES;
        offset += profile_bytes;
    }
    const uint32_t team_bytes = (uint32_t)HC_ACTOR_TEAM_COLORS * HC_ACTOR_CLUT4_BYTES;
    for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
        if (team_bytes > file->bytes - offset) return HC_INTEGRITY;
        frames[e].teams_at = offset;
        offset += team_bytes;
    }
    if (offset != file->bytes) return HC_INTEGRITY;
    *out = frames[edition];
    return HC_OK;
}

#ifndef HC_RENDER_PROBE_COMBINED
static __attribute__((optimize("Os"))) HcStatus read_actor_frames_v3(
    HcSaturnDiscFile *file, const uint8_t hdr[12], HcEdition edition,
    HcBuffer scratch, ActorFrames *out)
{
    uint16_t pose_count, flags;
    HcStatus status = hc_actor_color_v3_header(hdr, &pose_count, &flags);
    if (status != HC_OK) return status;
    const uint32_t header_bytes = 12u + 8u * (uint32_t)pose_count;
    if (header_bytes > file->bytes || header_bytes > 256u) return HC_INTEGRITY;
    uint8_t header_buf[256];
    status = read_small(file, 0u, header_bytes, scratch, header_buf);
    if (status != HC_OK) return status;

    ActorFrames frames[2] = {0};
    uint32_t at = 12u;
    for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
        uint32_t stride = 0u;
        frames[e].pose_count = (uint8_t)pose_count;
        frames[e].angle_count = 1u;
        frames[e].is_clut4 = 1u;
        for (unsigned p = 0u; p < pose_count; ++p) {
            uint16_t w, h;
            status = hc_actor_color_dimensions(header_buf + at, &w, &h);
            if (status != HC_OK) return status;
            at += 4u;
            const uint32_t pbytes = hc_actor_pose_frame_bytes(w, h, 1u);
            frames[e].pose_w[p] = w;
            frames[e].pose_h[p] = h;
            frames[e].pose_offset[p] = stride;
            frames[e].pose_bytes[p] = pbytes;
            stride += pbytes;
        }
        frames[e].color_stride = stride;
        frames[e].ref_height = frames[e].pose_h[0];
    }

    uint32_t offset = header_bytes;
    for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
        const uint32_t extent = frames[e].color_stride * HC_MENU_COLORS;
        if (extent > file->bytes - offset) return HC_INTEGRITY;
        frames[e].frames_at = offset;
        offset += extent;
    }
    for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
        const uint32_t team_extent = frames[e].color_stride * HC_ACTOR_TEAM_COLORS;
        if (team_extent > file->bytes - offset) return HC_INTEGRITY;
        frames[e].teams_at = offset;
        offset += team_extent;
    }
    if (offset != file->bytes) return HC_INTEGRITY;
    *out = frames[edition];
    return HC_OK;
}
#endif

static __attribute__((optimize("Os"))) HcStatus read_actor_frames(
    HcSaturnDiscFile *file, HcEdition edition, HcBuffer scratch, ActorFrames *out)
{
    uint8_t hdr[16];
    uint16_t version;
    if (file->bytes < 8u) return HC_INTEGRITY;
    const uint32_t hdr_len = file->bytes >= 16u ? 16u : (file->bytes >= 12u ? 12u : 8u);
    HcStatus status = read_small(file, 0u, hdr_len, scratch, hdr);
    if (status == HC_OK) status = hc_actor_color_version(hdr, &version);
    if (status != HC_OK) return status;
    if (version == 4u) {
        if (hdr_len < 16u) return HC_INTEGRITY;
        return read_actor_frames_v4(file, hdr, edition, scratch, out);
    }
#ifdef HC_RENDER_PROBE_COMBINED
    return HC_INTEGRITY;
#else
    if (version == 3u) {
        if (hdr_len < 12u) return HC_INTEGRITY;
        return read_actor_frames_v3(file, hdr, edition, scratch, out);
    }

    uint32_t offset = 8u;
    ActorFrames frames[2] = {0};
    for (unsigned e = HC_XBOX; status == HC_OK && e <= HC_PC; ++e) {
        uint8_t dim[4];
        uint16_t width, height;
        if (file->bytes - offset < 4u) { status = HC_INTEGRITY; break; }
        status = read_small(file, offset, 4u, scratch, dim);
        if (status == HC_OK) status = hc_actor_color_dimensions(dim, &width, &height);
        if (status != HC_OK) break;
        offset += 4u;
        const uint32_t bytes = hc_actor_pose_frame_bytes(width, height, 0u);
        const uint32_t extent = bytes * HC_MENU_COLORS;
        if (extent > file->bytes - offset) { status = HC_INTEGRITY; break; }
        frames[e].pose_w[0] = width;
        frames[e].pose_h[0] = height;
        frames[e].pose_offset[0] = 0u;
        frames[e].pose_bytes[0] = bytes;
        frames[e].frames_at = offset;
        frames[e].color_stride = bytes;
        frames[e].pose_count = 1u;
        frames[e].angle_count = 1u;
        frames[e].ref_height = height;
        offset += extent;
    }
    if (status != HC_OK) return status;
    if (version == 2u) {
        for (unsigned e = HC_XBOX; e <= HC_PC; ++e) {
            const uint32_t team_extent = frames[e].color_stride * HC_ACTOR_TEAM_COLORS;
            if (team_extent > file->bytes - offset) return HC_INTEGRITY;
            frames[e].teams_at = offset;
            offset += team_extent;
        }
    }
    if (offset != file->bytes) return HC_INTEGRITY;
    *out = frames[edition];
    return HC_OK;
#endif
}

static __attribute__((optimize("Os"))) HcStatus actor_pose_budget(
    const char *name, HcEdition edition, unsigned count, HcGameMode mode,
    HcBuffer scratch, size_t *bytes, bool *is_v4_shared)
{
    HcSaturnDiscFile file = {0};
    ActorFrames frames;
    HcStatus status = hc_saturn_disc_open(&file, name);
    if (status == HC_OK) status = read_actor_frames(&file, edition, scratch, &frames);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    if (mode == HC_GAME_CTF && !frames.teams_at) return HC_MISSING_SOURCE;
    if (mode == HC_GAME_CTF && count > HC_ACTOR_TEAM_COLORS) count = HC_ACTOR_TEAM_COLORS;
    if (is_v4_shared) *is_v4_shared = frames.is_shared_clut4 != 0u;
    if (frames.is_shared_clut4) {
        const size_t raw = (size_t)frames.v4_tiles_bytes +
                           (size_t)count * HC_ACTOR_CLUT_SLOTS * HC_ACTOR_CLUT4_BYTES;
        *bytes += (raw + 127u) & ~(size_t)127u;
        return HC_OK;
    }
    size_t per_actor = 0u;
    for (unsigned p = 0u; p < frames.pose_count; ++p)
        per_actor += (frames.pose_bytes[p] + 31u) & ~(size_t)31u;
    *bytes += count * per_actor;
    return HC_OK;
}

__attribute__((optimize("Os"))) HcStatus hc_saturn_actor_texture_budget(
    HcEdition edition, unsigned count, HcGameMode mode, HcBuffer scratch, size_t *bytes)
{
    if (!bytes || (unsigned)edition > HC_PC || (unsigned)mode > HC_GAME_CTF || !count || count > HC_ACTORS)
        return HC_INVALID_ARGUMENT;
    size_t total = 0u;
    bool is_v4_shared = false;
    HcStatus status = actor_pose_budget("ACTORCOL.HCC", edition, count, mode, scratch, &total, &is_v4_shared);
#ifdef HC_SATURN_ACTOR_DEATH_POSE
    if (status == HC_OK && !is_v4_shared)
        status = actor_pose_budget("ACTORDED.HCC", edition, count, mode, scratch, &total, NULL);
#endif
    if (status == HC_OK) *bytes = total;
    return status;
}

/* Upload shared v4 CLUT4 tiles + per-actor dynamic Fresnel CLUTs in ONE Jo sprite ID. */
static __attribute__((optimize("Os"), noinline)) HcStatus open_v4_shared(
    HcSaturnDiscFile *file, const ActorFrames *frames, bool teams, HcBuffer scratch,
    const uint8_t colors[HC_ACTORS], unsigned count, HcSaturnActorLayer *layer)
{
    unsigned distinct = 0u;
    int reuse_of[HC_ACTORS];
    for (unsigned actor = 0u; actor < count; ++actor) {
        reuse_of[actor] = -1;
        for (unsigned prev = 0u; prev < actor; ++prev) {
            if (colors[prev] == colors[actor]) {
                reuse_of[actor] = (int)prev;
                break;
            }
        }
        if (reuse_of[actor] < 0) ++distinct;
    }

    const uint32_t clut_block_bytes = distinct * HC_ACTOR_CLUT_SLOTS * HC_ACTOR_CLUT4_BYTES;
    const uint32_t total_raw = frames->v4_tiles_bytes + clut_block_bytes;
    const uint32_t slab_h = (total_raw + 127u) / 128u; /* 64 px RGB = 128 B/row */
    const uint32_t vram_needed = slab_h * 128u;
    if (!slab_h || slab_h > 511u || jo_sprite_free_memory() < vram_needed)
        return HC_CAPACITY;

    const jo_img slab = {.width = 64u, .height = (unsigned short)slab_h, .data = NULL};
    int id = jo_sprite_add(&slab);
    if (id < 0) return HC_CAPACITY;
    const uint16_t base_adr = __jo_sprite_def[id].adr;
    const uintptr_t vram_base = JO_VDP1_VRAM + 8u * (uintptr_t)base_adr;

    /* Stream shared 4-bit pixel tiles from disc into VDP1 VRAM in bounded chunks. */
    uint32_t copied = 0u;
    while (copied < frames->v4_tiles_bytes) {
        uint8_t chunk_buf[1024] __attribute__((aligned(4)));
        uint32_t chunk = frames->v4_tiles_bytes - copied;
        if (chunk > sizeof(chunk_buf)) chunk = sizeof(chunk_buf);
        HcStatus status = read_small(file, frames->v4_tiles_at + copied, chunk, scratch, chunk_buf);
        if (status != HC_OK) return status;
        jo_dma_copy(chunk_buf, (void *)(vram_base + copied), chunk);
        copied += chunk;
    }

    for (unsigned p = 0u; p < frames->pose_count; ++p) {
        const uint32_t tbytes = frames->pose_bytes[p];
        layer->pose_w[p] = frames->pose_w[p];
        layer->pose_h[p] = frames->pose_h[p];
        for (unsigned a = 0u; a < frames->angle_count; ++a) {
            const uint32_t byte_off = frames->pose_offset[p] + tbytes * a;
            layer->tile_addr[p][a] = (uint16_t)(base_adr + byte_off / 8u);
        }
    }

    /* Generate and upload 13 dynamic Fresnel/Overshield/Camo CLUTs per distinct color. */
    uint32_t clut_cursor = frames->v4_tiles_bytes;
    const uint32_t clut_table_base = teams ? frames->teams_at : frames->frames_at;
    for (unsigned actor = 0u; actor < count; ++actor) {
        if (reuse_of[actor] >= 0) {
            for (unsigned s = 0u; s < HC_ACTOR_CLUT_SLOTS; ++s)
                layer->actor_clut[actor][s] = layer->actor_clut[reuse_of[actor]][s];
        } else {
            uint8_t raw_clut[HC_ACTOR_CLUT4_BYTES];
            HcStatus status = read_small(file, clut_table_base + (uint32_t)colors[actor] * HC_ACTOR_CLUT4_BYTES,
                                         HC_ACTOR_CLUT4_BYTES, scratch, raw_clut);
            if (status != HC_OK) return status;
            jo_color normal_lut[16];
            for (unsigned c = 0u; c < 16u; ++c)
                normal_lut[c] = (jo_color)read_be16(raw_clut + c * 2u);
            jo_color variants[HC_ACTOR_CLUT_SLOTS][16];
            build_actor_clut_variants(normal_lut, variants);
            const uint32_t actor_clut_bytes = HC_ACTOR_CLUT_SLOTS * HC_ACTOR_CLUT4_BYTES;
            jo_dma_copy(variants, (void *)(vram_base + clut_cursor), actor_clut_bytes);
            for (unsigned s = 0u; s < HC_ACTOR_CLUT_SLOTS; ++s)
                layer->actor_clut[actor][s] = (uint16_t)(base_adr + (clut_cursor + s * HC_ACTOR_CLUT4_BYTES) / 8u);
            clut_cursor += actor_clut_bytes;
        }
        layer->address[actor] = layer->tile_addr[0][0];
    }

    layer->width = frames->pose_w[0];
    layer->height = frames->pose_h[0];
    layer->ref_height = frames->ref_height ? frames->ref_height : frames->pose_h[0];
    layer->pose_count = frames->pose_count;
    layer->angle_count = frames->angle_count;
    layer->is_clut4 = 1u;
    layer->is_shared_clut4 = 1u;
    return HC_OK;
}

static __attribute__((optimize("Os"), noinline)) HcStatus open_live_poses(
    const char *name, HcEdition edition, bool teams, HcBuffer scratch,
    const uint8_t colors[HC_ACTORS], unsigned count, HcSaturnActorLayer *layer)
{
    HcSaturnDiscFile file = {0};
    ActorFrames frames;
    HcStatus status = hc_saturn_disc_open(&file, name);
    if (status != HC_OK) return status;
    status = read_actor_frames(&file, edition, scratch, &frames);
    if (status == HC_OK && teams && !frames.teams_at) status = HC_MISSING_SOURCE;

    if (status == HC_OK && frames.is_shared_clut4) {
        status = open_v4_shared(&file, &frames, teams, scratch, colors, count, layer);
        hc_saturn_disc_close(&file);
        return status;
    }
#ifdef HC_RENDER_PROBE_COMBINED
    hc_saturn_disc_close(&file);
    return status == HC_OK ? HC_INTEGRITY : status;
#else
    for (unsigned actor = 0u; status == HC_OK && actor < count; ++actor) {
        int reuse = -1;
        for (unsigned prev = 0u; prev < actor; ++prev) {
            if (colors[prev] == colors[actor]) {
                reuse = (int)prev;
                break;
            }
        }
        if (reuse >= 0) {
            for (unsigned p = 0u; p < frames.pose_count; ++p) {
                layer->pose_addr[actor][p] = layer->pose_addr[reuse][p];
                layer->pose_lut[actor][p] = layer->pose_lut[reuse][p];
            }
            layer->address[actor] = layer->pose_addr[actor][0];
            continue;
        }
        const uint32_t start = teams ? frames.teams_at : frames.frames_at;
        const uint32_t color_base = start + frames.color_stride * colors[actor];
        for (unsigned p = 0u; p < frames.pose_count; ++p) {
            const uint32_t pbytes = frames.pose_bytes[p];
            const uint32_t vram_needed = (pbytes + 31u) & ~31u;
            if (jo_sprite_free_memory() < vram_needed) {
                status = HC_CAPACITY;
                break;
            }
            const uint8_t *data;
            status = read_at(&file, color_base + frames.pose_offset[p], pbytes, scratch, &data);
            if (status != HC_OK) break;
            if (frames.is_clut4) {
                jo_color lut[16];
                memcpy(lut, data, HC_ACTOR_CLUT4_BYTES);
                int id = jo_sprite_add_4bits_lut(data + HC_ACTOR_CLUT4_BYTES,
                                                 frames.pose_w[p], frames.pose_h[p], lut);
                if (id < 0) {
                    status = HC_CAPACITY;
                    break;
                }
                layer->pose_addr[actor][p] = __jo_sprite_def[id].adr;
                layer->pose_lut[actor][p] = __jo_sprite_lut[id];
            } else {
                const jo_img texture = {.width = frames.pose_w[p], .height = frames.pose_h[p], .data = NULL};
                int id = jo_sprite_add(&texture);
                if (id < 0) {
                    status = HC_CAPACITY;
                    break;
                }
                layer->pose_addr[actor][p] = __jo_sprite_def[id].adr;
                layer->pose_lut[actor][p] = JO_VDP1_NO_PALETTE;
                jo_dma_copy(data, (void *)(JO_VDP1_VRAM + 8u * layer->pose_addr[actor][p]), pbytes);
            }
        }
        layer->address[actor] = layer->pose_addr[actor][0];
    }

    hc_saturn_disc_close(&file);
    if (status == HC_OK) {
        layer->width = frames.pose_w[0];
        layer->height = frames.pose_h[0];
        layer->ref_height = frames.ref_height ? frames.ref_height : frames.pose_h[0];
        layer->pose_count = frames.pose_count;
        layer->angle_count = 1u;
        layer->is_clut4 = frames.is_clut4;
        for (unsigned p = 0u; p < frames.pose_count; ++p) {
            layer->pose_w[p] = frames.pose_w[p];
            layer->pose_h[p] = frames.pose_h[p];
        }
    }
    return status;
#endif
}

#if defined(HC_SATURN_ACTOR_DEATH_POSE) && !defined(HC_RENDER_PROBE_COMBINED)
static __attribute__((optimize("Os"))) HcStatus open_dead_pose(
    const char *name, HcEdition edition, bool teams, HcBuffer scratch,
    const uint8_t colors[HC_ACTORS], unsigned count,
    uint16_t *width, uint16_t *height, uint16_t address[HC_ACTORS])
{
    HcSaturnDiscFile file = {0};
    ActorFrames frames;
    HcStatus status = hc_saturn_disc_open(&file, name);
    if (status != HC_OK) return status;
    status = read_actor_frames(&file, edition, scratch, &frames);
    if (status == HC_OK && frames.is_clut4) status = HC_INTEGRITY;
    if (status == HC_OK && teams && !frames.teams_at) status = HC_MISSING_SOURCE;
    for (unsigned actor = 0u; status == HC_OK && actor < count; ++actor) {
        int reuse = -1;
        for (unsigned prev = 0u; prev < actor; ++prev) {
            if (colors[prev] == colors[actor]) {
                reuse = (int)prev;
                break;
            }
        }
        if (reuse >= 0) {
            address[actor] = address[reuse];
            continue;
        }
        const uint32_t frame_bytes = frames.pose_bytes[0];
        if (jo_sprite_free_memory() < frame_bytes) {
            status = HC_CAPACITY;
            break;
        }
        const uint32_t start = teams ? frames.teams_at : frames.frames_at;
        const uint8_t *data;
        status = read_at(&file, start + frame_bytes * colors[actor], frame_bytes, scratch, &data);
        if (status != HC_OK) break;
        const jo_img texture = {.width = frames.pose_w[0], .height = frames.pose_h[0], .data = NULL};
        int id = jo_sprite_add(&texture);
        if (id < 0) {
            status = HC_CAPACITY;
            break;
        }
        address[actor] = __jo_sprite_def[id].adr;
        jo_dma_copy(data, (void *)(JO_VDP1_VRAM + 8u * address[actor]), frame_bytes);
    }
    hc_saturn_disc_close(&file);
    if (status == HC_OK) {
        *width = frames.pose_w[0];
        *height = frames.pose_h[0];
    }
    return status;
}
#endif

typedef struct {
    uint32_t gen, prev_fire_wait, prev_heat;
    uint16_t prev_loaded;
    uint8_t prev_wep, flash_wep, latch_frames, variant, valid, event_latched;
} OppMuzzleLatch;

static OppMuzzleLatch opp_muzzle[HC_VIEWS][HC_ACTORS];
static uint8_t last_pass_probe[HC_VIEWS][HC_ACTORS];
static const uint8_t actor_bit[HC_ACTORS] = {1u, 2u, 4u, 8u};

#ifdef __sh__
typedef struct {
    HcCollisionPoint eye, pos;
    int32_t height;
    uint16_t tick;
    uint8_t flags; /* bit0=valid, bit1=visible, bit2=alive */
} ActorLosCache;

static const void *actor_los_collision;
static ActorLosCache actor_los_cache[HC_VIEWS][HC_ACTORS];
static const HcMatch *cached_proj_match;
static uint32_t cached_proj_tick;
static uint8_t cached_proj_mask, cached_proj_valid;
#endif

static uint8_t scan_trace_owners(const HcMatch *match)
{
#ifdef __sh__
    if (cached_proj_valid && cached_proj_match == match && cached_proj_tick == match->tick)
        return cached_proj_mask;
#endif
    uint8_t mask = 0u;
    const HcMatchProjectile *p = match->projectiles;
    for (unsigned i = 0u; i < HC_MATCH_PROJECTILES; ++i, ++p) {
        if (!p->trace_segment) continue;
        const uint8_t owner = p->owner;
        if (owner < HC_ACTORS && p->owner_generation == match->actors[owner].generation)
            mask |= actor_bit[owner];
    }
#ifdef __sh__
    cached_proj_match = match;
    cached_proj_tick = match->tick;
    cached_proj_mask = mask;
    cached_proj_valid = 1u;
#endif
    return mask;
}

static void reset_actor_caches(void)
{
    memset(opp_muzzle, 0, sizeof(opp_muzzle));
    memset(last_pass_probe, 0, sizeof(last_pass_probe));
#ifdef __sh__
    actor_los_collision = NULL;
    memset(actor_los_cache, 0, sizeof(actor_los_cache));
    cached_proj_valid = 0u;
#endif
}

__attribute__((optimize("Os"))) void hc_saturn_actors_observe_events(const HcMatchEvents *events)
{
    if (!events || !events->items) return;
    for (size_t i = 0u; i < events->count; ++i) {
        const HcMatchEvent *ev = &events->items[i];
        /* Death carries the killer in actor and the victim in target. */
        const unsigned slot = ev->kind == HC_MATCH_DIED ? ev->target : ev->actor;
        if (slot >= HC_ACTORS) continue;
        if (ev->kind == HC_MATCH_FIRED) {
            if ((ev->vehicle_weapon != HC_VEH_WEP_NONE &&
                 ev->vehicle_weapon != HC_VEH_WEP_WARTHOG_CHAINGUN &&
                 ev->vehicle_weapon != HC_VEH_WEP_ROCKET_WARTHOG) ||
                ev->weapon >= HC_WEAPONS ||
                ev->weapon == HC_FLAMETHROWER)
                continue;
            for (unsigned v = 0u; v < HC_VIEWS; ++v) {
                OppMuzzleLatch *m = &opp_muzzle[v][slot];
                m->latch_frames = 2u;
                m->flash_wep = ev->weapon;
                m->variant ^= 1u;
                m->event_latched = 1u;
            }
        } else if (ev->kind == HC_MATCH_DIED || ev->kind == HC_MATCH_SPAWNED ||
                   ev->kind == HC_MATCH_WEAPON_SELECTED) {
            for (unsigned v = 0u; v < HC_VIEWS; ++v) {
                opp_muzzle[v][slot].latch_frames = 0u;
                opp_muzzle[v][slot].event_latched = 0u;
            }
        }
    }
}

static __attribute__((optimize("Os"), noinline)) void update_opp_muzzle(
    uint8_t viewer, uint8_t actor, const HcMatchActor *state, bool proj_fired,
    uint8_t wep_override, uint32_t wait_override)
{
    if (viewer >= HC_VIEWS || actor >= HC_ACTORS) return;
    OppMuzzleLatch *m = &opp_muzzle[viewer][actor];
    if (!state->alive) {
        memset(m, 0, sizeof(*m));
        return;
    }
    const bool is_override = wep_override < HC_WEAPONS;
    const uint8_t wep_slot = state->active_weapon < 2u ? state->active_weapon : 0u;
    const HcMatchWeapon *w = &state->weapons[wep_slot];
    const uint8_t wep_id = is_override ? wep_override : w->id;
    const uint32_t fwait = is_override ? wait_override : w->fire_wait;
    const uint32_t heat = is_override ? 0u : w->heat;
    const uint16_t loaded = is_override ? 0u : w->loaded;
    if (m->event_latched) {
        m->event_latched = 0u;
    } else {
        bool fired = false;
        if (wep_id != HC_FLAMETHROWER) {
            if (is_override) {
                if (fwait > 0u && (!m->valid || m->gen != state->generation || m->prev_wep != wep_id ||
                                   fwait > m->prev_fire_wait || m->prev_fire_wait == 0u))
                    fired = true;
            } else if (m->valid && m->gen == state->generation && m->prev_wep == wep_id) {
                if (fwait > m->prev_fire_wait || loaded < m->prev_loaded ||
                    heat > m->prev_heat || (fwait > 0u && m->prev_fire_wait == 0u))
                    fired = true;
            }
            if (!fired && proj_fired)
                fired = true;
        }
        if (fired) {
            m->latch_frames = 2u;
            m->flash_wep = wep_id;
            m->variant ^= 1u;
        } else if (m->latch_frames > 0u) {
            --m->latch_frames;
        }
    }
    m->gen = state->generation;
    m->prev_fire_wait = fwait;
    m->prev_heat = heat;
    m->prev_loaded = loaded;
    m->prev_wep = wep_id;
    m->valid = 1u;
}

/* Render 3P opponent firing flash using the exact owned WEAPFX.HCS CLUT4 sprite
   (JO_VDP1_CMD_SCALED_SPRITE, HALF_TRANSPARENT, 8..22 px) strictly after BSP LOS.
   Zero untextured polygons; fails closed cleanly if WEAPFX.HCS is absent or weapon is Flamethrower. */
static __attribute__((optimize("Os"))) HcStatus stage_opp_muzzle(
    const jo_vdp1_window *window, uint8_t viewer, uint8_t actor,
    HcEffectRect rect, uint8_t angle_idx, bool h_flip, bool is_gunner, uint16_t actor_key)
{
#if defined(HC_RENDER_PROBE_MUZZLE) || defined(HC_SATURN_WEAPFX_LINKED)
    if (viewer >= HC_VIEWS || actor >= HC_ACTORS) return HC_OK;
    OppMuzzleLatch *m = &opp_muzzle[viewer][actor];
    if (!m->latch_frames) return HC_OK;
    const uint8_t wep = m->flash_wep;
    if (wep >= HC_WEAPONS || wep == HC_FLAMETHROWER) return HC_OK;

    uint16_t srca = 0u, size = 0u, colr = 0u;
    if (!hc_saturn_muzzle_get_3p_sprite(wep, m->variant, &srca, &size, &colr))
        return HC_OK;

    const int w = (int)rect.width, h = (int)rect.height;
    int x_pct = is_gunner ? 50 : 36;
    if (angle_idx == 1u) x_pct = h_flip ? 80 : 20;
    else if (angle_idx == 2u) x_pct = h_flip ? 94 : 6;
    else if (angle_idx == 3u) x_pct = h_flip ? 84 : 16;
    else if (angle_idx == 4u) x_pct = is_gunner ? 50 : 68;
    const int y_pct = (is_gunner || wep == HC_ROCKET_LAUNCHER || wep == HC_FUEL_ROD) ? 26 : 38;
    const int mx = (int)rect.x + (w * x_pct) / 100;
    const int my = (int)rect.y + (h * y_pct) / 100;

    int sz = h / 3;
    if (wep == HC_ROCKET_LAUNCHER || wep == HC_FUEL_ROD || wep == HC_SHOTGUN)
        sz = (sz * 5) / 4;
    if (m->latch_frames == 1u)
        sz = (sz * 3) / 4;
    if (sz < 8) sz = 8;
    if (sz > 22) sz = 22;

    const int half = sz >> 1;
    const int x0 = mx - half;
    const int y0 = my - half;
    const int x1 = x0 + sz - 1;
    const int y1 = y0 + sz - 1;
    if (x1 < window->left || x0 > window->right || y1 < window->top || y0 > window->bottom)
        return HC_OK;

    const int xa = x0 - window->origin_x, ya = y0 - window->origin_y;
    const int xc = x1 - window->origin_x, yc = y1 - window->origin_y;
    if (xa < -1024 || xc > 1023 || ya < -1024 || yc > 1023)
        return HC_OK;

    const uint16_t fkey = (angle_idx == 4u)
        ? (actor_key < JO_VDP1_MAX_KEY ? (uint16_t)(actor_key + 1u) : actor_key)
        : (actor_key > 2u ? (uint16_t)(actor_key - 1u) : 2u);
    const uint16_t ctrl = (uint16_t)(JO_VDP1_CMD_SCALED_SPRITE |
                                     ((m->variant & 1u) ? JO_VDP1_H_FLIP : 0u));
    const jo_vdp1_command cmd = {
        .ctrl = ctrl,
        .pmod = (uint16_t)(JO_VDP1_COLOR_MODE_16_LOOKUP | JO_VDP1_END_CODE_DISABLE |
                           JO_VDP1_WINDOW_IN | JO_VDP1_COLOR_CALC_HALF_TRANSPARENT),
        .colr = colr,
        .srca = srca,
        .size = size,
        .xa = (short)xa, .ya = (short)ya,
        .xc = (short)xc, .yc = (short)yc
    };
    return hc_saturn_scene_append(&cmd, fkey);
#else
    (void)window; (void)viewer; (void)actor;
    (void)rect; (void)angle_idx; (void)h_flip; (void)is_gunner; (void)actor_key;
    return HC_OK;
#endif
}

__attribute__((optimize("Os"), noinline)) HcStatus hc_saturn_actors_open(
    HcSaturnActorLayer *out, HcEdition edition, const HcSession *session,
    const HcMatch *match, HcBuffer scratch)
{
    reset_actor_caches();
    HcSaturnActorLayer layer = {0};
    HcRosterLayout layout;
    uint8_t colors[HC_ACTORS];
    if (!out || out->humans || !session || !match || (unsigned)edition > HC_PC)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;
    HcRoster roster = session->launch.options.roster;
    if (roster.kind != HC_GAMEPLAY || hc_roster_layout(roster, &layout) != HC_OK)
        return HC_INVALID_ARGUMENT;
    layer.humans = layout.views;
    layer.count = roster.humans + roster.bots;
    const bool teams = match->config.mode == HC_GAME_CTF ||
                       match->config.variant == HC_MODE_CTF ||
                       match->config.variant == HC_MODE_TEAM_SLAYER;
    uint32_t color_mask = 0;
    for (uint8_t actor = 0; actor < layer.count; ++actor) {
        uint8_t color = actor;
        if (teams) {
            color = match->actors[actor].team;
            if (color >= HC_ACTOR_TEAM_COLORS) return HC_INTEGRITY;
        } else if (layout.actors[actor] == HC_HUMAN) {
            HcStatus status = hc_session_actor_color(session, actor, &color);
            if (status != HC_OK) return status;
        } else {
            while (color_mask & (UINT32_C(1) << color))
                color = (uint8_t)((color + 1) % HC_MENU_COLORS);
        }
        colors[actor] = color;
        color_mask |= UINT32_C(1) << color;
    }
    layer.first_sprite = jo_sprite_count();
    HcStatus status = open_live_poses("ACTORCOL.HCC", edition, teams, scratch, colors, layer.count, &layer);
#if defined(HC_SATURN_ACTOR_DEATH_POSE) && !defined(HC_RENDER_PROBE_COMBINED)
    /* v4 ACTORCOL.HCC already contains the 3-frame animated death fall; skip ACTORDED.HCC. */
    if (status == HC_OK && !layer.is_shared_clut4)
        status = open_dead_pose("ACTORDED.HCC", edition, teams, scratch, colors, layer.count,
                                &layer.dead_width, &layer.dead_height, layer.dead_address);
#endif
    layer.end_sprite = jo_sprite_count();
    if (status == HC_OK)
        *out = layer;
    else if (layer.first_sprite != layer.end_sprite)
        jo_sprite_free_from(layer.first_sprite);
    return status;
}

__attribute__((optimize("Os"))) HcStatus hc_saturn_actors_close(HcSaturnActorLayer *layer)
{
    if (!layer || !layer->humans) return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite) return HC_NOT_READY;
    jo_sprite_free_from(layer->first_sprite);
    reset_actor_caches();
    *layer = (HcSaturnActorLayer){0};
    return HC_OK;
}

void hc_saturn_actors_set_camo_blend(HcSaturnActorLayer *layer, HcSaturnActorCamoBlend blend)
{
    if (layer && (blend == HC_ACTOR_CAMO_MESH || blend == HC_ACTOR_CAMO_HALF))
        layer->camo_blend = (uint8_t)blend;
}

void hc_saturn_actors_set_shield_hit_mask(HcSaturnActorLayer *layer, uint8_t hit_mask)
{
    if (layer)
        layer->shield_hit_mask = hit_mask;
}

void hc_saturn_actors_set_visual_fx(HcSaturnActorLayer *layer, const HcSaturnActorVisualFx fx[HC_ACTORS])
{
    if (!layer) return;
    if (!fx) {
        memset(layer->visual_fx, 0, sizeof(layer->visual_fx));
        layer->visual_fx_set = 0u;
        return;
    }
    memcpy(layer->visual_fx, fx, sizeof(layer->visual_fx));
    layer->visual_fx_set = 1u;
}

/* Pure integer atan2 in 16-bit binary turns (0..65535), accurate to ~1.5 degrees. */
static uint16_t atan2_u16(int32_t dy, int32_t dx)
{
    uint32_t ax = dx < 0 ? (0u - (uint32_t)dx) : (uint32_t)dx;
    uint32_t ay = dy < 0 ? (0u - (uint32_t)dy) : (uint32_t)dy;
    if (!ax && !ay) return 0u;
    while ((ax | ay) > 0x7fffu) {
        ax >>= 1;
        ay >>= 1;
    }
    const uint32_t max_v = ax >= ay ? ax : ay;
    const uint32_t min_v = ax >= ay ? ay : ax;
    uint32_t a = 0u;
    if (max_v > 0u) {
#ifdef __sh__
        const uint32_t term = (uint32_t)jo_int_div((int)(2238u * min_v), (int)max_v);
        a = (uint32_t)jo_int_div((int)(min_v * (10430u - term)), (int)max_v);
#else
        a = (min_v * (10430u - (2238u * min_v) / max_v)) / max_v;
#endif
    }
    uint32_t oct = ax >= ay ? a : (16384u - a);
    if (dx < 0) oct = 32768u - oct;
    if (dy < 0) oct = (65536u - oct) & 0xffffu;
    return (uint16_t)oct;
}

static void select_v4_angle(uint16_t actor_yaw, HcCollisionPoint actor_pos,
                            HcCollisionPoint viewer_pos, uint8_t angle_count,
                            uint8_t *out_angle, bool *out_h_flip)
{
    if (angle_count < HC_ACTOR_V4_ANGLES) {
        *out_angle = 0u;
        *out_h_flip = false;
        return;
    }
    const uint16_t to_viewer = atan2_u16(viewer_pos.y - actor_pos.y, viewer_pos.x - actor_pos.x);
    const uint16_t rel = (uint16_t)(actor_yaw - to_viewer);
    const uint8_t octant = (uint8_t)(((uint16_t)(rel + 4096u)) >> 13);
    if (octant <= 4u) {
        *out_angle = octant;
        *out_h_flip = false;
    } else {
        *out_angle = (uint8_t)(8u - octant);
        *out_h_flip = true;
    }
}

static __attribute__((optimize("Os"))) uint8_t select_v4_pose(
    const HcMatch *match, const HcMatchActor *state,
    uint8_t actor, const HcSaturnActorVisualFx *fx,
    uint8_t pose_count)
{
    if (pose_count <= 1u) return HC_ACTOR_POSE_IDLE;
    if (!state->alive) {
        if (pose_count >= HC_ACTOR_INFANTRY_POSES) {
            /* Death age is independent of the respawn delay and mode penalties. */
            const uint32_t elapsed = state->airborne_ticks;
            if (elapsed < 7u) return HC_ACTOR_POSE_DEATH_0;
            if (elapsed < 15u) return HC_ACTOR_POSE_DEATH_1;
            return HC_ACTOR_POSE_DEATH_2;
        }
        return HC_ACTOR_POSE_IDLE;
    }

    const uint8_t wep_slot = state->active_weapon < 2u ? state->active_weapon : 0u;
    const HcMatchWeapon *active_weapon = &state->weapons[wep_slot];
#ifdef HC_RENDER_PROBE_CTF_FLAGS
    const bool carrying = hc_saturn_objective_carrier(match, actor);
#else
    const bool carrying = false;
#endif
    const int32_t vx = state->velocity.x;
    const int32_t vy = state->velocity.y;
    const uint32_t ax = (uint32_t)(vx < 0 ? -(int64_t)vx : (int64_t)vx);
    const uint32_t ay = (uint32_t)(vy < 0 ? -(int64_t)vy : (int64_t)vy);

    if (pose_count >= HC_ACTOR_INFANTRY_POSES) {
        if (state->melee_wait > 0u) return HC_ACTOR_POSE_MELEE;
        if (!carrying && state->throw_frame > 0u) return HC_ACTOR_POSE_GRENADE;
        if (state->stun_wait > 0u || fx->hit_ticks >= 11u || fx->flesh_hit_ticks >= 10u)
            return HC_ACTOR_POSE_FLINCH;
    }
    if (!state->grounded) return HC_ACTOR_POSE_AIRBORNE;
    if (state->stance != 0u) return HC_ACTOR_POSE_CROUCH;
    if (!carrying && (active_weapon->fire_wait > 0u || (pose_count < HC_ACTOR_INFANTRY_POSES && state->melee_wait > 0u)))
        return HC_ACTOR_POSE_FIRE;
    if (ax + ay > 2048u)
        return (uint8_t)(HC_ACTOR_POSE_RUN_0 + (((match->tick / 4u) + actor) & 3u));
    return HC_ACTOR_POSE_IDLE;
}

static bool viewer_camera_eye(const HcMatch *match, uint8_t viewer, HcCollisionPoint *eye_out)
{
#ifdef HC_MATCH_WARTHOGS
    HcCollisionPoint fwd;
    if (hc_match_warthog_camera(match, viewer, eye_out, &fwd) == HC_OK)
        return true;
#endif
    return hc_match_camera(match, viewer, eye_out) == HC_OK;
}

static int32_t actor_probe_height(const HcMatchBipedRules *biped, const HcMatchActor *state)
{
    if (!state->alive)
        return biped->radius;
    if (!state->stance)
        return biped->height[0];
    if (state->stance == UINT16_MAX)
        return biped->height[1];
    const int32_t diff = biped->height[1] - biped->height[0];
    return biped->height[0] + (((diff >> 2) * (int32_t)(state->stance >> 2)) >> 12);
}

static uint32_t point_manhattan(HcCollisionPoint a, HcCollisionPoint b)
{
    const uint32_t dx = a.x >= b.x ? (uint32_t)a.x - (uint32_t)b.x : (uint32_t)b.x - (uint32_t)a.x;
    const uint32_t dy = a.y >= b.y ? (uint32_t)a.y - (uint32_t)b.y : (uint32_t)b.y - (uint32_t)a.y;
    const uint32_t dz = a.z >= b.z ? (uint32_t)a.z - (uint32_t)b.z : (uint32_t)b.z - (uint32_t)a.z;
    return dx + dy + dz;
}

static bool actor_bsp_probe_clear(const HcMatch *match, HcCollisionPoint eye, HcCollisionPoint probe)
{
    HcSweepHit hit = {0};
    return hc_collision_sweep(match->config.collision, eye, probe,
                              (HcSweepBody){0, 0}, match->config.collision_scratch, &hit) != HC_OK ||
           !hit.hit;
}

static __attribute__((optimize("Os"), noinline)) bool actor_bsp_visible(
    const HcMatch *match, uint8_t viewer, uint8_t actor,
    HcCollisionPoint eye, HcCollisionPoint pos,
    int32_t height, int32_t radius, bool alive, uint16_t rect_width)
{
    const int32_t chest_z = pos.z + (height >> 1);
    const HcCollisionPoint chest_probe = { pos.x, pos.y, chest_z };
#ifdef __sh__
    const void *col_data = match->config.collision->data;
    if (actor_los_collision != col_data) {
        actor_los_collision = col_data;
        memset(actor_los_cache, 0, sizeof(actor_los_cache));
    }
    ActorLosCache *cache = (viewer < HC_VIEWS && actor < HC_ACTORS) ? &actor_los_cache[viewer][actor] : NULL;
    const uint8_t alive_bit = alive ? 4u : 0u;
    const uint8_t wide_bit = (rect_width >= 12u) ? 8u : 0u;
    if (cache && (cache->flags & 13u) == (1u | alive_bit | wide_bit)) {
        const uint32_t move = point_manhattan(eye, cache->eye) + point_manhattan(pos, cache->pos);
        if (move == 0u && cache->height == height)
            return (cache->flags & 2u) != 0u;
        if (!(cache->flags & 2u) && (uint16_t)(match->tick - cache->tick) < 2u && move < 16384u) {
            if (!actor_bsp_probe_clear(match, eye, chest_probe))
                return false;
            last_pass_probe[viewer][actor] = 0u;
            cache->eye = eye;
            cache->pos = pos;
            cache->height = height;
            cache->tick = (uint16_t)match->tick;
            cache->flags = (uint8_t)(3u | alive_bit | wide_bit);
            return true;
        }
    }
#endif

    HcCollisionPoint probes[5];
    probes[0] = chest_probe;
    unsigned probe_count = 1u;
    if (alive) {
        probes[1] = (HcCollisionPoint){ pos.x, pos.y, pos.z + ((height * 7) >> 3) };
        probes[2] = (HcCollisionPoint){ pos.x, pos.y, pos.z + (height >> 2) };
        probe_count = 3u;
        const int32_t lat = (radius * 3) >> 2;
        if (lat > 0 && rect_width >= 12u) {
            const int32_t dx = pos.x - eye.x;
            const int32_t dy = pos.y - eye.y;
            const uint32_t adx = dx < 0 ? (0u - (uint32_t)dx) : (uint32_t)dx;
            const uint32_t ady = dy < 0 ? (0u - (uint32_t)dy) : (uint32_t)dy;
            /* Skip lateral shoulder probes beyond ~8 Halo units or narrow silhouettes. */
            if (adx + ady <= 524288u) {
                int32_t px, py;
                if (adx >= ady && ady < (adx >> 1)) {
                    px = 0;
                    py = lat;
                } else if (ady > adx && adx < (ady >> 1)) {
                    px = lat;
                    py = 0;
                } else {
                    const int32_t d = (lat * 11) >> 4;
                    px = ((dx ^ dy) >= 0) ? -d : d;
                    py = d;
                }
                probes[3] = (HcCollisionPoint){ pos.x + px, pos.y + py, chest_z };
                probes[4] = (HcCollisionPoint){ pos.x - px, pos.y - py, chest_z };
                probe_count = 5u;
            }
        }
    }

    const bool valid_slot = viewer < HC_VIEWS && actor < HC_ACTORS;
    unsigned first = valid_slot ? last_pass_probe[viewer][actor] : 0u;
    if (first >= probe_count) first = 0u;

    bool visible = false;
    for (unsigned step = 0u; step < probe_count; ++step) {
        const unsigned i = step == 0u ? first : (step <= first ? step - 1u : step);
        if (actor_bsp_probe_clear(match, eye, probes[i])) {
            if (valid_slot) last_pass_probe[viewer][actor] = (uint8_t)i;
            visible = true;
            break;
        }
    }

#ifdef __sh__
    if (cache) {
        cache->eye = eye;
        cache->pos = pos;
        cache->height = height;
        cache->tick = (uint16_t)match->tick;
        cache->flags = (uint8_t)(1u | (visible ? 2u : 0u) | alive_bit | wide_bit);
    }
#endif
    return visible;
}

#ifdef HC_MATCH_WARTHOGS
static __attribute__((optimize("Os"), noinline)) HcStatus seat_offset_oriented(
    const HcMatchWarthog *car, HcCollisionPoint local, HcCollisionPoint *out)
{
    if (car->motion.roll) {
        const jo_fixed cr = jo_cos_angle((jo_angle)car->motion.roll);
        const jo_fixed sr = jo_sin_angle((jo_angle)car->motion.roll);
        const int32_t y = (int32_t)(((int64_t)local.y * cr - (int64_t)local.z * sr) >> 16);
        const int32_t z = (int32_t)(((int64_t)local.y * sr + (int64_t)local.z * cr) >> 16);
        local.y = y;
        local.z = z;
    }
    if (car->motion.pitch) {
        const jo_fixed cp = jo_cos_angle((jo_angle)car->motion.pitch);
        const jo_fixed sp = jo_sin_angle((jo_angle)car->motion.pitch);
        const int32_t x = (int32_t)(((int64_t)local.x * cp + (int64_t)local.z * sp) >> 16);
        const int32_t z = (int32_t)(((int64_t)local.z * cp - (int64_t)local.x * sp) >> 16);
        local.x = x;
        local.z = z;
    }
    return hc_warthog_offset(car->motion.position, car->motion.yaw, local, out);
}

/* Use each clip's original root at its own vehicle marker. The mounted
   tiles include feet and hands, with the seat origin at the tile center. */
static uint8_t mounted_pose(const HcMatchWarthog *car, HcVehicleSeat seat)
{
    const HcVehicleClass cls = (HcVehicleClass)car->source->chassis.vehicle_class;
    if (cls == HC_VCLASS_WARTHOG) {
        if (seat == HC_VSEAT_GUNNER) return HC_ACTOR_POSE_HOG_GUNNER;
        if (seat == HC_VSEAT_PASSENGER) return HC_ACTOR_POSE_HOG_PASSENGER;
        if (seat == HC_VSEAT_DRIVER) return HC_ACTOR_POSE_HOG_DRIVER;
    }
    if (cls == HC_VCLASS_SCORPION && seat == HC_VSEAT_PASSENGER) return HC_ACTOR_POSE_TANK_PASSENGER;
    if (cls == HC_VCLASS_GHOST) return HC_ACTOR_POSE_GHOST_DRIVER;
    if (cls == HC_VCLASS_TURRET) return HC_ACTOR_POSE_SHADE_GUNNER;
    return 0;
}

/* Resolve open-seat vehicle occupant world position, facing yaw, seated-crop flag, and
   standing-gunner flag from owned seat marker offsets. Returns false for closed seats
   (Banshee closed canopy with baked pilot, Scorpion closed driver hatch). */
static __attribute__((optimize("Os"), noinline)) bool resolve_vehicle_occupant_seat(
    const HcMatchWarthog *car, HcVehicleSeat seat, uint16_t actor_yaw, bool use_mount,
    HcCollisionPoint *pos_out, uint16_t *yaw_out, bool *seated_out, bool *is_gunner_out)
{
    if (!car || !car->source) return false;
    const HcVehicleClass vclass = (HcVehicleClass)car->source->chassis.vehicle_class;
    if (vclass == HC_VCLASS_BANSHEE) return false;
    if (vclass == HC_VCLASS_SCORPION && seat == HC_VSEAT_DRIVER) return false;

    if (use_mount) {
        const HcCollisionPoint mount = seat == HC_VSEAT_GUNNER ? car->source->gunner_mount :
            seat == HC_VSEAT_PASSENGER ? car->source->passenger_mount : car->source->mount;
        *seated_out = false;
        *is_gunner_out = seat == HC_VSEAT_GUNNER;
        *yaw_out = (*is_gunner_out || vclass == HC_VCLASS_TURRET) ? car->motion.turret_yaw :
                   seat == HC_VSEAT_PASSENGER ? actor_yaw : car->motion.yaw;
        return seat_offset_oriented(car, mount, pos_out) == HC_OK;
    }
    *seated_out = true;
    *is_gunner_out = false;
    if (seat == HC_VSEAT_GUNNER) {
        /* Warthog / Rocket Warthog turret gunner: stands on rear deck behind turret mount,
           orbiting with car->motion.turret_yaw around the owned gun-mount base pivot. */
        const HcCollisionPoint pivot_local = {
            car->source->gunner_mount.x + 8050,
            car->source->gunner_mount.y,
            car->source->gunner_mount.z - 21074
        };
        HcCollisionPoint pivot_w;
        if (seat_offset_oriented(car, pivot_local, &pivot_w) != HC_OK)
            return false;
        if (hc_warthog_offset(pivot_w, car->motion.turret_yaw,
                              (HcCollisionPoint){-13107, 0, 0}, pos_out) != HC_OK)
            return false;
        *yaw_out = car->motion.turret_yaw;
        *seated_out = false;
        *is_gunner_out = true;
        return true;
    }
    if (seat == HC_VSEAT_PASSENGER) {
        HcCollisionPoint local = car->source->passenger_mount;
        local.z -= 17039;
        if (seat_offset_oriented(car, local, pos_out) != HC_OK)
            return false;
        *yaw_out = actor_yaw;
        return true;
    }
    if (vclass == HC_VCLASS_TURRET) {
        /* Shade Turret open cradle pilot: seated inside the rotating turret cradle,
           aligned behind the gun pod and in front of the purple backrest. */
        const HcCollisionPoint pivot_local = { 5243, 0, car->source->mount.z - 2621 };
        HcCollisionPoint pivot_w;
        if (seat_offset_oriented(car, pivot_local, &pivot_w) != HC_OK)
            return false;
        if (hc_warthog_offset(pivot_w, car->motion.turret_yaw,
                              (HcCollisionPoint){-11796, 0, 0}, pos_out) != HC_OK)
            return false;
        *yaw_out = car->motion.turret_yaw;
        return true;
    }
    HcCollisionPoint local = car->source->mount;
    if (vclass == HC_VCLASS_GHOST) {
        local.x -= 4915;
        local.z += 4588;
    } else {
        local.z -= 6554;
    }
    if (seat_offset_oriented(car, local, pos_out) != HC_OK)
        return false;
    *yaw_out = car->motion.yaw;
    return true;
}
#endif

__attribute__((optimize("Os"))) HcStatus hc_saturn_actors_stage(
    const HcSaturnActorLayer *layer, const HcMatch *match, uint8_t viewer,
    uint32_t *staged_mask)
{
    if (!layer || !match || !match->config.rules || !staged_mask || viewer >= layer->humans ||
        __jo_vdp1_current_window != viewer) return HC_INVALID_ARGUMENT;
    *staged_mask = 0;
#ifdef HC_RENDER_PROBE_CTF_FLAGS
    if (layer->objectives) layer->objectives->attached_mask = 0;
#endif
    if (!layer->count) return HC_OK;
    const jo_vdp1_window *window = &__jo_vdp1_windows[viewer];
    const int32_t height = match->config.rules->biped.height[0];
    const int32_t base_shields = match->config.rules->biped.shields;
    const int32_t biped_radius = match->config.rules->biped.radius;
    const int radius_jo = biped_radius > 0 ? (int)((biped_radius * 16 + 32768) >> 16) : 0;
    int min_key = (int)(__jo_vdp1_near_z >> 16) + __jo_vdp1_depth_bias;
    if (min_key < 2) min_key = 2;
    const HcCollisionPoint viewer_pos = match->actors[viewer].position;
    const uint16_t ref_h = layer->ref_height ? layer->ref_height : layer->height;
    const bool can_los = match->config.collision != NULL &&
                         match->config.collision_scratch != NULL;
    bool have_eye = false;
    bool eye_valid = false;
    HcCollisionPoint eye_pt = {0};
    const uint8_t trace_owners = scan_trace_owners(match);
#ifdef HC_MATCH_WARTHOGS
    const HcMatchWarthog *const viewer_car = hc_match_vehicle_occupant(match, viewer, NULL);
#endif

    jo_fixed native[12];
    int32_t matrix[12];
    jo_3d_get_matrix(native);
    for (unsigned i = 0; i < 12; ++i) matrix[i] = native[i];

    for (uint8_t actor = 0; actor < layer->count; ++actor) {
        const uint8_t bit = actor_bit[actor];
        const HcMatchActor *state = &match->actors[actor];
        const bool alive = state->alive != 0u;
        HcCollisionPoint render_pos = state->position;
        uint16_t render_yaw = state->yaw;
        uint8_t seat_pose = 0;
        bool seated_crop = false;
        bool is_gunner = false;
        bool same_vehicle = false;
#ifdef HC_MATCH_WARTHOGS
        HcVehicleSeat occ_seat = HC_VSEAT_NONE;
        const HcMatchWarthog *const occ_car = hc_match_vehicle_occupant(match, actor, &occ_seat);
        if (occ_car) {
            if (layer->is_shared_clut4 && layer->pose_count == HC_ACTOR_V4_POSES && occ_car->source)
                seat_pose = mounted_pose(occ_car, occ_seat);
            if (!alive ||
                (actor == viewer && occ_seat == HC_VSEAT_PASSENGER) ||
                !resolve_vehicle_occupant_seat(occ_car, occ_seat, state->yaw, seat_pose != 0,
                                               &render_pos, &render_yaw, &seated_crop, &is_gunner)) {
                if (viewer < HC_VIEWS && actor < HC_ACTORS)
                    memset(&opp_muzzle[viewer][actor], 0, sizeof(opp_muzzle[viewer][actor]));
                continue;
            }
            same_vehicle = (occ_car == viewer_car);
            if (is_gunner && occ_car->source && occ_car->source->primary_weapon) {
                update_opp_muzzle(viewer, actor, state, (trace_owners & bit) != 0u,
                                  occ_car->source->primary_weapon->weapon_id, occ_car->primary_wait_q16);
            } else if (occ_seat == HC_VSEAT_PASSENGER) {
                update_opp_muzzle(viewer, actor, state, (trace_owners & bit) != 0u, HC_WEAPONS, 0u);
            } else if (viewer < HC_VIEWS && actor < HC_ACTORS) {
                memset(&opp_muzzle[viewer][actor], 0, sizeof(opp_muzzle[viewer][actor]));
            }
        } else {
            if (actor == viewer) continue;
            update_opp_muzzle(viewer, actor, state, (trace_owners & bit) != 0u, HC_WEAPONS, 0u);
        }
#else
        if (actor == viewer) continue;
        update_opp_muzzle(viewer, actor, state, (trace_owners & bit) != 0u, HC_WEAPONS, 0u);
#endif

        /* Merge explicit visual_fx with live match overshield/camo/shield_hit_mask state. */
        HcSaturnActorVisualFx fx = layer->visual_fx_set ? layer->visual_fx[actor] : (HcSaturnActorVisualFx){0};
        if (alive) {
            if (state->overshield_ticks > 0u || (base_shields > 0 && state->shields > base_shields))
                fx.flags |= HC_ACTOR_FX_OVERSHIELD;
            if (state->camo_ticks > 0u)
                fx.flags |= HC_ACTOR_FX_CAMO;
        }
        if (layer->shield_hit_mask & bit)
            fx.flags |= HC_ACTOR_FX_SHIELD_HIT;

        uint16_t sprite_width, sprite_height, texture = 0u, lut = JO_VDP1_NO_PALETTE;
        uint8_t pose = HC_ACTOR_POSE_IDLE, angle_idx = 0u;
        bool use_clut4 = false, h_flip = false;

#ifdef HC_MATCH_WARTHOGS
        if (occ_car && layer->pose_count > 1u) {
            if (seat_pose) {
                pose = seat_pose;
            } else if (layer->pose_count >= HC_ACTOR_INFANTRY_POSES &&
                (fx.hit_ticks >= 11u || fx.flesh_hit_ticks >= 10u)) {
                pose = HC_ACTOR_POSE_FLINCH;
            } else if (is_gunner) {
                pose = (occ_car->primary_wait_q16 > 0u || (trace_owners & bit) != 0u)
                       ? HC_ACTOR_POSE_FIRE : HC_ACTOR_POSE_IDLE;
            } else if (occ_seat == HC_VSEAT_PASSENGER) {
                const uint8_t ws = state->active_weapon < 2u ? state->active_weapon : 0u;
                pose = (state->weapons[ws].fire_wait > 0u || (trace_owners & bit) != 0u)
                       ? HC_ACTOR_POSE_FIRE : HC_ACTOR_POSE_CROUCH;
            } else {
                pose = (occ_car->source->chassis.vehicle_class == HC_VCLASS_TURRET &&
                        occ_car->primary_wait_q16 > 0u)
                       ? HC_ACTOR_POSE_FIRE : HC_ACTOR_POSE_CROUCH;
            }
            if (pose >= layer->pose_count) pose = HC_ACTOR_POSE_IDLE;
        }
#endif

        if (layer->is_shared_clut4) {
#ifdef HC_MATCH_WARTHOGS
            if (!occ_car)
                pose = select_v4_pose(match, state, actor, &fx, layer->pose_count);
#else
            pose = select_v4_pose(match, state, actor, &fx, layer->pose_count);
#endif
            sprite_width = layer->pose_w[pose];
            sprite_height = layer->pose_h[pose];
            lut = layer->actor_clut[actor][HC_ACTOR_CLUT_NORMAL];
            use_clut4 = true;
        }
#ifdef HC_RENDER_PROBE_COMBINED
        else {
            continue;
        }
#else
        else if (!alive) {
#ifdef HC_SATURN_ACTOR_DEATH_POSE
            sprite_width = layer->dead_width;
            sprite_height = layer->dead_height;
            texture = layer->dead_address[actor];
#else
            continue;
#endif
        } else {
            if (layer->pose_count >= HC_ACTOR_MAX_POSES) {
#ifdef HC_MATCH_WARTHOGS
                if (!occ_car) {
                    pose = select_v4_pose(match, state, actor, &fx, layer->pose_count);
                    if (pose >= HC_ACTOR_POSE_RUN_0 && pose <= HC_ACTOR_POSE_RUN_3) {
                        const int64_t lateral = (int64_t)matrix[0] * state->velocity.x +
                                                (int64_t)matrix[6] * state->velocity.y;
                        if (lateral < 0) h_flip = true;
                    }
                }
#else
                pose = select_v4_pose(match, state, actor, &fx, layer->pose_count);
                if (pose >= HC_ACTOR_POSE_RUN_0 && pose <= HC_ACTOR_POSE_RUN_3) {
                    const int64_t lateral = (int64_t)matrix[0] * state->velocity.x +
                                            (int64_t)matrix[6] * state->velocity.y;
                    if (lateral < 0) h_flip = true;
                }
#endif
            }
            sprite_width = layer->pose_w[pose];
            sprite_height = layer->pose_h[pose];
            texture = layer->pose_addr[actor][pose];
            lut = layer->pose_lut[actor][pose];
            use_clut4 = layer->is_clut4 != 0u;
        }
#endif

        uint16_t pose_reference = ref_h;
#ifdef HC_RENDER_PROBE_CTF_FLAGS
        int swing = -1;
        if (layer->is_shared_clut4 && state->melee_wait && !seat_pose) {
            swing = hc_saturn_objective_pose(layer->objectives, match, actor, false);
            if (swing >= 0) {
                sprite_width = 24;
                sprite_height = pose_reference = 32;
            }
        }
#endif
        uint16_t draw_h = sprite_height;
        if (seated_crop && sprite_height >= 12u) {
            uint16_t crop_h = (uint16_t)(((uint32_t)ref_h * 3u) / 5u);
            crop_h &= (uint16_t)~1u;
            if (crop_h >= 8u && crop_h < sprite_height)
                draw_h = crop_h;
        }

        int32_t body_width, body_height;
        if (seat_pose) {
            /* Same world-space projection as the installer seat camera. */
            body_width = (seat_pose == HC_ACTOR_POSE_HOG_GUNNER ? 9 : 14) * 4096;
            body_height = 11 * 4096;
        } else {
#ifdef __sh__
        body_width = (sprite_width == pose_reference) ? height
                                                           : jo_int_div((int)((int32_t)height * (int32_t)sprite_width), (int)pose_reference);
        body_height = (draw_h == pose_reference) ? height
                                                      : jo_int_div((int)((int32_t)height * (int32_t)draw_h), (int)pose_reference);
#else
        body_width = (sprite_width == pose_reference) ? height
                                                           : ((int32_t)height * (int32_t)sprite_width) / (int32_t)pose_reference;
        body_height = (draw_h == pose_reference) ? height
                                                      : ((int32_t)height * (int32_t)draw_h) / (int32_t)pose_reference;
#endif

        }
        const HcBillboardExtent extent = {body_width, body_height, body_width >> 1,
                                          seat_pose ? body_height >> 1 : body_height};
        HcEffectRect rect;
        uint16_t depth;
        HcStatus status = hc_grenade_billboard(matrix, __jo_vdp1_projection_distance, __jo_vdp1_near_z,
            window->center_x, window->center_y, render_pos, extent, &rect, &depth);
        if (status == HC_NOT_READY) continue;
        if (status != HC_OK) return status;
        const int right = rect.x + rect.width - 1, bottom = rect.y + rect.height - 1;
        if (right < window->left || rect.x > window->right ||
            bottom < window->top || rect.y > window->bottom) continue;
        if (can_los && !same_vehicle) {
            if (!have_eye) {
                have_eye = true;
                eye_valid = viewer_camera_eye(match, viewer, &eye_pt);
            }
            const int32_t probe_h =
#ifdef HC_MATCH_WARTHOGS
                occ_car ? body_height :
#endif
                actor_probe_height(&match->config.rules->biped, state);
            if (eye_valid && !actor_bsp_visible(match, viewer, actor, eye_pt, render_pos,
                                                probe_h, match->config.rules->biped.radius, alive, rect.width))
                continue;
        }
        /* Defer atan2_u16 angle selection until actor passes frustum + viewport + BSP LOS. */
        if (layer->is_shared_clut4) {
            HcCollisionPoint angle_eye = viewer_pos;
#ifdef HC_MATCH_WARTHOGS
            if (viewer_car != NULL) {
                if (!have_eye) {
                    have_eye = true;
                    eye_valid = viewer_camera_eye(match, viewer, &eye_pt);
                }
                if (eye_valid)
                    angle_eye = eye_pt;
            }
#endif
            if (actor == viewer && !eye_valid) {
                angle_idx = 4u;
                h_flip = false;
            } else {
                select_v4_angle(render_yaw, render_pos, angle_eye, layer->angle_count, &angle_idx, &h_flip);
            }
            texture = layer->tile_addr[pose][angle_idx];
#ifdef HC_RENDER_PROBE_CTF_FLAGS
            if (swing >= 0)
                texture = layer->objectives->motion_address + (swing*5u + angle_idx)*48u;
#endif
        }

        uint16_t pmod = (use_clut4 ? JO_VDP1_COLOR_MODE_16_LOOKUP : JO_VDP1_COLOR_MODE_RGB) |
                        JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN;
        const bool disrupted = (fx.flags & (HC_ACTOR_FX_SHIELD_HIT | HC_ACTOR_FX_SHIELD_DEPLETED)) != 0u;
        const bool overshield_active = alive && (fx.flags & HC_ACTOR_FX_OVERSHIELD) != 0u;
        const bool camo_active = alive && (fx.flags & HC_ACTOR_FX_CAMO) && !disrupted;
        if (camo_active) {
            /* Default to HALF_TRANSPARENT refractive glass; when Overshield + Active Camo
               are both active, ALWAYS use HALF_TRANSPARENT with bright gold-white CLUT. */
            pmod |= (overshield_active || layer->camo_blend == HC_ACTOR_CAMO_HALF)
                    ? JO_VDP1_COLOR_CALC_HALF_TRANSPARENT : JO_VDP1_MESH;
        }

        /* Depth-sort at the closer of feet vs head along view-Z minus physical capsule radius,
           so downward pitch or oblique walls never occlude an exposed upper torso while
           keeping genuinely occluded actors behind walls and behind 1P viewmodel/muzzle. */
        const int32_t head_dz_jo = (int32_t)(((int64_t)(-matrix[5]) * (int64_t)(body_height * 16)) >> 32);
        const int closer_depth = (head_dz_jo < 0) ? ((int)depth + (int)head_dz_jo) : (int)depth;
        /* Mounted tiles are projected about the marker. Use the physical
           capsule radius without an extra standing-height correction. */
        /* Sort a body at its feet so the ground pickup's two-unit bias
           can keep it visible. Leave pickup depth and wall tests intact. */
        const int actor_depth = alive ? (seat_pose ? (int)depth : closer_depth) - radius_jo
                                      : (int)depth;
        int key_raw = actor_depth + __jo_vdp1_depth_bias;
        if (key_raw < min_key) key_raw = min_key;
        const uint16_t key = key_raw > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key_raw;
        const uint16_t ctrl = (uint16_t)(JO_VDP1_CMD_SCALED_SPRITE | (h_flip ? JO_VDP1_H_FLIP : 0u));

        bool carrying = false;
#ifdef HC_RENDER_PROBE_CTF_FLAGS
        if (alive && actor != viewer && layer->objectives && hc_saturn_objective_carrier(match, actor)) {
            carrying = true;
            status = hc_saturn_ctf_flags_stage_actor(layer->objectives, match, actor, rect,
                body_height, pose, angle_idx, h_flip, key);
            if (status != HC_OK) return status;
        }
#endif
        /* Dynamic Fresnel CLUT selection + 2-slice VDP1 bottom-to-top recharge wipe (v4). */
        if (layer->is_shared_clut4 && alive) {
            uint16_t base_lut = layer->actor_clut[actor][HC_ACTOR_CLUT_NORMAL];
            if (overshield_active)
                base_lut = layer->actor_clut[actor][HC_ACTOR_CLUT_OVERSHIELD_0 + ((match->tick >> 3) & 1u)];
            else if (camo_active)
                base_lut = layer->actor_clut[actor][HC_ACTOR_CLUT_CAMO];

            if (fx.flags & HC_ACTOR_FX_SHIELD_DEPLETED) {
                lut = layer->actor_clut[actor][HC_ACTOR_CLUT_DEPLETE_0 + ((match->tick >> 1) % 3u)];
            } else if (fx.flags & HC_ACTOR_FX_SHIELD_HIT) {
                lut = layer->actor_clut[actor][HC_ACTOR_CLUT_HIT_0 + ((match->tick >> 1) & 3u)];
            } else if ((fx.flags & HC_ACTOR_FX_SHIELD_RECHARGE) && fx.recharge_q8 > 0u &&
                       (sprite_width & 15u) == 0u && rect.height >= 2u) {
                /* 2-slice VDP1 split: bottom recharge_q8 rows shine with recharge Fresnel CLUT,
                   top rows retain base CLUT (exact 32-byte aligned srca row offset, zero extra VRAM). */
                uint16_t bot_rows = (uint16_t)(((uint32_t)draw_h * fx.recharge_q8 + 127u) >> 8);
                bot_rows = (uint16_t)((bot_rows + 1u) & ~1u);
                if (bot_rows > draw_h) bot_rows = draw_h;
                const uint16_t top_rows = (uint16_t)(draw_h - bot_rows);
                const uint16_t rech_lut = layer->actor_clut[actor][HC_ACTOR_CLUT_RECHARGE_0 + ((match->tick >> 1) & 1u)];
                if (top_rows > 0u && bot_rows > 0u) {
                    int top_h = ((int)rect.height * (int)top_rows) / (int)draw_h;
                    if (top_h < 1) top_h = 1;
                    if (top_h >= (int)rect.height) top_h = (int)rect.height - 1;
                    const int split_y = rect.y + top_h;
                    const jo_vdp1_command top_cmd = {
                        .ctrl = ctrl, .pmod = pmod, .colr = base_lut,
                        .srca = texture, .size = (unsigned short)((sprite_width / 8u) << 8 | top_rows),
                        .xa = (short)(rect.x - window->origin_x), .ya = (short)(rect.y - window->origin_y),
                        .xc = (short)(right - window->origin_x), .yc = (short)(split_y - 1 - window->origin_y)
                    };
                    const uint16_t bot_srca = (uint16_t)(texture + ((uint32_t)top_rows * (sprite_width / 2u)) / 8u);
                    const jo_vdp1_command bot_cmd = {
                        .ctrl = ctrl, .pmod = pmod, .colr = rech_lut,
                        .srca = bot_srca, .size = (unsigned short)((sprite_width / 8u) << 8 | bot_rows),
                        .xa = (short)(rect.x - window->origin_x), .ya = (short)(split_y - window->origin_y),
                        .xc = (short)(right - window->origin_x), .yc = (short)(bottom - window->origin_y)
                    };
                    status = hc_saturn_scene_append(&top_cmd, key);
                    if (status == HC_OK) status = hc_saturn_scene_append(&bot_cmd, key);
                    if (status == HC_OK && !carrying)
                        status = stage_opp_muzzle(window, viewer, actor, rect, angle_idx, h_flip, is_gunner, key);
                    if (status != HC_OK) return status;
                    *staged_mask |= bit;
                    continue;
                }
                lut = bot_rows ? rech_lut : base_lut;
            } else {
                lut = base_lut;
            }
        }

        const jo_vdp1_command command = {
            .ctrl = ctrl,
            .pmod = pmod,
            .colr = use_clut4 ? lut : JO_VDP1_NO_PALETTE,
            .srca = texture,
            .size = (unsigned short)((sprite_width / 8u) << 8 | draw_h),
            .xa = (short)(rect.x - window->origin_x), .ya = (short)(rect.y - window->origin_y),
            .xc = (short)(right - window->origin_x), .yc = (short)(bottom - window->origin_y)
        };
        status = hc_saturn_scene_append(&command, key);
        if (status == HC_OK && alive && !carrying)
            status = stage_opp_muzzle(window, viewer, actor, rect, angle_idx, h_flip, is_gunner, key);
        if (status != HC_OK) return status;
        if (alive) *staged_mask |= bit;
    }
    return HC_OK;
}
