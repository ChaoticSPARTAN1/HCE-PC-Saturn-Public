#include "shield_fx_layer.h"

#include <string.h>
#include "disc_io.h"
#include "hc/map_bank.h"
#include "scene_transaction.h"
#ifdef HC_RENDER_PROBE_RETICLES
#include "reticle_layer.h"
#endif

enum {
    HCSF_HEADER_BYTES = 16,
    HCSF_SLOT_BYTES = 16,
    HCSF_FRAME_BYTES = 20,
    HCSF_CLUT_BYTES = 32,
    HCSF_VERSION_V2 = 2,
    SHIELD_HEADROOM_COMMANDS = 16
};

typedef struct {
    uint16_t first_frame;
    uint16_t frame_count;
    uint16_t scale_q8;
    uint8_t kind;
    uint8_t frame_ticks;
    uint8_t blend_mode;
} DiscShieldSlot;

typedef struct {
    uint16_t width;
    uint16_t height;
    uint8_t format;
    uint8_t blend;
    uint32_t offset;
    uint32_t bytes;
    uint32_t crc;
} DiscShieldFrame;

/* Deterministic 8-direction unit circle table in Q14 (16384 = 1.0) for particle bursts. */
static const int16_t k_dir8_x[8] = { 16384,  11585,      0, -11585, -16384, -11585,      0,  11585 };
static const int16_t k_dir8_y[8] = {     0,  11585,  16384,  11585,      0, -11585, -16384, -11585 };
#ifndef HC_RENDER_PROBE_COMBINED
static uint8_t g_bank_scopes_loaded;
#endif

static uint16_t read_u16(const uint8_t *p)
{
    return (uint16_t)(((unsigned)p[0] << 8) | p[1]);
}

static uint32_t read_u32(const uint8_t *p)
{
    return ((uint32_t)read_u16(p) << 16) | read_u16(p + 2);
}

static uint32_t align32_u32(uint32_t v)
{
    return (v + 31u) & ~31u;
}

static uint32_t next_fx_rng(HcSaturnShieldFxLayer *layer)
{
    uint32_t x = layer->rng_state ? layer->rng_state : 0x243F6A88u;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    layer->rng_state = x;
    return x;
}

static bool valid_fx_dims(uint16_t width, uint16_t height, uint8_t format)
{
    if (width < 8u || width > 64u || (width & 7u) || height < 8u || height > 64u)
        return false;
    return format == HC_SHIELD_TEX_RGB555 || format == HC_SHIELD_TEX_CLUT4;
}

#ifndef HC_RENDER_PROBE_COMBINED
static bool valid_scope_dims(uint16_t width, uint16_t height, uint8_t format)
{
    if (!width || width > 320u || !height || height > 224u)
        return false;
    if (format == HC_SCOPE_MASK_HUD_RGBA)
        return true;
    if (format == HC_SCOPE_MASK_SPRITE_RGB555 || format == HC_SCOPE_MASK_SPRITE_CLUT4)
        return width >= 8u && height >= 8u && (width & 7u) == 0u;
    return false;
}
#endif

static size_t tex_payload_bytes(uint16_t width, uint16_t height, uint8_t format)
{
    if (format == HC_SHIELD_TEX_CLUT4)
        return HCSF_CLUT_BYTES + ((size_t)width * height / 2u);
    return (size_t)width * height * 2u;
}

static size_t tex_vram_bytes(uint16_t width, uint16_t height, uint8_t format)
{
    const size_t raw = tex_payload_bytes(width, height, format);
    return (raw + 31u) & ~(size_t)31u;
}

static uint16_t build_shield_pmod(uint8_t format, uint8_t blend_mode)
{
    uint16_t pmod = (format == HC_SHIELD_TEX_CLUT4 ? JO_VDP1_COLOR_MODE_16_LOOKUP : JO_VDP1_COLOR_MODE_RGB) |
                    JO_VDP1_END_CODE_DISABLE | JO_VDP1_WINDOW_IN;
    if (blend_mode == HC_SHIELD_BLEND_HALF)
        pmod |= JO_VDP1_COLOR_CALC_HALF_TRANSPARENT;
    else if (blend_mode == HC_SHIELD_BLEND_MESH)
        pmod |= JO_VDP1_MESH;
    return pmod;
}

static __attribute__((optimize("Os"))) HcStatus read_small(HcSaturnDiscFile *file, uint32_t offset,
                                                           uint32_t bytes, HcBuffer scratch, uint8_t *out)
{
    if (!scratch.data || scratch.capacity < HC_DISC_SECTOR_BYTES) return HC_CAPACITY;
    uint32_t copied = 0u;
    while (copied < bytes) {
        const uint32_t pos = offset + copied;
        const uint32_t rel = pos % HC_DISC_SECTOR_BYTES;
        uint32_t chunk = HC_DISC_SECTOR_BYTES - rel;
        if (chunk > bytes - copied) chunk = bytes - copied;
        HcStatus status = hc_saturn_disc_read(file, pos - rel, rel + chunk, &scratch);
        if (status != HC_OK) return status;
        memcpy(out + copied, (const uint8_t *)scratch.data + rel, chunk);
        copied += chunk;
    }
    return HC_OK;
}

static __attribute__((optimize("Os"))) HcStatus upload_sprite(const void *pixels, const jo_color *palette,
                                                              uint16_t width, uint16_t height,
                                                              uint8_t format, uint8_t blend,
                                                              HcSaturnShieldSprite *out)
{
    const size_t needed = tex_vram_bytes(width, height, format);
    if (jo_sprite_free_memory() < needed)
        return HC_CAPACITY;
    int id;
    if (format == HC_SHIELD_TEX_CLUT4) {
        id = jo_sprite_add_4bits_lut((const unsigned char *)pixels, width, height, palette);
    } else {
        const jo_img image = {.width = width, .height = height, .data = (jo_color *)(uintptr_t)pixels};
        id = jo_sprite_add(&image);
    }
    if (id < 0) return HC_CAPACITY;
    out->address = __jo_sprite_def[id].adr;
    out->lut = (format == HC_SHIELD_TEX_CLUT4) ? __jo_sprite_lut[id] : JO_VDP1_NO_PALETTE;
    out->size = (uint16_t)(((unsigned)width / 8u) << 8 | height);
    out->pmod = build_shield_pmod(format, blend);
    return HC_OK;
}

static __attribute__((optimize("Os"))) HcStatus read_disc_index(
    HcSaturnDiscFile *file, HcBuffer scratch, HcEdition edition,
    DiscShieldSlot slots[HC_SHIELD_FX_COUNT], bool present[HC_SHIELD_FX_COUNT],
    DiscShieldFrame frames[HC_SATURN_SHIELD_FX_MAX_FRAMES], unsigned *out_frames)
{
    if (!scratch.data || scratch.capacity < HC_DISC_SECTOR_BYTES) return HC_CAPACITY;
    if (file->bytes < HCSF_HEADER_BYTES) return HC_INTEGRITY;
    const uint32_t first_read = file->bytes < HC_DISC_SECTOR_BYTES ? file->bytes : HC_DISC_SECTOR_BYTES;
    HcStatus status = hc_saturn_disc_read(file, 0u, first_read, &scratch);
    if (status != HC_OK) return status;
    const uint8_t *hdr = (const uint8_t *)scratch.data;
    if (memcmp(hdr, "HCSF", 4) != 0 || read_u32(hdr + 12) != file->bytes)
        return HC_INTEGRITY;
    const uint32_t version = read_u32(hdr + 4);
    /* Fail-closed on legacy v1 bubble banks so rings/bubbles are never drawn. */
    if (version == 1u) return HC_MISSING_SOURCE;
    if (version != HCSF_VERSION_V2) return HC_INTEGRITY;

    const uint16_t slot_rows = read_u16(hdr + 8);
    const uint16_t frame_rows = read_u16(hdr + 10);
    if (!slot_rows || slot_rows > 2u * HC_SHIELD_FX_COUNT || !frame_rows ||
        frame_rows > 2u * HC_SATURN_SHIELD_FX_MAX_FRAMES)
        return HC_INTEGRITY;

    const uint32_t table_bytes = (uint32_t)(HCSF_HEADER_BYTES + (size_t)slot_rows * HCSF_SLOT_BYTES +
                                            (size_t)frame_rows * HCSF_FRAME_BYTES);
    const uint32_t index_bytes = align32_u32(table_bytes);
    if (index_bytes > file->bytes || scratch.capacity < index_bytes)
        return HC_CAPACITY;
    if (index_bytes > first_read) {
        status = hc_saturn_disc_read(file, 0u, index_bytes, &scratch);
        if (status != HC_OK) return status;
    }

    const uint8_t *base = (const uint8_t *)scratch.data;
    const uint8_t *slot_tab = base + HCSF_HEADER_BYTES;
    const uint8_t *frame_tab = slot_tab + (size_t)slot_rows * HCSF_SLOT_BYTES;

    memset(present, 0, sizeof(bool) * HC_SHIELD_FX_COUNT);
    uint32_t expected_offset = index_bytes;
    for (unsigned f = 0; f < frame_rows; ++f) {
        const uint8_t *r = frame_tab + (size_t)f * HCSF_FRAME_BYTES;
        const uint16_t w = read_u16(r + 0), h = read_u16(r + 2);
        const uint8_t fmt = r[4], blend = r[5];
        const uint32_t off = read_u32(r + 8), len = read_u32(r + 12);
        if (!valid_fx_dims(w, h, fmt) || blend > HC_SHIELD_BLEND_OPAQUE ||
            len != tex_payload_bytes(w, h, fmt) || off != expected_offset ||
            off > file->bytes || len > file->bytes - off)
            return HC_INTEGRITY;
        expected_offset += align32_u32(len);
    }
    if (expected_offset != file->bytes) return HC_INTEGRITY;

    unsigned packed = 0u;
    for (unsigned s = 0; s < slot_rows; ++s) {
        const uint8_t *r = slot_tab + (size_t)s * HCSF_SLOT_BYTES;
        const uint8_t row_ed = r[0], kind = r[1], frame_ticks = r[2], blend = r[3];
        const uint16_t first = read_u16(r + 4);
        const uint16_t count = read_u16(r + 6);
        const uint16_t scale_q8 = read_u16(r + 8);
        if (row_ed > HC_PC || kind >= HC_SHIELD_FX_COUNT || !frame_ticks || frame_ticks > 30u ||
            blend > HC_SHIELD_BLEND_OPAQUE || !count || count > 16u ||
            (uint32_t)first + count > frame_rows)
            return HC_INTEGRITY;
        if (row_ed != (uint8_t)edition) continue;
        if (present[kind] || packed + count > HC_SATURN_SHIELD_FX_MAX_FRAMES) return HC_INTEGRITY;
        present[kind] = true;
        slots[kind] = (DiscShieldSlot){
            .first_frame = (uint16_t)packed,
            .frame_count = count,
            .scale_q8 = scale_q8 ? scale_q8 : 80u,
            .kind = kind,
            .frame_ticks = frame_ticks,
            .blend_mode = blend
        };
        for (unsigned j = 0; j < count; ++j) {
            const uint8_t *fr = frame_tab + (size_t)(first + j) * HCSF_FRAME_BYTES;
            frames[packed++] = (DiscShieldFrame){
                .width = read_u16(fr + 0), .height = read_u16(fr + 2),
                .format = fr[4], .blend = fr[5],
                .offset = read_u32(fr + 8), .bytes = read_u32(fr + 12), .crc = read_u32(fr + 16)
            };
        }
    }
    if (!packed) return HC_MISSING_SOURCE;
    *out_frames = packed;
    return HC_OK;
}

__attribute__((optimize("Os"))) HcStatus hc_saturn_shield_fx_budget_disc(
    HcEdition edition, HcBuffer scratch, size_t *bytes, unsigned *sprites)
{
    if ((unsigned)edition > HC_PC || !bytes || !sprites) return HC_INVALID_ARGUMENT;
    HcSaturnDiscFile file = {0};
    DiscShieldSlot slots[HC_SHIELD_FX_COUNT];
    bool present[HC_SHIELD_FX_COUNT];
    DiscShieldFrame frames[HC_SATURN_SHIELD_FX_MAX_FRAMES];
    unsigned count = 0u;
    HcStatus status = hc_saturn_disc_open(&file, "SHIELDFX.HCS");
    if (status == HC_OK) status = read_disc_index(&file, scratch, edition, slots, present, frames, &count);
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    size_t total = 0u;
    for (unsigned i = 0; i < count; ++i)
        total += tex_vram_bytes(frames[i].width, frames[i].height, frames[i].format);
    *bytes = total;
    *sprites = count;
    return HC_OK;
}

#ifndef HC_RENDER_PROBE_COMBINED
__attribute__((optimize("Os"))) HcStatus hc_saturn_shield_fx_budget_bank(
    const HcSaturnShieldFxSourceBank *bank, size_t *bytes, unsigned *sprites)
{
    if (!bank || !bytes || !sprites) return HC_INVALID_ARGUMENT;
    size_t total_bytes = 0u;
    unsigned total_sprites = 0u;
    unsigned fx_frames = 0u;
    bool has_any = false;

    for (unsigned k = 0; k < HC_SHIELD_FX_COUNT; ++k) {
        const HcSaturnShieldSourceSlot *s = bank->effects[k];
        if (!s) continue;
        if (!s->frames || !s->frame_count || s->frame_count > 16u ||
            !s->frame_ticks || s->frame_ticks > 30u || s->blend_mode > HC_SHIELD_BLEND_OPAQUE)
            return HC_INVALID_ARGUMENT;
        if (fx_frames + s->frame_count > HC_SATURN_SHIELD_FX_MAX_FRAMES)
            return HC_CAPACITY;
        for (unsigned f = 0; f < s->frame_count; ++f) {
            const HcSaturnShieldSourceFrame *fr = &s->frames[f];
            if (!fr->pixels || !valid_fx_dims(fr->width, fr->height, fr->format))
                return HC_INVALID_ARGUMENT;
            if (fr->format == HC_SHIELD_TEX_CLUT4 && !fr->palette)
                return HC_INVALID_ARGUMENT;
            total_bytes += tex_vram_bytes(fr->width, fr->height, fr->format);
        }
        fx_frames += s->frame_count;
        total_sprites += s->frame_count;
        has_any = true;
    }

    unsigned scope_slots = 0u;
    for (unsigned layout = 0; layout < HC_VIEWS; ++layout) {
        for (unsigned w = 0; w < HC_WEAPONS; ++w) {
            const HcSaturnScopeSourceMask *m = bank->scopes[layout][w];
            if (!m || m->format == HC_SCOPE_MASK_NONE) continue;
            if (!m->pixels || !valid_scope_dims(m->width, m->height, m->format))
                return HC_INVALID_ARGUMENT;
            if (scope_slots >= HC_SATURN_SCOPE_SLOTS)
                return HC_CAPACITY;
            ++scope_slots;
            if (m->format == HC_SCOPE_MASK_SPRITE_CLUT4) {
                if (!m->palette || m->blend_mode > HC_SHIELD_BLEND_OPAQUE)
                    return HC_INVALID_ARGUMENT;
                total_bytes += tex_vram_bytes(m->width, m->height, HC_SHIELD_TEX_CLUT4);
                ++total_sprites;
            } else if (m->format == HC_SCOPE_MASK_SPRITE_RGB555) {
                if (m->blend_mode > HC_SHIELD_BLEND_OPAQUE)
                    return HC_INVALID_ARGUMENT;
                total_bytes += tex_vram_bytes(m->width, m->height, HC_SHIELD_TEX_RGB555);
                ++total_sprites;
            } else if (m->format == HC_SCOPE_MASK_HUD_RGBA) {
                if (m->blend_mode != HC_EFFECT_ALPHA && m->blend_mode != HC_EFFECT_ADD)
                    return HC_INVALID_ARGUMENT;
            }
            has_any = true;
        }
    }

    if (!has_any) return HC_MISSING_SOURCE;
    *bytes = total_bytes;
    *sprites = total_sprites;
    return HC_OK;
}
#endif

__attribute__((optimize("Os"))) HcStatus hc_saturn_shield_fx_open_disc(
    HcSaturnShieldFxLayer *out, HcEdition edition, HcBuffer scratch)
{
    if (!out || out->ready || (unsigned)edition > HC_PC || !scratch.data)
        return HC_INVALID_ARGUMENT;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;

    HcSaturnDiscFile file = {0};
    DiscShieldSlot slots[HC_SHIELD_FX_COUNT];
    bool present[HC_SHIELD_FX_COUNT];
    DiscShieldFrame frames[HC_SATURN_SHIELD_FX_MAX_FRAMES];
    unsigned count = 0u;
    const int first = jo_sprite_count();
    const unsigned free_before = jo_sprite_free_memory();
    HcSaturnShieldFxLayer layer = {0};

    HcStatus status = hc_saturn_disc_open(&file, "SHIELDFX.HCS");
    if (status == HC_OK) status = read_disc_index(&file, scratch, edition, slots, present, frames, &count);
    for (unsigned i = 0; status == HC_OK && i < count; ++i) {
        const DiscShieldFrame *fr = &frames[i];
        uint8_t frame_buf[HCSF_CLUT_BYTES + 64u * 64u / 2u];
        if (fr->bytes > sizeof(frame_buf)) {
            status = HC_CAPACITY;
            break;
        }
        status = read_small(&file, fr->offset, fr->bytes, scratch, frame_buf);
        if (status != HC_OK) break;
        if (hc_map_crc32(frame_buf, fr->bytes) != fr->crc) {
            status = HC_INTEGRITY;
            break;
        }
        if (fr->format == HC_SHIELD_TEX_CLUT4) {
            jo_color palette[16];
            for (unsigned c = 0; c < 16u; ++c)
                palette[c] = (jo_color)read_u16(frame_buf + c * 2u);
            status = upload_sprite(frame_buf + HCSF_CLUT_BYTES, palette, fr->width, fr->height,
                                   fr->format, fr->blend, &layer.frames[i]);
        } else {
            status = upload_sprite(frame_buf, NULL, fr->width, fr->height,
                                   fr->format, fr->blend, &layer.frames[i]);
        }
    }
    hc_saturn_disc_close(&file);
    if (status != HC_OK) {
        if (jo_sprite_count() != first) jo_sprite_free_from(first);
        return status;
    }

    for (unsigned k = 0; k < HC_SHIELD_FX_COUNT; ++k) {
        if (!present[k]) continue;
        layer.slots[k] = (HcSaturnShieldSlotState){
            .first_frame = slots[k].first_frame,
            .frame_count = slots[k].frame_count,
            .scale_q8 = slots[k].scale_q8,
            .frame_ticks = slots[k].frame_ticks,
            .ready = 1u
        };
    }
    layer.first_sprite = first;
    layer.end_sprite = jo_sprite_count();
    layer.vram_bytes = free_before - jo_sprite_free_memory();
    layer.frame_total = (uint16_t)count;
    layer.command_budget = HC_SATURN_SCENE_LIST_LIMIT;
    layer.camo_blend = HC_CAMO_BLEND_MESH;
    layer.rng_state = 0x243F6A88u;
    layer.ready = true;
    *out = layer;
    return HC_OK;
}

#ifndef HC_RENDER_PROBE_COMBINED
__attribute__((optimize("Os"))) HcStatus hc_saturn_shield_fx_open_bank(
    HcSaturnShieldFxLayer *out, const HcSaturnShieldFxSourceBank *bank)
{
    size_t vram_needed = 0u;
    unsigned sprite_needed = 0u;
    if (!out || out->ready) return HC_INVALID_ARGUMENT;
    HcStatus status = hc_saturn_shield_fx_budget_bank(bank, &vram_needed, &sprite_needed);
    if (status != HC_OK) return status;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK)
        return HC_NOT_READY;

    const int first = jo_sprite_count();
    const unsigned free_before = jo_sprite_free_memory();
    HcSaturnShieldFxLayer layer = {0};
    unsigned packed = 0u;

    for (unsigned k = 0; status == HC_OK && k < HC_SHIELD_FX_COUNT; ++k) {
        const HcSaturnShieldSourceSlot *s = bank->effects[k];
        if (!s) continue;
        const uint16_t slot_first = (uint16_t)packed;
        for (unsigned f = 0; status == HC_OK && f < s->frame_count; ++f) {
            const HcSaturnShieldSourceFrame *fr = &s->frames[f];
            status = upload_sprite(fr->pixels, fr->palette, fr->width, fr->height,
                                   fr->format, s->blend_mode, &layer.frames[packed++]);
        }
        if (status == HC_OK) {
            layer.slots[k] = (HcSaturnShieldSlotState){
                .first_frame = slot_first,
                .frame_count = s->frame_count,
                .scale_q8 = s->scale_q8 ? s->scale_q8 : 80u,
                .frame_ticks = s->frame_ticks,
                .ready = 1u
            };
        }
    }

    for (unsigned layout = 0; status == HC_OK && layout < HC_VIEWS; ++layout) {
        for (unsigned w = 0; status == HC_OK && w < HC_WEAPONS; ++w) {
            const HcSaturnScopeSourceMask *m = bank->scopes[layout][w];
            if (!m || m->format == HC_SCOPE_MASK_NONE) continue;
            HcSaturnScopeSlotState *dst = &layer.scopes[layer.scope_count];
            dst->offset_x = m->offset_x;
            dst->offset_y = m->offset_y;
            dst->layout = (uint8_t)layout;
            dst->weapon = (uint8_t)w;
            dst->format = m->format;
            dst->fullscreen = m->fullscreen ? 1u : 0u;
            if (m->format == HC_SCOPE_MASK_HUD_RGBA) {
                dst->data.hud_frame = (HcEffectFrame){
                    .rgba = (const uint8_t *)m->pixels,
                    .bytes = (size_t)m->width * m->height * 4u,
                    .width = m->width,
                    .height = m->height,
                    .blend = (HcEffectBlend)m->blend_mode
                };
                ++layer.scope_count;
            } else {
                const uint8_t tex_fmt = (m->format == HC_SCOPE_MASK_SPRITE_CLUT4)
                                        ? HC_SHIELD_TEX_CLUT4 : HC_SHIELD_TEX_RGB555;
                status = upload_sprite(m->pixels, m->palette, m->width, m->height,
                                       tex_fmt, m->blend_mode, &dst->data.sprite);
                if (status == HC_OK) ++layer.scope_count;
            }
        }
    }

    if (status != HC_OK) {
        if (jo_sprite_count() != first) jo_sprite_free_from(first);
        return status;
    }
    if (layer.scope_count) g_bank_scopes_loaded = 1u;
    layer.first_sprite = first;
    layer.end_sprite = jo_sprite_count();
    layer.vram_bytes = free_before - jo_sprite_free_memory();
    layer.frame_total = (uint16_t)packed;
    layer.command_budget = HC_SATURN_SCENE_LIST_LIMIT;
    layer.camo_blend = HC_CAMO_BLEND_MESH;
    layer.rng_state = 0x243F6A88u;
    layer.ready = true;
    *out = layer;
    return HC_OK;
}
#endif

__attribute__((optimize("Os"))) HcStatus hc_saturn_shield_fx_close(HcSaturnShieldFxLayer *layer)
{
    if (!layer || !layer->ready) return HC_OK;
    if (hc_saturn_scene_is_building() || hc_saturn_scene_status() != HC_OK ||
        jo_sprite_count() != layer->end_sprite)
        return HC_NOT_READY;
    if (layer->end_sprite != layer->first_sprite)
        jo_sprite_free_from(layer->first_sprite);
#ifndef HC_RENDER_PROBE_COMBINED
    g_bank_scopes_loaded = 0u;
#endif
    *layer = (HcSaturnShieldFxLayer){0};
    return HC_OK;
}

void hc_saturn_shield_fx_set_command_budget(HcSaturnShieldFxLayer *layer, uint32_t command_budget)
{
    if (layer && command_budget)
        layer->command_budget = command_budget;
}

void hc_saturn_shield_fx_set_camo_blend(HcSaturnShieldFxLayer *layer, HcSaturnCamoBlend blend)
{
    if (layer && (blend == HC_CAMO_BLEND_MESH || blend == HC_CAMO_BLEND_HALF))
        layer->camo_blend = (uint8_t)blend;
}

void hc_saturn_shield_fx_reset(HcSaturnShieldFxLayer *layer)
{
    if (layer) {
        memset(layer->actors, 0, sizeof(layer->actors));
        memset(layer->particles, 0, sizeof(layer->particles));
        layer->last_tick = 0u;
        layer->particle_cursor = 0u;
    }
}

static void spawn_particle(HcSaturnShieldFxLayer *layer, uint8_t kind,
                           HcCollisionPoint pos, HcCollisionPoint vel,
                           uint16_t diameter_q14, uint8_t lifetime, uint8_t gravity,
                           uint8_t owner_actor)
{
    if (!layer || !layer->ready || kind >= HC_SHIELD_FX_COUNT || !layer->slots[kind].ready)
        return;
    HcSaturnFxParticle *slot = NULL;
    for (unsigned i = 0u; i < HC_SATURN_FX_MAX_PARTICLES; ++i) {
        const unsigned idx = (layer->particle_cursor + i) % HC_SATURN_FX_MAX_PARTICLES;
        if (!layer->particles[idx].active) {
            slot = &layer->particles[idx];
            layer->particle_cursor = (uint8_t)((idx + 1u) % HC_SATURN_FX_MAX_PARTICLES);
            break;
        }
    }
    if (!slot) {
        slot = &layer->particles[layer->particle_cursor];
        layer->particle_cursor = (uint8_t)((layer->particle_cursor + 1u) % HC_SATURN_FX_MAX_PARTICLES);
    }
    const uint32_t r = next_fx_rng(layer);
    *slot = (HcSaturnFxParticle){
        .pos = pos,
        .vel = vel,
        .diameter_q14 = diameter_q14,
        .kind = kind,
        .age = 0u,
        .lifetime = lifetime,
        .frame_seed = (uint8_t)(r & 0xffu),
        .gravity = (uint8_t)((owner_actor << 4) | (gravity ? 1u : 0u)),
        .active = 1u
    };
}

static HcCollisionPoint clamp_spawn_pos(const HcMatch *match, HcCollisionPoint torso,
                                        HcCollisionPoint pos)
{
    if (!match || !match->config.collision || !match->config.collision_scratch)
        return pos;
    HcSweepHit hit = {0};
    if (hc_collision_sweep(match->config.collision, torso, pos,
                           (HcSweepBody){0, 0}, match->config.collision_scratch, &hit) == HC_OK &&
        hit.hit) {
        const int32_t half_frac = (int32_t)(hit.fraction >> 1);
        pos.x = torso.x + (int32_t)(((int64_t)(pos.x - torso.x) * half_frac) >> 16);
        pos.y = torso.y + (int32_t)(((int64_t)(pos.y - torso.y) * half_frac) >> 16);
        pos.z = torso.z + (int32_t)(((int64_t)(pos.z - torso.z) * half_frac) >> 16);
    }
    return pos;
}

static void emit_shield_hit_sparks(HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                   HcCollisionPoint center, int32_t body_height, uint8_t owner_actor)
{
    const int32_t edge_r = (body_height * 7) >> 5; /* ~0.22 * height silhouette edge */
    const uint32_t base_r = next_fx_rng(layer);
    for (unsigned i = 0u; i < 2u; ++i) {
        const unsigned dir = (unsigned)((base_r + i * 3u) & 7u);
        const int32_t dx = k_dir8_x[dir];
        const int32_t dy = k_dir8_y[dir];
        const int32_t z_off = ((int32_t)((base_r >> (i * 4u)) & 7u) - 3) * (body_height >> 4);
        const HcCollisionPoint raw_pos = {
            center.x + (int32_t)(((int64_t)dx * edge_r) >> 14),
            center.y + (int32_t)(((int64_t)dy * edge_r) >> 14),
            center.z + z_off
        };
        const HcCollisionPoint pos = clamp_spawn_pos(match, center, raw_pos);
        const HcCollisionPoint vel = {
            (int32_t)(((int64_t)dx * 2200) >> 14),
            (int32_t)(((int64_t)dy * 2200) >> 14),
            (int32_t)(((int)(base_r >> (8u + i * 4u)) & 7) - 3) * 240
        };
        spawn_particle(layer, HC_SHIELD_FX_SPARK, pos, vel, 2600u, (uint8_t)(9u + (i * 2u)), 0u, owner_actor);
    }
}

static void emit_shield_deplete_burst(HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                      HcCollisionPoint center, int32_t body_height, uint8_t owner_actor)
{
    const int32_t edge_r = (body_height * 8) >> 5;
    const uint32_t base_r = next_fx_rng(layer);
    for (unsigned i = 0u; i < 5u; ++i) {
        const unsigned dir = (unsigned)((base_r + i * 3u) & 7u);
        const int32_t dx = k_dir8_x[dir];
        const int32_t dy = k_dir8_y[dir];
        const int32_t z_off = ((int32_t)(i % 3u) - 1) * (body_height >> 3);
        const HcCollisionPoint raw_pos = {
            center.x + (int32_t)(((int64_t)dx * edge_r) >> 14),
            center.y + (int32_t)(((int64_t)dy * edge_r) >> 14),
            center.z + z_off
        };
        const HcCollisionPoint pos = clamp_spawn_pos(match, center, raw_pos);
        const int32_t spd = 2800 + (int32_t)((i & 1u) * 900);
        const HcCollisionPoint vel = {
            (int32_t)(((int64_t)dx * spd) >> 14),
            (int32_t)(((int64_t)dy * spd) >> 14),
            (int32_t)((int)(i % 3u) - 1) * 700 + 300
        };
        const uint8_t kind = (i < 2u && layer->slots[HC_SHIELD_FX_DEPLETE].ready)
                             ? HC_SHIELD_FX_DEPLETE : HC_SHIELD_FX_SPARK;
        const uint16_t diam = (kind == HC_SHIELD_FX_DEPLETE) ? 3800u : 2900u;
        spawn_particle(layer, kind, pos, vel, diam, (uint8_t)(13u + (i * 2u)), 0u, owner_actor);
    }
}

static void emit_flesh_blood_spray(HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                   HcCollisionPoint center, int32_t body_height, uint8_t owner_actor)
{
    const int32_t edge_r = (body_height * 3) >> 5;
    const uint32_t base_r = next_fx_rng(layer);
    for (unsigned i = 0u; i < 4u; ++i) {
        const unsigned dir = (unsigned)((base_r + i * 2u + (i >> 1)) & 7u);
        const int32_t dx = k_dir8_x[dir];
        const int32_t dy = k_dir8_y[dir];
        const int32_t z_off = ((int32_t)((base_r >> (i * 3u)) & 3u) - 1) * (body_height >> 5);
        const HcCollisionPoint raw_pos = {
            center.x + (int32_t)(((int64_t)dx * edge_r) >> 14),
            center.y + (int32_t)(((int64_t)dy * edge_r) >> 14),
            center.z + z_off
        };
        const HcCollisionPoint pos = clamp_spawn_pos(match, center, raw_pos);
        const int32_t spd = 900 + (int32_t)((i * 350u) & 1023u);
        const HcCollisionPoint vel = {
            (int32_t)(((int64_t)dx * spd) >> 14),
            (int32_t)(((int64_t)dy * spd) >> 14),
            550 + (int32_t)((i * 250u) & 767u)
        };
        spawn_particle(layer, HC_SHIELD_FX_BLOOD, pos, vel, (uint16_t)(420u + (i & 1u) * 180u),
                       (uint8_t)(7u + (i & 3u)), 1u, owner_actor);
    }
}

void hc_saturn_shield_fx_record_damage(HcSaturnShieldFxLayer *layer, uint8_t target,
                                       uint8_t damage_flags, uint32_t tick,
                                       HcCollisionPoint position)
{
    if (!layer || target >= HC_ACTORS) return;
    HcSaturnActorShieldState *st = &layer->actors[target];
    const int32_t default_height = (int32_t)(65536 * 7 / 10);
    const HcCollisionPoint torso = {position.x, position.y, position.z + ((default_height * 9) >> 4)};
    const bool is_flesh = (damage_flags & HC_MATCH_FLESH_HIT) != 0u;
    if (damage_flags & HC_MATCH_SHIELD_HIT) {
        st->hit_tick = tick;
        st->hit_active = 1u;
        emit_shield_hit_sparks(layer, NULL, torso, default_height, target);
    }
    if (damage_flags & HC_MATCH_SHIELD_DEPLETED) {
        st->deplete_tick = tick;
        st->deplete_active = 1u;
        st->prev_shields_zero = 1u;
        st->recharge_ticks = 0u;
        emit_shield_deplete_burst(layer, NULL, torso, default_height, target);
    }
    if (is_flesh) {
        st->flesh_hit_tick = tick;
        st->flesh_hit_active = 1u;
        emit_flesh_blood_spray(layer, NULL, torso, default_height, target);
    }
}

void hc_saturn_shield_fx_observe(HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                 const HcMatchEvents *events)
{
    if (!layer || !match) return;
    const bool tick_advanced = match->tick != layer->last_tick;
    layer->last_tick = match->tick;
    const int32_t body_height = match->config.rules ? match->config.rules->biped.height[0]
                                                    : (int32_t)(65536 * 7 / 10);
    uint8_t flesh_emitted_mask = 0u;

    /* Advance existing world particles on each simulation tick. */
    if (tick_advanced) {
        const bool can_collide = match->config.collision != NULL &&
                                 match->config.collision_scratch != NULL;
        for (unsigned i = 0u; i < HC_SATURN_FX_MAX_PARTICLES; ++i) {
            HcSaturnFxParticle *pt = &layer->particles[i];
            if (!pt->active) continue;
            ++pt->age;
            if (pt->age >= pt->lifetime) {
                pt->active = 0u;
                continue;
            }
            const HcCollisionPoint old_pos = pt->pos;
            const HcCollisionPoint new_pos = {
                old_pos.x + pt->vel.x,
                old_pos.y + pt->vel.y,
                old_pos.z + pt->vel.z
            };
            if (can_collide && (pt->age & 1u) == 0u) {
                HcSweepHit hit = {0};
                if (hc_collision_sweep(match->config.collision, old_pos, new_pos,
                                       (HcSweepBody){0, 0}, match->config.collision_scratch, &hit) == HC_OK &&
                    hit.hit) {
                    pt->active = 0u;
                    continue;
                }
            }
            pt->pos = new_pos;
            if (pt->gravity & 1u) {
                pt->vel.z -= 420;
                pt->vel.x -= pt->vel.x >> 4;
                pt->vel.y -= pt->vel.y >> 4;
            } else {
                pt->vel.x -= pt->vel.x >> 4;
                pt->vel.y -= pt->vel.y >> 4;
                pt->vel.z -= pt->vel.z >> 4;
            }
        }
    }

    if (events && events->items) {
        for (size_t i = 0; i < events->count; ++i) {
            const HcMatchEvent *ev = &events->items[i];
            if (ev->kind == HC_MATCH_DAMAGED && ev->target < HC_ACTORS) {
                const HcMatchActor *victim = &match->actors[ev->target];
                const HcCollisionPoint base_pos = victim->alive ? victim->position : ev->position;
                const HcCollisionPoint torso = {
                    base_pos.x, base_pos.y, base_pos.z + ((body_height * 9) >> 4)
                };
                HcSaturnActorShieldState *st = &layer->actors[ev->target];
                bool is_flesh = (ev->damage_flags & HC_MATCH_FLESH_HIT) != 0u;
                if (!is_flesh && victim->shields <= 0 &&
                    !(ev->damage_flags & (HC_MATCH_SHIELD_HIT | HC_MATCH_SHIELD_DEPLETED))) {
                    is_flesh = true;
                }
                if (ev->damage_flags & HC_MATCH_SHIELD_DEPLETED) {
                    st->deplete_tick = match->tick;
                    st->deplete_active = 1u;
                    st->prev_shields_zero = 1u;
                    st->recharge_ticks = 0u;
                    emit_shield_deplete_burst(layer, match, torso, body_height, ev->target);
                } else if (ev->damage_flags & HC_MATCH_SHIELD_HIT) {
                    st->hit_tick = match->tick;
                    st->hit_active = 1u;
                    emit_shield_hit_sparks(layer, match, torso, body_height, ev->target);
                }
                if (is_flesh) {
                    st->flesh_hit_tick = match->tick;
                    st->flesh_hit_active = 1u;
                    flesh_emitted_mask |= (uint8_t)(1u << ev->target);
                    emit_flesh_blood_spray(layer, match, torso, body_height, ev->target);
                }
            } else if (ev->kind == HC_MATCH_SPAWNED && ev->actor < HC_ACTORS) {
                HcSaturnActorShieldState *st = &layer->actors[ev->actor];
                st->hit_active = 0u;
                st->deplete_active = 0u;
                st->flesh_hit_active = 0u;
                st->recharge_ticks = 0u;
                st->prev_shields_zero = 0u;
                st->prev_vitality = match->actors[ev->actor].vitality;
                st->prev_alive = match->actors[ev->actor].alive;
            }
        }
    }

    for (unsigned a = 0; a < HC_ACTORS; ++a) {
        HcSaturnActorShieldState *st = &layer->actors[a];
        const HcMatchActor *act = &match->actors[a];
        if (st->hit_active && match->tick - st->hit_tick >= HC_SATURN_SHIELD_HIT_TICKS)
            st->hit_active = 0u;
        if (st->deplete_active && match->tick - st->deplete_tick >= HC_SATURN_SHIELD_DEPLETE_TICKS)
            st->deplete_active = 0u;
        if (st->flesh_hit_active && match->tick - st->flesh_hit_tick >= HC_SATURN_FLESH_HIT_TICKS)
            st->flesh_hit_active = 0u;

        /* Fallback flesh-hit detection if vitality dropped while unshielded without an event flag. */
        if (tick_advanced && st->prev_alive && act->shields <= 0 &&
            act->vitality < st->prev_vitality && !(flesh_emitted_mask & (1u << a))) {
            const HcCollisionPoint torso = {
                act->position.x, act->position.y, act->position.z + ((body_height * 9) >> 4)
            };
            st->flesh_hit_tick = match->tick;
            st->flesh_hit_active = 1u;
            emit_flesh_blood_spray(layer, match, torso, body_height, (uint8_t)a);
        }

        if (act->alive) {
            const uint8_t is_zero = act->shields <= 0 ? 1u : 0u;
            if (st->prev_shields_zero && !is_zero) {
                st->recharge_ticks = HC_SATURN_SHIELD_RECHARGE_TICKS;
            } else if (tick_advanced && st->recharge_ticks) {
                --st->recharge_ticks;
            }
            st->prev_shields_zero = is_zero;
        } else {
            st->recharge_ticks = 0u;
            st->prev_shields_zero = 0u;
        }
        st->prev_vitality = act->vitality;
        st->prev_alive = act->alive;
    }
}

void hc_saturn_shield_fx_get_visual(const HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                    uint8_t actor, HcSaturnActorVisualFx *out)
{
    if (!out) return;
    *out = (HcSaturnActorVisualFx){0};
    if (!match || actor >= HC_ACTORS) return;
    const HcMatchActor *a = &match->actors[actor];
    uint8_t flags = 0u;
    if (a->alive) {
        const int32_t base_shields = match->config.rules ? match->config.rules->biped.shields : 0;
        if (a->overshield_ticks > 0u || (base_shields > 0 && a->shields > base_shields))
            flags |= HC_ACTOR_FX_OVERSHIELD;
        if (a->camo_ticks > 0u)
            flags |= HC_ACTOR_FX_CAMO;
    }
    if (layer) {
        const HcSaturnActorShieldState *st = &layer->actors[actor];
        if (st->hit_active && match->tick - st->hit_tick < HC_SATURN_SHIELD_HIT_TICKS) {
            flags |= HC_ACTOR_FX_SHIELD_HIT;
            out->hit_ticks = (uint8_t)(HC_SATURN_SHIELD_HIT_TICKS - (match->tick - st->hit_tick));
        }
        if (st->deplete_active && match->tick - st->deplete_tick < HC_SATURN_SHIELD_DEPLETE_TICKS) {
            flags |= HC_ACTOR_FX_SHIELD_DEPLETED;
            out->deplete_ticks = (uint8_t)(HC_SATURN_SHIELD_DEPLETE_TICKS - (match->tick - st->deplete_tick));
        }
        if (a->alive && st->recharge_ticks > 0u) {
            flags |= HC_ACTOR_FX_SHIELD_RECHARGE;
            const unsigned elapsed = HC_SATURN_SHIELD_RECHARGE_TICKS - st->recharge_ticks + 1u;
            unsigned q8 = (elapsed * 255u) / HC_SATURN_SHIELD_RECHARGE_TICKS;
            if (q8 > 255u) q8 = 255u;
            out->recharge_q8 = (uint8_t)q8;
        }
        if (st->flesh_hit_active && match->tick - st->flesh_hit_tick < HC_SATURN_FLESH_HIT_TICKS) {
            flags |= HC_ACTOR_FX_FLESH_HIT;
            out->flesh_hit_ticks = (uint8_t)(HC_SATURN_FLESH_HIT_TICKS - (match->tick - st->flesh_hit_tick));
        }
    }
    out->flags = flags;
}

uint8_t hc_saturn_shield_fx_actor_flags(const HcSaturnShieldFxLayer *layer,
                                        const HcMatch *match, uint8_t actor)
{
    HcSaturnActorVisualFx fx;
    hc_saturn_shield_fx_get_visual(layer, match, actor, &fx);
    return fx.flags;
}

uint16_t hc_saturn_shield_fx_actor_pmod(uint8_t actor_fx_flags, uint8_t camo_blend,
                                        uint16_t base_pmod)
{
    if (!(actor_fx_flags & HC_ACTOR_FX_CAMO))
        return base_pmod;
    if (actor_fx_flags & (HC_ACTOR_FX_SHIELD_HIT | HC_ACTOR_FX_SHIELD_DEPLETED))
        return base_pmod;
    if (camo_blend == HC_CAMO_BLEND_HALF)
        return (uint16_t)(base_pmod | JO_VDP1_COLOR_CALC_HALF_TRANSPARENT);
    return (uint16_t)(base_pmod | JO_VDP1_MESH);
}

HcStatus hc_saturn_shield_fx_stage_actor(const HcSaturnShieldFxLayer *layer, uint8_t actor_fx_flags,
                                         HcCollisionPoint position, int32_t body_height,
                                         uint32_t tick, uint32_t hit_age, uint32_t deplete_age,
                                         uint8_t view, unsigned *staged_count)
{
    /* Bubble/ring billboards around 3P Spartans are permanently removed.
       3P shields render authentically via Fresnel edge CLUT swaps in actor_layer.c
       plus radiating spark/depletion/blood particles in hc_saturn_shield_fx_stage_world. */
    (void)layer;
    (void)actor_fx_flags;
    (void)position;
    (void)body_height;
    (void)tick;
    (void)hit_age;
    (void)deplete_age;
    (void)view;
    if (staged_count) *staged_count = 0u;
    return HC_OK;
}

HcStatus hc_saturn_shield_fx_stage_first_person(const HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                                uint8_t viewer, unsigned *staged_count)
{
    /* 1P side-ring visor arcs are permanently removed (not part of authentic Halo CE). */
    (void)layer;
    (void)match;
    (void)viewer;
    if (staged_count) *staged_count = 0u;
    return HC_OK;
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

HcStatus hc_saturn_shield_fx_stage_world(const HcSaturnShieldFxLayer *layer, const HcMatch *match,
                                         uint8_t viewer, unsigned *staged_count)
{
    if (staged_count) *staged_count = 0u;
    if (!layer || !layer->ready) return HC_OK;
    if (!match || viewer >= match->config.roster.humans || viewer >= HC_VIEWS ||
        __jo_vdp1_current_window != (int)viewer)
        return HC_INVALID_ARGUMENT;

    const jo_vdp1_window *window = &__jo_vdp1_windows[viewer];
    const int wl = window->left - window->origin_x;
    const int wr = window->right - window->origin_x;
    const int wt = window->top - window->origin_y;
    const int wb = window->bottom - window->origin_y;

    jo_fixed native[12];
    int32_t matrix[12];
    jo_3d_get_matrix(native);
    for (unsigned i = 0; i < 12; ++i) matrix[i] = native[i];

    const bool can_los = match->config.collision != NULL &&
                         match->config.collision_scratch != NULL;
    bool have_eye = false;
    bool eye_valid = false;
    HcCollisionPoint eye_pt = {0};
    int8_t owner_los[HC_ACTORS] = {0};
    HcCollisionPoint owner_los_pos[HC_ACTORS];

    unsigned emitted = 0u;
    for (unsigned i = 0u; i < HC_SATURN_FX_MAX_PARTICLES; ++i) {
        const HcSaturnFxParticle *pt = &layer->particles[i];
        if (!pt->active || pt->kind >= HC_SHIELD_FX_COUNT) continue;
        const uint8_t owner = (uint8_t)(pt->gravity >> 4);
        if (owner == viewer) continue;
        const HcSaturnShieldSlotState *slot = &layer->slots[pt->kind];
        if (!slot->ready || !slot->frame_count) continue;
        if (hc_saturn_scene_command_mark() + SHIELD_HEADROOM_COMMANDS >= layer->command_budget)
            break;

        const uint32_t remain = pt->lifetime > pt->age ? (uint32_t)(pt->lifetime - pt->age) : 1u;
        const int32_t diam = (int32_t)((((uint32_t)pt->diameter_q14 << 2) * (remain + 3u)) /
                                       (uint32_t)(pt->lifetime + 3u));
        if (diam <= 256) continue;

        const HcBillboardExtent extent = {diam, diam, diam >> 1, diam >> 1};
        HcEffectRect rect;
        uint16_t depth;
        HcStatus status = hc_grenade_billboard(matrix, __jo_vdp1_projection_distance, __jo_vdp1_near_z,
                                               window->center_x, window->center_y,
                                               pt->pos, extent, &rect, &depth);
        if (status == HC_NOT_READY) continue;
        if (status != HC_OK) return status;

        int w = (int)rect.width;
        int h = (int)rect.height;
        int rx = (int)rect.x;
        int ry = (int)rect.y;
        if (pt->kind == HC_SHIELD_FX_BLOOD) {
            const int cx = rx + (w >> 1);
            const int cy = ry + (h >> 1);
            if (w < 2) w = 2;
            else if (w > 5) w = 5;
            if (h < 2) h = 2;
            else if (h > 5) h = 5;
            rx = cx - (w >> 1);
            ry = cy - (h >> 1);
        }

        const int x0 = rx - window->origin_x;
        const int y0 = ry - window->origin_y;
        const int x1 = rx + w - 1 - window->origin_x;
        const int y1 = ry + h - 1 - window->origin_y;
        if (x1 < wl || x0 > wr || y1 < wt || y0 > wb) continue;
        if (x0 < -1024 || x1 > 1023 || y0 < -1024 || y1 > 1023) continue;

        if (can_los) {
            bool reuse_los = false;
            if (owner < HC_ACTORS && owner_los[owner] != 0) {
                const int32_t dx = pt->pos.x - owner_los_pos[owner].x;
                const int32_t dy = pt->pos.y - owner_los_pos[owner].y;
                const int32_t dz = pt->pos.z - owner_los_pos[owner].z;
                if (dx >= -32768 && dx <= 32768 && dy >= -32768 && dy <= 32768 &&
                    dz >= -32768 && dz <= 32768)
                    reuse_los = true;
            }
            if (reuse_los) {
                if (owner_los[owner] < 0) continue;
            } else {
                if (!have_eye) {
                    have_eye = true;
                    eye_valid = viewer_camera_eye(match, viewer, &eye_pt);
                }
                if (eye_valid) {
                    HcSweepHit hit = {0};
                    const bool occluded =
                        hc_collision_sweep(match->config.collision, eye_pt, pt->pos,
                                           (HcSweepBody){0, 0}, match->config.collision_scratch, &hit) == HC_OK &&
                        hit.hit;
                    if (owner < HC_ACTORS) {
                        owner_los[owner] = occluded ? -1 : 1;
                        owner_los_pos[owner] = pt->pos;
                    }
                    if (occluded) continue;
                }
            }
        }

        const unsigned step = slot->frame_ticks ? (pt->age / slot->frame_ticks) : pt->age;
        const unsigned rel_frame = (step + pt->frame_seed) % slot->frame_count;
        const HcSaturnShieldSprite *spr = &layer->frames[slot->first_frame + rel_frame];
        const jo_vdp1_command command = {
            .ctrl = (unsigned short)(JO_VDP1_CMD_SCALED_SPRITE | ((pt->frame_seed & 1u) ? JO_VDP1_H_FLIP : 0u)),
            .pmod = spr->pmod,
            .colr = spr->lut,
            .srca = spr->address,
            .size = spr->size,
            .xa = (short)x0, .ya = (short)y0,
            .xc = (short)x1, .yc = (short)y1
        };
        const int key = (int)depth + __jo_vdp1_depth_bias;
        status = hc_saturn_scene_append(&command,
            key < 0 ? 0u : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key);
        if (status != HC_OK) return status;
        ++emitted;
    }

    if (staged_count) *staged_count = emitted;
    return HC_OK;
}

/* ============================================================================
   Sniper 2x/10x & Pistol 2x Zoom Projection Helper & Scope Mask Overlay
   ============================================================================ */

uint16_t hc_saturn_zoom_factor_for_weapon(const HcMatchWeaponRules *rules, uint8_t zoom_level)
{
    if (!rules || !zoom_level || !rules->zoom_levels || rules->zoom_min_q8 <= HC_SATURN_ZOOM_1X_Q8)
        return HC_SATURN_ZOOM_1X_Q8;
    if (zoom_level == 1u || rules->zoom_levels == 1u || rules->zoom_max_q8 <= rules->zoom_min_q8)
        return rules->zoom_min_q8;
    if (zoom_level >= rules->zoom_levels)
        return rules->zoom_max_q8;
    const uint32_t span = (uint32_t)rules->zoom_max_q8 - rules->zoom_min_q8;
    const uint32_t steps = (uint32_t)rules->zoom_levels - 1u;
    return (uint16_t)(rules->zoom_min_q8 + (span * (zoom_level - 1u)) / steps);
}

HcStatus hc_saturn_zoom_compute(uint16_t base_fov_deg, uint16_t base_display_level,
                                uint16_t zoom_factor_q8, HcSaturnZoomState *out)
{
    if (!out || base_fov_deg < 20u || base_fov_deg > 120u)
        return HC_INVALID_ARGUMENT;

    uint16_t zoom = zoom_factor_q8 < HC_SATURN_ZOOM_1X_Q8 ? HC_SATURN_ZOOM_1X_Q8 : zoom_factor_q8;
    if (zoom > HC_SATURN_ZOOM_MAX_Q8) zoom = HC_SATURN_ZOOM_MAX_Q8;

    const uint32_t base_angle = ((uint32_t)base_fov_deg * 65536u + 180u) / 360u;
    uint32_t zoomed_angle = (base_angle * HC_SATURN_ZOOM_1X_Q8 + (zoom >> 1)) / zoom;
    if (zoomed_angle < 512u) zoomed_angle = 512u; /* Floor ~2.8 deg so sin(half) stays strictly safe */

    const jo_angle half = (jo_angle)(zoomed_angle >> 1);
    jo_fixed s = jo_sin_angle(half);
    const jo_fixed c = jo_cos_angle(half);
    if (s <= 0) s = 1;
    const jo_fixed pd = jo_fixed_div(JO_TV_WIDTH_2 * c, s);

    /* Scale near-clip shift with zoom so near_z remains ~0.06..0.08 Halo units at 2x and 10x
       while keeping pd / near_z <= 2048 (far below SH-2 fixed divider overflow). */
    uint16_t level = base_display_level ? base_display_level : 1u;
    uint16_t z = zoom;
    while (z >= 512u && level < HC_SATURN_ZOOM_MAX_DISPLAY_LEVEL) {
        ++level;
        z >>= 1;
    }
    if (level > HC_SATURN_ZOOM_MAX_DISPLAY_LEVEL)
        level = HC_SATURN_ZOOM_MAX_DISPLAY_LEVEL;

    out->projection_distance = pd;
    out->display_level = level;
    out->near_z = pd >> level;
    out->fov_angle = (jo_angle)zoomed_angle;
    out->zoom_factor_q8 = zoom;
    out->active = zoom > HC_SATURN_ZOOM_1X_Q8 ? 1u : 0u;
    return HC_OK;
}

void hc_saturn_zoom_apply(const HcSaturnZoomState *state)
{
    if (!state || state->projection_distance <= 0) return;
    __jo_vdp1_projection_distance = state->projection_distance;
    __jo_vdp1_display_level = state->display_level ? state->display_level : 1u;
    __jo_vdp1_update_near_clip();
}

void hc_saturn_zoom_restore(uint16_t base_fov_deg, uint16_t base_display_level)
{
    HcSaturnZoomState state;
    if (hc_saturn_zoom_compute(base_fov_deg, base_display_level, HC_SATURN_ZOOM_1X_Q8, &state) == HC_OK)
        hc_saturn_zoom_apply(&state);
}

#ifndef HC_RENDER_PROBE_COMBINED
static __attribute__((optimize("Os"))) HcStatus paint_scope_hud(void *context, const jo_vdp1_window *window)
{
    const HcSaturnScopeSlotState *slot = (const HcSaturnScopeSlotState *)context;
    const HcEffectRect clip = {
        window->left, window->top,
        (uint16_t)(window->right - window->left + 1),
        (uint16_t)(window->bottom - window->top + 1)
    };
    const HcEffectRect dest = {
        (int16_t)(window->center_x + slot->offset_x),
        (int16_t)(window->center_y + slot->offset_y),
        slot->data.hud_frame.width,
        slot->data.hud_frame.height
    };
    HcEffectBlendStats stats;
    return hc_effect_blit_hud((volatile uint16_t *)JO_VDP1_FB, 512u, 256u, clip, dest,
                              &slot->data.hud_frame, &stats);
}
#endif

__attribute__((optimize("Os"))) HcStatus hc_saturn_scope_overlay_stage(
    HcSaturnShieldFxLayer *layer, HcWeaponId weapon,
    uint8_t zoom_level, uint16_t zoom_factor_q8,
    uint8_t view, uint8_t active_views,
    unsigned *staged_count)
{
    if (staged_count) *staged_count = 0u;
    if (!zoom_level || zoom_factor_q8 <= HC_SATURN_ZOOM_1X_Q8) return HC_OK;
#ifdef HC_RENDER_PROBE_COMBINED
    (void)layer;
#ifdef HC_RENDER_PROBE_RETICLES
    return hc_saturn_reticle_scope_stage(weapon, zoom_level, zoom_factor_q8,
                                         view, active_views, staged_count);
#else
    (void)weapon; (void)view; (void)active_views;
    return HC_OK;
#endif
#else
    /* Fail-closed: never fabricate synthetic scope masks when no source mask is loaded. */
    if (!g_bank_scopes_loaded || !layer || !layer->ready || !layer->scope_count) {
#ifdef HC_RENDER_PROBE_RETICLES
        return hc_saturn_reticle_scope_stage(weapon, zoom_level, zoom_factor_q8,
                                             view, active_views, staged_count);
#else
        return HC_OK;
#endif
    }
    if ((unsigned)weapon >= HC_WEAPONS || view >= HC_VIEWS || !active_views || active_views > HC_VIEWS ||
        __jo_vdp1_current_window != (int)view)
        return HC_INVALID_ARGUMENT;

    const unsigned layout = active_views - 1u;
    HcSaturnScopeSlotState *slot = NULL;
    for (unsigned i = 0; i < layer->scope_count && i < HC_SATURN_SCOPE_SLOTS; ++i) {
        if (layer->scopes[i].layout == layout && layer->scopes[i].weapon == (uint8_t)weapon) {
            slot = &layer->scopes[i];
            break;
        }
    }
    if (!slot) {
#ifdef HC_RENDER_PROBE_RETICLES
        return hc_saturn_reticle_scope_stage(weapon, zoom_level, zoom_factor_q8,
                                             view, active_views, staged_count);
#else
        return HC_OK;
#endif
    }

    if (slot->format == HC_SCOPE_MASK_HUD_RGBA) {
        if (!slot->data.hud_frame.rgba) return HC_OK;
        HcStatus status = hc_saturn_scene_paint(paint_scope_hud, slot, 0u);
        if (status == HC_OK && staged_count) *staged_count = 1u;
        return status;
    }

    if (hc_saturn_scene_command_mark() + 1u >= layer->command_budget)
        return HC_OK;

    const jo_vdp1_window *window = &__jo_vdp1_windows[view];
    int x0, y0, x1, y1;
    if (slot->fullscreen) {
        x0 = window->left - window->origin_x;
        y0 = window->top - window->origin_y;
        x1 = window->right - window->origin_x;
        y1 = window->bottom - window->origin_y;
    } else {
        const int sw = (int)((slot->data.sprite.size >> 8) * 8u);
        const int sh = (int)(slot->data.sprite.size & 0xffu);
        x0 = (window->center_x - window->origin_x) + slot->offset_x - sw / 2;
        y0 = (window->center_y - window->origin_y) + slot->offset_y - sh / 2;
        x1 = x0 + sw - 1;
        y1 = y0 + sh - 1;
    }
    if (x0 < -1024 || x1 > 1023 || y0 < -1024 || y1 > 1023 || x0 > x1 || y0 > y1)
        return HC_OK;

    const jo_vdp1_command command = {
        .ctrl = JO_VDP1_CMD_SCALED_SPRITE,
        .pmod = slot->data.sprite.pmod,
        .colr = slot->data.sprite.lut,
        .srca = slot->data.sprite.address,
        .size = slot->data.sprite.size,
        .xa = (short)x0, .ya = (short)y0,
        .xc = (short)x1, .yc = (short)y1
    };
    HcStatus status = hc_saturn_scene_append(&command, 0u);
    if (status == HC_OK && staged_count) *staged_count = 1u;
    return status;
#endif
}
