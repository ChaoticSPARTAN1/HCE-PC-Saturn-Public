#include <jo/jo.h>
#include <stdint.h>
#include <string.h>

#include "hc/input.h"
#include "input_action_bridge.h"
#include "pad_capture.h"
#include "scene_transaction.h"
#include "render_profile.h"
#include "source_camera_guard.h"
#ifndef HC_RENDER_PROBE_COMBINED
#include "world_clut_assets.h"
#include "navigation_geometry.h"
#else
enum { WORLD_FOV_DEGREES = 70 };
#endif
#ifdef HC_RENDER_PROBE_EFFECTS_LIVE
#include "hc/grenade_vfx.h"
#include "gameplay_rules.h"
#include "runtime_map.h"
#endif
#ifdef HC_RENDER_PROBE_INTERACTIVE
#include "match_driver.h"
#ifdef HC_RENDER_PROBE_COMBINED
#include "menu_frontend.h"
#endif
#ifdef HC_RENDER_PROBE_VENT_SPANS
#include "plasma_vent_layer.h"
volatile uint32_t hc_vent_paint[4][1+3*HC_VIEWS];
#endif
#ifdef HC_RENDER_PROBE_TRACER_VISUAL
#include "tracer_layer.h"
#endif
#ifdef HC_RENDER_PROBE_ACTORS
#include "actor_layer.h"
#endif
#ifdef HC_RENDER_PROBE_CTF_FLAGS
#include "ctf_flag_layer.h"
#endif
#ifdef HC_RENDER_PROBE_VIEWMODELS
#include "viewmodel_layer.h"
#ifdef HC_RENDER_VIEWMODEL_RESERVE
#include "viewmodel_reserve.h"
#endif
#ifdef HC_RENDER_PROBE_MUZZLE
#include "muzzle_layer.h"
#endif
#ifdef HC_RENDER_PROBE_WEAPON_IMPACTS
#include "weapon_impact_layer.h"
#endif
#ifdef HC_RENDER_PROBE_PLASMA_METER
#include "plasma_meter_layer.h"
#endif
#endif
#ifdef HC_RENDER_PROBE_RETICLES
#include "reticle_layer.h"
#endif
#ifdef HC_RENDER_PROBE_AMMO
#include "ammo_hud.h"
#endif
#ifdef HC_RENDER_PROBE_RIFLE_DISPLAY
#include "rifle_display.h"
#endif
#ifdef HC_RENDER_PROBE_PLAYER_HUD
#include "player_hud.h"
#endif
#endif
#ifdef HC_RENDER_PROBE_EFFECTS
#include "hc/effect_blend.h"
#include "effect_probe_inputs.h"
#endif
#ifdef HC_RENDER_PROBE_STREAM
#include "disc_io.h"
#include "render_patch_cache.h"
#include "render_stream_inputs.h"
#endif

#ifndef HC_RENDER_PROBE_VIEWS
#define HC_RENDER_PROBE_VIEWS 1
#endif
#ifdef HC_RENDER_PROBE_COMBINED
static unsigned active_views = HC_RENDER_PROBE_VIEWS;
#else
enum { active_views = HC_RENDER_PROBE_VIEWS };
#endif
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
enum { PROBE_COMMAND_CAPACITY = 6144 };
#elif defined(HC_RENDER_PROBE_MAP)
enum { PROBE_COMMAND_CAPACITY = 4096 };
#else
enum { PROBE_COMMAND_CAPACITY = 8192 };
#endif

#ifndef HC_RENDER_PROBE_MAP
static jo_3d_polygon_attribute attributes[WORLD_TRIANGLES];
static jo_3d_mesh meshes[WORLD_MATERIALS];
#endif
#ifndef HC_RENDER_PROBE_INTERACTIVE
static HcDiagnosticInput input;
static HcDiagnosticInputFrame input_frame;
#endif
#ifndef HC_RENDER_PROBE_COMBINED
static uint16_t yaw = NAV_INITIAL_YAW;
#else
static const uint16_t yaw;
#endif
static uint32_t turn_observations;
volatile uint32_t hc_render_benchmark[16];
#ifdef HC_RENDER_PROBE_EFFECTS
volatile uint32_t hc_effect_probe[1 + HC_VIEWS * 3];
#ifndef HC_RENDER_PROBE_EFFECTS_LIVE
static unsigned int effect_views[HC_VIEWS] = {0, 1};
#else
#ifndef HC_RENDER_PROBE_EFFECTS_LIVE_CONTROL
typedef struct { HcEffectRect rect; const HcEffectFrame *frame; unsigned int type, view; } LivePaint;
#ifdef HC_RENDER_PROBE_INTERACTIVE
enum { MATCH_FLASH_LIMIT = 2, MATCH_LAYERS = 2 * MATCH_FLASH_LIMIT };
static LivePaint live_paints[HC_VIEWS][MATCH_LAYERS];
#else
static LivePaint live_paints[HC_VIEWS][2];
#endif
#endif
#ifndef HC_RENDER_PROBE_INTERACTIVE
static HcGrenadeFlash live_flashes[HC_GRENADES];
static HcCollisionPoint live_eyes[HC_GRENADES][HC_VIEWS];
static unsigned int live_type;
#endif
/* Two event records, followed by one count and depth per type and view. */
volatile uint32_t hc_live_effect_probe[8 + 2 * HC_GRENADES * HC_VIEWS];
#ifdef HC_RENDER_PROBE_EFFECTS_TIMED
#ifndef HC_RENDER_PROBE_INTERACTIVE
/* Scene tag, grenade type, committed tick and sprite mask for each publication. */
volatile uint32_t hc_timed_effect_frames[4][4];
static uint32_t replay_clock, replay_ticks;
static HcGrenadeVfx replay_visual;
static uint8_t live_mask;
#endif
#ifndef HC_RENDER_PROBE_EFFECTS_LIVE_CONTROL
typedef struct { HcEffectFrame frame; HcBillboardExtent extent; uint32_t pixels[2048]; } LiveLayer;
#ifdef HC_RENDER_PROBE_INTERACTIVE
static HcSaturnMatchDriver interactive;
volatile uint32_t hc_live_initial_grenades[HC_GRENADES];
#if defined(HC_RENDER_PROBE_SANDBOX_CYCLE) || defined(HC_RENDER_PROBE_COMBINED)
volatile uint32_t hc_live_radial[5];
#endif
#ifdef HC_RENDER_PROBE_RIFLE_DISPLAY
static HcSaturnRifleDisplay rifle_display;
static HcBuffer rifle_work;
#ifdef HC_RENDER_PROBE_RIFLE_COMPACT
static HcBuffer rifle_boot_scratch;
#endif
static uint32_t staged_rifle[2*HC_VIEWS];
volatile uint32_t hc_live_rifle[4*(1+2*HC_VIEWS)];
#endif
#ifdef HC_RENDER_PROBE_RETICLES
static HcSaturnReticleLayer reticles;
static HcBuffer reticle_work;
#endif
#ifdef HC_RENDER_PROBE_PLAYER_HUD
static HcSaturnPlayerHud player_hud;
static HcBuffer player_hud_work;
#endif
#ifdef HC_RENDER_PROBE_AMMO
enum { AMMO_TAG_WORDS = 1+2*HC_VIEWS };
static HcSaturnAmmoHud ammo_hud;
static HcBuffer ammo_work;
static uint32_t staged_ammo[2*HC_VIEWS];
volatile uint32_t hc_live_ammo[4*AMMO_TAG_WORDS];
#endif
#ifdef HC_RENDER_PROBE_MATCH_AUDIO
enum { MATCH_SOUND_MAP_BYTES = 16384, MATCH_SOUND_CLIP_BYTES = 81920 };
static HcBuffer sound_work;
static HcSaturnWeaponAudio weapon_audio;
static HcSaturnGrenadeAudio grenade_audio;
#ifdef HC_SATURN_MATCH_VOICE
static HcSaturnMatchVoice voice_audio;
volatile uint32_t hc_live_match_voice[2+2*HC_RESIDENT_MATCH_VOICE_COUNT];
#ifdef HC_SATURN_MATCH_VOICE_STREAM
static HcBuffer announcer_work;
volatile uint32_t hc_live_announcer[10];
#endif
#endif
#ifdef HC_SATURN_CHARGE_AUDIO
static HcSaturnChargeAudio charge_audio;
static HcBuffer charge_work;
volatile uint32_t hc_live_charge_audio[6+3*HC_ACTORS];
volatile uint32_t hc_live_thermal_audio[2+2*HC_ACTORS];
#endif
/* RAM residency, voice usage, then weapon cue counts by actor. */
volatile uint32_t hc_live_match_audio[10+2*HC_HUMANS];
#endif
#ifdef HC_RENDER_PROBE_VIEWMODELS
static HcSaturnViewmodelSet viewmodels;
static HcBuffer viewmodel_index, viewmodel_scratch;
#ifdef HC_RENDER_PROBE_PLASMA
static HcFpPose plasma_pose[HC_VIEWS], plasma_scene_pose[HC_VIEWS];
#endif
static uint8_t fired_weapon[HC_VIEWS] = {HC_MATCH_NO_SLOT,HC_MATCH_NO_SLOT};
static uint32_t fired_generation[HC_VIEWS], staged_weapon[HC_VIEWS];
/* Resident bytes and a publication ring containing the actual weapon/pose pair. */
volatile uint32_t hc_live_viewmodels[1+4*(1+HC_VIEWS)];
#ifdef HC_RENDER_PROBE_MUZZLE
volatile uint32_t hc_live_muzzle[4][1+2*HC_VIEWS];
#endif
#endif
#ifdef HC_RENDER_PROBE_ACTORS
static HcSaturnActorLayer actors;
volatile uint32_t hc_actor_layer_probe[2+HC_VIEWS*2];
#endif
#ifdef HC_RENDER_PROBE_CTF_FLAGS
static HcSaturnCtfFlagLayer ctf_flags;
volatile uint32_t hc_ctf_flag_probe[2+HC_VIEWS];
#endif
typedef struct {
    LiveLayer layer[MATCH_LAYERS];
    HcCollisionPoint positions[MATCH_LAYERS];
    uint8_t grenade[MATCH_LAYERS], count;
} MatchLayers;
static MatchLayers match_layers;
enum {
    MATCH_EXPORT_TICK = 1, MATCH_EXPORT_PHASE, MATCH_EXPORT_PLAYERS, MATCH_EXPORT_PAD_PEAK,
    MATCH_EXPORT_EFFECTS_OMITTED, MATCH_EXPORT_ACTIVE, MATCH_EXPORT_VIEW0_EFFECT,
    MATCH_EXPORT_VIEW1_EFFECT, MATCH_EXPORT_PUBLISHED_ACTIVE,
    MATCH_EXPORT_ACTORS, MATCH_ACTOR_WORDS = 8
};
volatile uint32_t hc_interactive_match_probe[MATCH_EXPORT_ACTORS + HC_HUMANS * MATCH_ACTOR_WORDS];
#ifdef HC_RENDER_PROBE_TRACERS
volatile uint32_t hc_live_tracers[2 + 4*HC_HUMANS];
#ifdef HC_RENDER_PROBE_TRACER_VISUAL
volatile uint32_t hc_live_tracer_frames[4][1+HC_VIEWS];
volatile uint32_t hc_live_tracer_stage[4];
#ifndef HC_RENDER_PROBE_TRACER_CONTROL
static HcSaturnTracerPath tracer_paths[HC_ACTORS];
static unsigned tracer_pending, staged_tracers[HC_VIEWS];
#endif
#endif
#endif
#else
static LiveLayer live_layers[2];
#endif
#endif
#endif
#endif
#ifdef HC_RENDER_PROBE_EFFECTS_PREPARED
enum { EFFECT_SIZE = 52, EFFECT_FRAMES = sizeof(effect_frames) / sizeof(*effect_frames) };
static HcPreparedEffect prepared_effects[EFFECT_FRAMES];
static uint32_t prepared_rows[EFFECT_FRAMES][EFFECT_SIZE + 1];
static HcEffectSample prepared_samples[EFFECT_FRAMES][EFFECT_SIZE * EFFECT_SIZE];
static uint16_t prepared_lookup[EFFECT_FRAMES][HC_EFFECT_PALETTE_LIMIT * HC_EFFECT_LOOKUP_COLORS];
volatile uint32_t hc_effect_prepare_probe[3];
#endif
#endif
#ifdef HC_RENDER_PROBE_DUAL_TURN
static uint16_t second_yaw;
static uint32_t second_observations;
volatile uint32_t hc_render_second_eye[2];
#endif

#ifdef HC_RENDER_PROBE_STREAM
static HcSaturnDiscFile patch_file;
#ifndef HC_RENDER_PROBE_SELECTIVE_MAP
static HcSaturnDiscFile map_file;
#endif
static HcMapBank map_bank;
#ifdef HC_RENDER_PROBE_COMBINED
static unsigned combined_map;
#endif
static HcRenderPatchBank patch_bank;
static HcSaturnPatchCache texture_cache;
static HcMapTable material_table;
static int capture_ready;
#ifdef HC_RENDER_PROBE_MAP
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
static HcSaturnRuntimeMap streamed_map;
enum { HIGH_MAP_DATA_BYTES = 256u << 10 };
static uint32_t high_contact_bytes;
static void *high_contact_data;
static uint32_t high_map_used;
static uint8_t *patch_low_payload;
static uint32_t patch_high_bytes, patch_low_bytes;
static HcBuffer map_expansion;
static bool patch_in_expansion;
enum { PATCH_READAHEAD_BYTES = 16u << 10 };
static HcBuffer patch_read_ahead;
static uint32_t patch_read_ahead_offset;
volatile uint32_t hc_patch_readahead[2];
static HcBuffer geometry_cache;
static bool geometry_cache_resident;
static uint32_t geometry_cache_offset;
static uint32_t geometry_projection_end;
static void *geometry_cache_owned;
enum { DEFERRED_PAD_CAPACITY = 512, DEFERRED_PAD_RUN_LIMIT = UINT16_MAX };
typedef struct {
    uint16_t buttons;
    uint8_t family, mode, stick_x, stick_y, trigger_l, trigger_r;
} DeferredPad;
typedef struct {
    DeferredPad pads[HC_HUMANS];
    uint16_t count;
} DeferredPadRun;
static DeferredPadRun deferred_pads[DEFERRED_PAD_CAPACITY];
static uint64_t deferred_first_sequence;
static uint32_t deferred_first_field;
static unsigned deferred_pad_head, deferred_pad_count;
static uint32_t deferred_pad_frames;
static bool deferred_sink;
volatile uint32_t hc_stream_metrics_v2[6];
volatile uint32_t hc_stream_input_fault[4];
#else
static uint8_t *map_payload;
#endif
#ifdef HC_RENDER_PROBE_VENT_SPANS
static bool map_geometry_released;
#endif
static HcCollisionWireView map_collision;
static HcVisibilityView map_visibility;
static HcBuffer map_work;
static HcSaturnPreparedMap prepared;
#if defined(HC_RENDER_PROBE_STATIC_VIEW) && !defined(HC_RENDER_WORLD_CLIP)
typedef struct {
    HcBuffer commands;
    jo_camera camera;
    HcSaturnMapRenderStats stats;
    jo_fixed projection, near;
    bool valid, observed;
} StaticWorldView;
static StaticWorldView static_world_views[HC_VIEWS];
volatile uint32_t hc_render_static_view[4]; /* Bytes available, hits, captures, oversize misses. */
volatile uint32_t hc_render_mesh_expand[2]; /* Expanded page count and bytes. */
#endif
#ifdef HC_RENDER_PROBE_PVS_CACHE
static HcSaturnMapMaskCache map_masks[HC_VIEWS];
volatile uint32_t hc_map_mask_reuse[3*HC_VIEWS];
#endif
static uint32_t unresolved;
volatile uint32_t hc_map_render_probe[9];
volatile uint32_t hc_render_map_index, hc_render_boot_stage;
volatile uint32_t hc_render_frame_phase;
#endif
#if defined(HC_RENDER_PROBE_RESIDENT) || defined(HC_RENDER_PROBE_SELECTIVE_MAP)
static const uint8_t *patch_payload;

static HcStatus resident_patch_read(void *context, uint32_t offset, uint32_t bytes, HcBuffer *buffer)
{
    const HcRenderPatchBank *bank = context;
    if (offset < bank->index_bytes || offset > bank->file_bytes ||
        bytes > bank->file_bytes - offset || bytes > buffer->capacity)
        return HC_INVALID_ARGUMENT;
    memcpy(buffer->data, patch_payload + offset - bank->index_bytes, bytes);
    buffer->used = bytes;
    return HC_OK;
}
#endif
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
static HcStatus retain_disc_input(const HcCapturedPads *frame)
{
    DeferredPad pads[HC_HUMANS];
    if (frame->flags != HC_CAPTURE_SOURCE_AGE_UNKNOWN)
        return HC_INTEGRITY;
    for (unsigned i = 0; i < HC_HUMANS; ++i) {
        const HcPadSample *pad = &frame->pads[i];
        if (pad->sequence != frame->sequence || pad->physical_port != i ||
            pad->family > HC_PAD_UNSUPPORTED || pad->mode > HC_PAD_ANALOG ||
            (pad->buttons & ~HC_BUTTON_MASK) || pad->stick_x > UINT8_MAX ||
            pad->stick_y > UINT8_MAX || pad->trigger_l > UINT8_MAX || pad->trigger_r > UINT8_MAX)
            return HC_INTEGRITY;
        pads[i] = (DeferredPad){pad->buttons, pad->family, pad->mode, pad->stick_x,
                                pad->stick_y, pad->trigger_l, pad->trigger_r};
    }
    if (!deferred_pad_frames) {
        deferred_first_sequence = frame->sequence;
        deferred_first_field = frame->engine_vblank;
    } else if (frame->sequence - deferred_first_sequence != deferred_pad_frames ||
               frame->engine_vblank - deferred_first_field != deferred_pad_frames) {
        return HC_INTEGRITY;
    }
    const unsigned tail = (deferred_pad_head + deferred_pad_count) % DEFERRED_PAD_CAPACITY;
    DeferredPadRun *last = deferred_pad_count ?
        &deferred_pads[(tail + DEFERRED_PAD_CAPACITY - 1) % DEFERRED_PAD_CAPACITY] : NULL;
    if (last && last->count < DEFERRED_PAD_RUN_LIMIT && !memcmp(last->pads, pads, sizeof(pads))) {
        ++last->count;
    } else {
        if (deferred_pad_count == DEFERRED_PAD_CAPACITY)
            return HC_CAPACITY;
        DeferredPadRun *next = &deferred_pads[tail];
        memcpy(next->pads,pads,sizeof(pads));
        next->count = 1;
        ++deferred_pad_count;
    }
    ++deferred_pad_frames;
    ++hc_stream_metrics_v2[1];
    if (deferred_pad_frames > hc_stream_metrics_v2[2]) hc_stream_metrics_v2[2] = deferred_pad_frames;
    if (deferred_pad_count > hc_stream_input_fault[3]) hc_stream_input_fault[3] = deferred_pad_count;
    return HC_OK;
}

static HcStatus retain_frame_input(const HcCapturedPads *frame)
{
    const HcStatus status = retain_disc_input(frame);
    if (status != HC_OK) {
        hc_stream_input_fault[0] = status;
        hc_stream_input_fault[1] = deferred_pad_frames;
        hc_stream_input_fault[2] = deferred_pad_count;
    }
    return status;
}

static unsigned deferred_input_count(void)
{
    const unsigned int saved = __jo_core_disable_interrupts();
    const unsigned count = deferred_pad_frames;
    __jo_core_restore_interrupts(saved);
    return count;
}

static bool take_deferred_input(HcCapturedPads *out)
{
    DeferredPad pads[HC_HUMANS];
    const unsigned int saved = __jo_core_disable_interrupts();
    if (!deferred_pad_frames) {
        __jo_core_restore_interrupts(saved);
        return false;
    }
    DeferredPadRun *run = &deferred_pads[deferred_pad_head];
    memcpy(pads, run->pads, sizeof(pads));
    out->sequence = deferred_first_sequence++;
    out->engine_vblank = deferred_first_field++;
    --deferred_pad_frames;
    if (!--run->count) {
        deferred_pad_head = (deferred_pad_head + 1u) % DEFERRED_PAD_CAPACITY;
        --deferred_pad_count;
    }
    __jo_core_restore_interrupts(saved);
    out->flags = HC_CAPTURE_SOURCE_AGE_UNKNOWN;
    for (unsigned port = 0; port < HC_HUMANS; ++port) {
        const DeferredPad *pad = &pads[port];
        out->pads[port] = (HcPadSample){.family = pad->family, .mode = pad->mode,
            .physical_port = port, .buttons = pad->buttons, .stick_x = pad->stick_x, .stick_y = pad->stick_y,
            .trigger_l = pad->trigger_l, .trigger_r = pad->trigger_r, .sequence = out->sequence};
    }
    return true;
}

static HcStatus defer_disc_input(void)
{
    HcCaptureStats stats;
    HcStatus producer;
    HcStatus status = hc_saturn_pad_capture_status(&stats, &producer);
    if (status != HC_OK) return status;
    if (producer != HC_OK) {
        hc_stream_input_fault[0] = producer;
        hc_stream_input_fault[1] = deferred_pad_frames;
        hc_stream_input_fault[2] = stats.queued;
        return producer;
    }
    if (stats.loss_latched) return HC_INTEGRITY;
    if (deferred_sink) return HC_OK;
    /* The next frame applies the reports in order. The scene in flight
       continues drawing its original committed match snapshot. */
    for (unsigned i = 0; i < stats.queued; ++i) {
        HcCapturedPads frame;
        status = hc_saturn_pad_capture_take(&frame);
        if (status == HC_NOT_READY) break;
        if (status != HC_OK) return status;
        status = retain_disc_input(&frame);
        if (status != HC_OK) {
            hc_stream_input_fault[0] = status;
            hc_stream_input_fault[1] = deferred_pad_frames;
            hc_stream_input_fault[2] = stats.queued - i;
            return status;
        }
    }
    return HC_OK;
}

static HcStatus service_geometry_input(void *unused)
{
    (void)unused;
    return defer_disc_input();
}

static HcStatus read_geometry_sectors(void *file, uint32_t offset, uint32_t bytes, HcBuffer *buffer)
{
    HcStatus status;
    /* The VBlank sink records inputs throughout a blocking CD request. */
    if (!capture_ready || deferred_sink) {
        status = hc_saturn_disc_read(file, offset, bytes, buffer);
    } else {
        HcSaturnDiscStream stream = {file, service_geometry_input, NULL, 2};
        status = hc_saturn_disc_stream_read(&stream, offset, bytes, buffer);
    }
#ifdef HC_SATURN_MATCH_VOICE_STREAM
    if (status == HC_OK) hc_saturn_match_voice_service(&voice_audio);
#endif
    return status;
}

static HcStatus selective_patch_read(void *context, uint32_t offset, uint32_t bytes, HcBuffer *buffer)
{
    const HcRenderPatchBank *bank = context;
    if (offset < bank->index_bytes || offset > bank->file_bytes || bytes != HC_MAP_SECTOR_BYTES ||
        bytes > bank->file_bytes - offset || bytes > buffer->capacity)
        return HC_INVALID_ARGUMENT;
    const uint32_t relative = offset - bank->index_bytes;
    if (relative < patch_high_bytes)
        return resident_patch_read(context, offset, bytes, buffer);
    if (relative - patch_high_bytes >= patch_low_bytes) {
        if (patch_read_ahead.data) {
            if (offset >= patch_read_ahead_offset &&
                offset - patch_read_ahead_offset < patch_read_ahead.used) {
                memcpy(buffer->data, (uint8_t *)patch_read_ahead.data + offset - patch_read_ahead_offset, bytes);
                buffer->used = bytes;
                ++hc_patch_readahead[1];
                return HC_OK;
            }
            uint32_t remaining = bank->file_bytes - offset;
            uint32_t amount = remaining < patch_read_ahead.capacity ? remaining : patch_read_ahead.capacity;
            HcStatus status = hc_saturn_disc_read(&patch_file, offset, amount, &patch_read_ahead);
            if (status != HC_OK) return status;
            patch_read_ahead_offset = offset;
            memcpy(buffer->data, patch_read_ahead.data, bytes);
            buffer->used = bytes;
            ++hc_stream_metrics_v2[0];
            ++hc_patch_readahead[0];
#ifdef HC_SATURN_MATCH_VOICE_STREAM
            hc_saturn_match_voice_service(&voice_audio);
#endif
            return capture_ready ? defer_disc_input() : HC_OK;
        }
        HcStatus status = hc_saturn_disc_read(&patch_file, offset, bytes, buffer);
        if (status != HC_OK) return status;
        ++hc_stream_metrics_v2[0];
#ifdef HC_SATURN_MATCH_VOICE_STREAM
        hc_saturn_match_voice_service(&voice_audio);
#endif
        return capture_ready ? defer_disc_input() : HC_OK;
    }
    memcpy(buffer->data, patch_low_payload + (relative - patch_high_bytes), bytes);
    buffer->used = bytes;
    return HC_OK;
}

static HcStatus selective_geometry_read(void *context, uint32_t offset, uint32_t bytes, HcBuffer *buffer)
{
    if (geometry_cache.data && offset >= geometry_cache_offset &&
        offset - geometry_cache_offset <= geometry_cache.used &&
        bytes <= geometry_cache.used - (offset - geometry_cache_offset) && bytes <= buffer->capacity) {
        memcpy(buffer->data, (uint8_t *)geometry_cache.data + offset - geometry_cache_offset, bytes);
        buffer->used = bytes;
        if (capture_ready) ++hc_stream_metrics_v2[5];
        return HC_OK;
    }
    if (!geometry_cache_resident && geometry_cache.data &&
        bytes <= geometry_cache.capacity && bytes <= buffer->capacity) {
        uint32_t amount = bytes;
        if (geometry_projection_end > offset && bytes <= geometry_projection_end - offset) {
            const uint32_t remaining = geometry_projection_end - offset;
            amount = remaining < geometry_cache.capacity ? remaining : geometry_cache.capacity;
        }
        HcStatus status = read_geometry_sectors(context, offset, amount, &geometry_cache);
        if (status == HC_OK) {
            geometry_cache_offset = offset;
            memcpy(buffer->data, geometry_cache.data, bytes);
            buffer->used = bytes;
            if (capture_ready) ++hc_stream_metrics_v2[4];
            return HC_OK;
        }
        geometry_cache.used = 0;
    }
    HcStatus status = read_geometry_sectors(context, offset, bytes, buffer);
    if (status == HC_OK && capture_ready) ++hc_stream_metrics_v2[4];
    return status;
}
#endif
#endif

static void __attribute__((noreturn)) stop(HcStatus status)
{
    hc_saturn_scene_abort();
    hc_render_benchmark[4] = status;
    JO_VDP1_PTMR = 0;
    jo_printf(1, 1, "SCENE FAULT %u / RESET", (unsigned int)status);
    for (;;)
        __asm__ volatile ("nop");
}

static void require(HcStatus status)
{
    if (status != HC_OK)
        stop(status);
}

#ifdef HC_SCENE_TEST_FAIL_SECOND
static HcStatus fail_second_batch(void *context, jo_vdp1_command *commands, size_t count)
{
    HcSaturnSceneMetrics metrics = hc_saturn_scene_metrics();
    (void)context;
    (void)commands;
    (void)count;
    return metrics.completed == 2 && metrics.batches == 1 ? HC_IO_ERROR : HC_OK;
}
#endif

#ifdef HC_RENDER_PROBE_STREAM
static HcStatus take_work_buffer(uint8_t **cursor, size_t bytes, HcBuffer *out)
{
    const uintptr_t start = (uintptr_t)*cursor;
    const uintptr_t end = JO_WORK_RAM_LOW + 0x100000u;
    if (start > end || bytes > SIZE_MAX - 3u)
        return HC_CAPACITY;
    const size_t aligned = (bytes + 3u) & ~(size_t)3u;
    if (aligned > end - start)
        return HC_CAPACITY;
    *out = (HcBuffer){*cursor, bytes, 0};
    *cursor += aligned;
    return HC_OK;
}

#if defined(HC_RENDER_PROBE_RETICLES) || defined(HC_RENDER_PROBE_RIFLE_DISPLAY) || defined(HC_RENDER_PROBE_PLAYER_HUD)
static HcStatus hud_blob_size(const char *name, size_t limit, size_t *out)
{
    HcSaturnDiscFile file = {0};
    const HcStatus status = hc_saturn_disc_open(&file,name);
    if (status != HC_OK) return status;
    size_t bytes = file.bytes;
    hc_saturn_disc_close(&file);
    if (bytes > limit) return HC_CAPACITY;
    *out = bytes;
    return HC_OK;
}

static HcStatus reserve_hud_blob(uint8_t **cursor, const char *name, size_t limit, HcBuffer *out)
{
    size_t bytes;
    const HcStatus status = hud_blob_size(name, limit, &bytes);
    return status == HC_OK ? take_work_buffer(cursor,bytes,out) : status;
}
#endif

static HcStatus read_contiguous_status(HcSaturnDiscFile *file, uint32_t offset, uint8_t *destination, uint32_t size)
{
    for (uint32_t i = 0; i < size; i += 32768u) {
        uint32_t chunk = size - i < 32768u ? size - i : 32768u;
        HcBuffer contents = {destination + i, chunk, 0};
        const HcStatus status = hc_saturn_disc_read(file, offset + i, chunk, &contents);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

#ifdef HC_RENDER_PROBE_VENT_SPANS
static void read_contiguous(HcSaturnDiscFile *file, uint32_t offset, uint8_t *destination, uint32_t size)
{
    require(read_contiguous_status(file, offset, destination, size));
}
#endif

#define MAP_LOAD_CHECK(operation) do { \
    const HcStatus map_load_status = (operation); \
    if (map_load_status != HC_OK) return map_load_status; \
} while (0)

#ifdef HC_RENDER_PROBE_MAP
#ifndef HC_RENDER_PROBE_SELECTIVE_MAP
static HcStatus map_section_find(HcMapSection kind, HcMapEntry *entry, const uint8_t **out)
{
    uint32_t bsp = kind == HC_MAP_SPAWNS || kind == HC_MAP_PICKUPS || kind == HC_MAP_NETGAME_FLAGS ? UINT32_MAX : 0;
    MAP_LOAD_CHECK(hc_map_find(&map_bank, kind, bsp, 0, entry));
    const uint8_t *data = map_payload + entry->offset;
    MAP_LOAD_CHECK(hc_map_validate_section(entry, data, entry->bytes));
    *out = data;
    return HC_OK;
}

static const uint8_t *map_section(HcMapSection kind, HcMapEntry *entry)
{
    const uint8_t *data;
    require(map_section_find(kind, entry, &data));
    return data;
}

static HcStatus open_resident_map(uint8_t **work, const HcMapBankLimits *limits)
{
    HcMapEntry entry;
    uint32_t index_size;
    size_t bytes;
    HcBuffer payload;
    MAP_LOAD_CHECK(take_work_buffer(work, map_file.bytes, &payload));
    hc_render_boot_stage = 1;
    MAP_LOAD_CHECK(read_contiguous_status(&map_file, 0, payload.data, map_file.bytes));
    map_payload = payload.data;
    MAP_LOAD_CHECK(hc_map_index_size(map_payload, map_file.bytes, limits, &index_size));
    hc_render_boot_stage = 2;
    MAP_LOAD_CHECK(hc_map_open(map_payload, index_size, map_file.bytes, limits, &map_bank));
#ifdef HC_RENDER_PROBE_COMBINED
    if (map_bank.map_index != combined_map) return HC_INTEGRITY;
#elif defined(HC_SELECTED_MAP)
    if (map_bank.map_index != HC_SELECTED_MAP) return HC_INTEGRITY;
#endif
    hc_render_map_index = map_bank.map_index;
    hc_render_boot_stage = 3;
    const uint8_t *data;
    MAP_LOAD_CHECK(map_section_find(HC_MAP_MATERIALS, &entry, &data));
    MAP_LOAD_CHECK(hc_map_materials_open(&entry, data, entry.bytes, &material_table));
    hc_render_boot_stage = 4;
    MAP_LOAD_CHECK(map_section_find(HC_MAP_COLLISION, &entry, &data));
    HcCollisionWireLimits collision_limits = {entry.bytes, entry.bytes / 18u, entry.count, UINT32_MAX};
    MAP_LOAD_CHECK(hc_collision_wire_open(data, entry.bytes, &collision_limits, &map_collision));
    if (map_collision.node_count != entry.count) return HC_INTEGRITY;
    hc_render_boot_stage = 5;
    MAP_LOAD_CHECK(map_section_find(HC_MAP_VISIBILITY, &entry, &data));
    HcVisibilityLimits visibility_limits = {entry.bytes, entry.bytes / 4u, map_bank.triangles,
                                             map_collision.leaf_count, entry.bytes / 2u};
    MAP_LOAD_CHECK(hc_saturn_map_render_workspace(&map_bank, NULL, &bytes));
    const size_t mask_bytes = (map_bank.triangles + 7u) / 8u;
    MAP_LOAD_CHECK(take_work_buffer(work, bytes+mask_bytes, &map_work));
    return hc_visibility_open(data, entry.bytes, &visibility_limits, map_work.data, map_work.capacity, &map_visibility);
}

static HcStatus resident_map_read(void *context, uint32_t offset, uint32_t bytes, HcBuffer *buffer)
{
    const HcMapBank *bank = context;
#ifdef HC_RENDER_PROBE_VENT_SPANS
    if (map_geometry_released) return HC_NOT_READY;
#endif
    if (offset > bank->file_bytes || bytes > bank->file_bytes - offset || bytes > buffer->capacity)
        return HC_INVALID_ARGUMENT;
    memcpy(buffer->data, map_payload + offset, bytes);
    buffer->used = bytes;
    return HC_OK;
}
#else
static HcStatus selective_contact_bytes(unsigned map, const HcHash *source, const HcMapBankLimits *limits,
                                        HcBuffer arena, HcBuffer scratch, uint32_t *bytes)
{
    HcSaturnDiscFile file = {0};
    HcMapBank bank;
    HcMapEntry contact;
    uint32_t index_bytes;
    char name[10];
    HcStatus status = hc_map_file_name(map, 0, name);
    if (status == HC_OK) status = hc_saturn_disc_open(&file, name);
    if (status == HC_OK) status = hc_saturn_disc_read(&file, 0, HC_MAP_SECTOR_BYTES, &scratch);
    if (status == HC_OK) status = hc_map_index_size(scratch.data, scratch.used, limits, &index_bytes);
    if (status == HC_OK) status = hc_saturn_disc_read(&file, 0, index_bytes, &arena);
    if (status == HC_OK) status = hc_map_open(arena.data, arena.used, file.bytes, limits, &bank);
    if (status == HC_OK && (bank.map_index != map ||
        memcmp(bank.source.sha256, source->sha256, sizeof(source->sha256)))) status = HC_INTEGRITY;
    if (status == HC_OK) status = hc_map_find(&bank, HC_MAP_CONTACT_MATERIALS, 0, 0, &contact);
    hc_saturn_disc_close(&file);
    if (status == HC_OK) *bytes = (contact.bytes + 3u) & ~3u;
    return status;
}

static bool open_map_expansion(void)
{
#ifndef JO_COMPILE_WITH_RAM_CARD_SUPPORT
    if (map_expansion.data) return true;
    if (JO_RAM_CARTRIDGE_ID != JO_RAM_CARTRIDGE_ID_32MBITS) return false;
    JO_RAM_CARTRIDGE_ENABLE = 1;
    JO_SCU_ASR0 = JO_RAM_CARTRIDGE_ASR0;
    JO_SCU_AREF = JO_RAM_CARTRIDGE_AREF;
    map_expansion = (HcBuffer){(void *)JO_RAM_CARTRIDGE_ADDRESS, JO_RAM_CARTRIDGE_32MBITS_SIZE, 0};
    return true;
#else
    return false;
#endif
}

static HcStatus open_selective_map(uint8_t **work, const HcMapBankLimits *limits)
{
    enum { SCRATCH_BYTES = 8192 };
    uint8_t *end = (uint8_t *)(JO_WORK_RAM_LOW + 0x100000u);
    if (*work >= end - SCRATCH_BYTES) return HC_CAPACITY;
    HcBuffer scratch = {end - SCRATCH_BYTES, SCRATCH_BYTES, 0};
    HcBuffer arena = {*work, (size_t)(end - SCRATCH_BYTES - *work), 0};
#ifdef HC_RENDER_PROBE_COMBINED
    const unsigned map = combined_map;
    const HcHash *source = &combined_maps[map].source_hash;
#else
    const unsigned map = HC_SELECTED_MAP;
    const HcHash *source = &stream_map_source_sha;
#endif
    hc_render_boot_stage = 1;
    /* World admission must leave the shared decoder and asset scratch alive. */
    const size_t workspace_headroom = 160u << 10;
    if (arena.capacity <= workspace_headroom) return HC_CAPACITY;
    arena.capacity -= workspace_headroom;
    HcStatus status = hc_saturn_runtime_map_open_world(&streamed_map, map, source,
                                                       limits, &arena, scratch, NULL);
    /* Keep the command arena and texture workspace in internal RAM. Use the
       cartridge's data-only area when the world tables exhaust internal RAM. */
    if (status == HC_CAPACITY && open_map_expansion()) {
        status = hc_saturn_runtime_map_open_world(&streamed_map, map, source, limits,
                                                  &map_expansion, scratch, NULL);
    }
    if (status == HC_CAPACITY) {
        uint32_t contact_bytes;
        const HcStatus bound = selective_contact_bytes(map, source, limits, arena, scratch, &contact_bytes);
        if (bound != HC_OK && bound != HC_MISSING_SOURCE) return bound;
        if (bound == HC_OK && contact_bytes <= HIGH_MAP_DATA_BYTES) {
            const uint32_t start = HIGH_MAP_DATA_BYTES - contact_bytes < 49152u ?
                HIGH_MAP_DATA_BYTES - contact_bytes : 49152u;
            uint32_t extra = start;
            void *data;
            hc_render_boot_stage = 18;
            for (;;) {
                data = jo_malloc_with_behaviour(contact_bytes + extra, JO_MALLOC_TRY_REUSE_BLOCK);
                if (data && (uintptr_t)data >= JO_WORK_RAM_HIGH) break;
                if (data) jo_free(data);
                data = NULL;
                if (!extra) break;
                extra = extra > 8192u ? (extra - 1u) & ~8191u : 0u;
            }
            if (!data) return HC_CAPACITY;
            HcBuffer contacts = {data, contact_bytes + extra, 0};
            status = hc_saturn_runtime_map_open_world_split(&streamed_map, map, source, limits, &arena,
                                                            &contacts, scratch, NULL);
            if (status == HC_OK && contacts.used) {
                high_contact_bytes = contacts.capacity;
                high_contact_data = data;
                high_map_used = (contacts.used+3u) & ~3u;
            } else jo_free(data);
        }
    }
    if (status != HC_OK) return status;
    *work = (uint8_t *)arena.data + ((arena.used + 3u) & ~(size_t)3u);
    map_bank = streamed_map.bank;
    map_collision = streamed_map.collision;
    map_visibility = streamed_map.visibility;
    material_table = streamed_map.materials;
    hc_render_map_index = map_bank.map_index;
    hc_render_boot_stage = 19;
    size_t bytes;
    MAP_LOAD_CHECK(hc_saturn_map_render_workspace(&map_bank, NULL, &bytes));
    const size_t mask_bytes = (map_bank.triangles + 7u) / 8u;
    return take_work_buffer(work, bytes + mask_bytes, &map_work);
}

#endif

#ifdef HC_RENDER_PROBE_PVS_CACHE
static HcStatus open_map_masks(uint8_t **work)
{
    const size_t mask_bytes = (map_bank.triangles + 7u) / 8u;
    unsigned first = 0;
#ifdef HC_RENDER_PROBE_COMBINED
    const uint32_t hidden = combined_maps[combined_map].hidden_count;
#elif defined(HC_HIDDEN_SURFACE_COUNT)
    const uint32_t hidden = HC_HIDDEN_SURFACE_COUNT;
#else
    const uint32_t hidden = 0;
#endif
    /* The renderer needs the decoder's mask to trim a copy on some maps. */
    if (!hidden) {
        map_masks[0] = (HcSaturnMapMaskCache){.storage = {
            (uint8_t *)map_work.data + map_work.capacity - mask_bytes, mask_bytes, 0}};
        first = 1;
    }
    for (unsigned view = first; view < active_views; ++view) {
        map_masks[view] = (HcSaturnMapMaskCache){0};
        MAP_LOAD_CHECK(take_work_buffer(work, mask_bytes, &map_masks[view].storage));
    }
    return HC_OK;
}
#endif

static HcStatus diagnostic_style(void *context, const HcMapMaterial *material, uint32_t surface,
                                 jo_3d_polygon_attribute *out)
{
    HcStatus status = hc_saturn_patch_style(context, material, surface, out);
    if (status == HC_NOT_READY) {
        unsigned int plane = (material->flags & HC_MAP_MATERIAL_TWO_SIDED) ? JO_3D_DUAL_PLANE : JO_3D_SINGLE_PLANE;
#ifdef HC_RENDER_PROBE_COMBINED
        /* Keep unresolved geometry depth-sorted without the diagnostic marker. */
        const uint16_t fallback = JO_COLOR_RGB(36, 40, 47);
#else
        const uint16_t fallback = JO_COLOR_Red;
#endif
        *out = (jo_3d_polygon_attribute)JO_3D_ATTRIBUTE(
            plane, JO_3D_SORT_CENTER, JO_3D_NO_TEXTURE, fallback, JO_VDP1_NO_GOURAUD,
            JO_VDP1_COLOR_MODE_RGB, JO_VDP1_POLYGON, JO_3D_NO_OPTION);
        ++unresolved;
        return HC_OK;
    }
    return status;
}

static HcSaturnMapRenderRequest map_request(void)
{
    return (HcSaturnMapRenderRequest){
        .bank = &map_bank, .materials = &material_table, .collision = &map_collision,
        .visibility = &map_visibility,
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
        .read = selective_geometry_read, .read_context = &streamed_map.geometry_file,
        .compact_topology = 1, .allow_geometry_spill = 1,
#else
        .read = resident_map_read, .read_context = &map_bank,
#endif
        .resolve = diagnostic_style, .resolve_context = &texture_cache, .work = map_work,
#ifdef HC_RENDER_PROBE_COMBINED
        .hidden_surface_first = combined_maps[combined_map].hidden_first,
        .hidden_surface_count = combined_maps[combined_map].hidden_count,
#elif defined(HC_HIDDEN_SURFACE_COUNT)
        .hidden_surface_first = HC_HIDDEN_SURFACE_FIRST, .hidden_surface_count = HC_HIDDEN_SURFACE_COUNT,
#endif
#ifdef HC_RENDER_PROBE_SPAN_CULL
        .prepare_span_bounds = 1,
#endif
    };
}
#endif

#ifdef HC_RENDER_PROBE_VIEWMODELS
static unsigned viewmodel_scratch_size(void)
{
#if defined(HC_RENDER_PROBE_COMBINED_SHOTGUN) || defined(HC_RENDER_PROBE_SHOTGUN)
    if (active_views == 1) return 92160;
#endif
#ifdef HC_RENDER_PROBE_PLASMA
    return active_views == 1 ? 92160 : 40960;
#else
    return 32768;
#endif
}
#endif

#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
#if defined(HC_RENDER_PROBE_VIEWMODELS) && defined(HC_RENDER_VIEWMODEL_RESERVE)
static HcStatus selective_texture_budget(HcBuffer header, uint32_t *slots)
{
    const HcEdition edition = (HcEdition)map_bank.edition;
    const unsigned layout = active_views - 1u;
    uint16_t weapons;
#ifdef HC_RENDER_PROBE_COMBINED
    const HcMatchOptions *options = &interactive.game.session.launch.options;
    weapons = 1u << options->gun1;
    if (options->gun2 >= 0) weapons |= 1u << options->gun2;
#elif defined(HC_RENDER_PROBE_PLASMA)
    weapons = 1u << HC_PLASMA_PISTOL;
#elif defined(HC_RENDER_PROBE_SHOTGUN)
    weapons = 1u << HC_SHOTGUN;
#else
    weapons = (1u << HC_ASSAULT_RIFLE) | (1u << HC_PISTOL);
#endif
    size_t sprite_bytes = 0;
    unsigned sprite_ids = 0;
    for (unsigned weapon = 0; weapon < HC_WEAPONS; ++weapon) {
        if (!(weapons & (1u << weapon))) continue;
        const unsigned ids = hc_viewmodel_texture_slots[edition][layout][weapon];
        if (!ids) return HC_MISSING_SOURCE;
        sprite_ids += ids;
        sprite_bytes += hc_viewmodel_texture_bytes[edition][layout][weapon];
    }
#ifdef HC_RENDER_PROBE_PLASMA
    if (!hc_plasma_texture_slots[edition][layout]) return HC_MISSING_SOURCE;
    sprite_ids += hc_plasma_texture_slots[edition][layout];
    sprite_bytes += hc_plasma_texture_bytes[edition][layout];
#endif
#ifdef HC_RENDER_PROBE_ACTORS
    unsigned actors = active_views;
    HcGameMode actor_mode = HC_GAME_SLAYER;
#ifdef HC_RENDER_PROBE_COMBINED
    actors += options->roster.bots;
    actor_mode = options->mode;
#endif
    size_t actor_bytes;
    MAP_LOAD_CHECK(hc_saturn_actor_texture_budget(edition, actors, actor_mode, header, &actor_bytes));
    if (actor_mode == HC_GAME_CTF && actors > HC_ACTOR_TEAM_COLORS) actors = HC_ACTOR_TEAM_COLORS;
    sprite_ids += actors;
    sprite_bytes += actor_bytes;
#else
    (void)header;
#endif
#ifdef HC_RENDER_PROBE_CTF_FLAGS
    if (options->mode == HC_GAME_CTF) {
        size_t flag_bytes;
        MAP_LOAD_CHECK(hc_saturn_ctf_flags_budget(edition,header,&flag_bytes));
        sprite_ids += HC_CTF_TEAMS;
        sprite_bytes += flag_bytes;
    }
#endif
    *slots = hc_saturn_patch_cache_fit(patch_bank.patches, sprite_bytes, sprite_ids);
    return *slots ? HC_OK : HC_CAPACITY;
}
#endif

static HcStatus post_mesh_bytes(size_t *out)
{
    size_t hud = 0, sprites = 0, audio = 0;
#ifdef HC_RENDER_PROBE_RIFLE_COMPACT
    size_t rifle_scratch_bytes;
#endif
#if defined(HC_RENDER_PROBE_RETICLES) || defined(HC_RENDER_PROBE_RIFLE_DISPLAY) || defined(HC_RENDER_PROBE_PLAYER_HUD)
    size_t bytes;
#endif
#ifdef HC_RENDER_PROBE_RETICLES
    MAP_LOAD_CHECK(hud_blob_size("RETICLE.HUD", HC_SATURN_RETICLE_BYTES, &bytes));
    hud += bytes + 3u;
#endif
#ifdef HC_RENDER_PROBE_AMMO
    MAP_LOAD_CHECK(hud_blob_size("AMMO.HUD", HC_SATURN_AMMO_HUD_BYTES, &bytes));
    hud += bytes + 3u;
#endif
#ifdef HC_RENDER_PROBE_RIFLE_DISPLAY
#ifdef HC_RENDER_PROBE_RIFLE_COMPACT
    hud += (active_views == 1 ? HC_SATURN_RIFLE_DISPLAY_SOLO_BYTES : HC_SATURN_RIFLE_DISPLAY_SPLIT_BYTES) + 3u;
    MAP_LOAD_CHECK(hud_blob_size("RIFLE.HUD", HC_SATURN_RIFLE_DISPLAY_BYTES, &rifle_scratch_bytes));
#else
    MAP_LOAD_CHECK(hud_blob_size("RIFLE.HUD", HC_SATURN_RIFLE_DISPLAY_BYTES, &bytes));
    hud += bytes + 3u;
#endif
#endif
#ifdef HC_RENDER_PROBE_PLAYER_HUD
    MAP_LOAD_CHECK(hud_blob_size("PLAYER.HUD", HC_SATURN_PLAYER_HUD_BYTES, &bytes));
    hud += bytes + 3u;
#endif
#ifdef HC_RENDER_PROBE_VIEWMODELS
    sprites = HC_FP_SPRITE_INDEX_MAX + viewmodel_scratch_size();
#endif
#ifdef HC_RENDER_PROBE_MATCH_AUDIO
    audio = MATCH_SOUND_MAP_BYTES + MATCH_SOUND_CLIP_BYTES + 31u;
#endif
    size_t scratch = sprites > audio ? sprites : audio;
#ifdef HC_SATURN_MATCH_VOICE_STREAM
    if (hud > scratch) scratch = hud;
    scratch += HC_MATCH_ANNOUNCER_BLOCK_BYTES + 31u;
#endif
#ifdef HC_RENDER_PROBE_RIFLE_COMPACT
    if (hud > scratch) scratch = hud;
#if !defined(HC_RENDER_PROBE_MATCH_AUDIO) || defined(HC_SATURN_CHARGE_AUDIO) || defined(HC_SATURN_MATCH_VOICE_STREAM)
    scratch += rifle_scratch_bytes + 3u;
#else
    const size_t rifle_load = hud + rifle_scratch_bytes + 3u;
    if (rifle_load > scratch) scratch = rifle_load;
#endif
#endif
    *out = hud > scratch ? hud : scratch;
    return HC_OK;
}

static HcStatus cache_high_map_data(void)
{
    uint32_t budget = HIGH_MAP_DATA_BYTES - high_contact_bytes;
#if defined(HC_RENDER_PROBE_PLASMA) && defined(HC_RENDER_VIEWMODEL_RESERVE)
    const uint32_t plasma_work = hc_plasma_work_bytes[map_bank.edition][active_views-1];
    budget = plasma_work < budget ? budget-plasma_work : 0;
#endif
    uint32_t high_tail = high_contact_bytes - high_map_used;
    if (prepared.streamed_pages) {
        HcMapEntry first;
        HcStatus lookup = hc_map_find(&map_bank, HC_MAP_PROJECTION, 0, 0, &first);
        if (lookup == HC_MISSING_SOURCE)
            lookup = hc_map_find(&map_bank, HC_MAP_GEOMETRY, 0, 0, &first);
        MAP_LOAD_CHECK(lookup);
        for (uint32_t i = 0; i < map_bank.entries; ++i) {
            HcMapEntry entry;
            MAP_LOAD_CHECK(hc_map_entry_at(&map_bank, i, &entry));
            if (entry.kind == first.kind && entry.bsp == first.bsp) {
                const uint32_t end = entry.offset + ((entry.bytes + HC_MAP_SECTOR_BYTES - 1u) &
                                                     ~(HC_MAP_SECTOR_BYTES - 1u));
                if (end > geometry_projection_end) geometry_projection_end = end;
            }
        }
        const uint32_t geometry_bytes = geometry_projection_end - first.offset;
        const uint32_t patch_bytes = patch_bank.file_bytes - patch_bank.index_bytes;
        if (geometry_bytes > 32768u && open_map_expansion()) {
            const size_t start = (map_expansion.used + 3u) & ~(size_t)3u;
            if (start <= map_expansion.capacity &&
                (size_t)geometry_bytes + patch_bytes <= map_expansion.capacity - start) {
                uint8_t *data = (uint8_t *)map_expansion.data + start;
                MAP_LOAD_CHECK(read_contiguous_status(&streamed_map.geometry_file, first.offset, data, geometry_bytes));
                geometry_cache = (HcBuffer){data, geometry_bytes, geometry_bytes};
                geometry_cache_offset = first.offset;
                geometry_cache_resident = true;
                map_expansion.used = start + geometry_bytes;
            }
        }
        if (!geometry_cache.data && geometry_projection_end && high_tail >= 8192u) {
            const uint32_t capacity = high_tail >= 32768u ? 32768u :
                high_tail & ~(HC_MAP_SECTOR_BYTES - 1u);
            geometry_cache = (HcBuffer){(uint8_t *)high_contact_data + high_map_used, capacity, 0};
            high_map_used += capacity;
            high_tail -= capacity;
        } else if (!geometry_cache.data) {
            const uint32_t capacity = geometry_projection_end && budget >= 32768u ?
                32768u : map_bank.geometry_page_bytes;
            if (budget >= capacity) {
                void *data = jo_malloc(capacity);
                if (data && (uintptr_t)data >= JO_WORK_RAM_HIGH) {
                    geometry_cache = (HcBuffer){data, capacity, 0};
                    geometry_cache_owned = data;
                    budget -= capacity;
                } else if (data) jo_free(data);
            }
        }
    }
    if (high_tail >= PATCH_READAHEAD_BYTES)
        patch_read_ahead = (HcBuffer){(uint8_t *)high_contact_data + high_map_used, PATCH_READAHEAD_BYTES, 0};
    const uint32_t size = patch_bank.file_bytes - patch_bank.index_bytes;
    if (size > budget && open_map_expansion()) {
        size_t start = (map_expansion.used + 3u) & ~(size_t)3u;
        if (start <= map_expansion.capacity && size <= map_expansion.capacity - start) {
            uint8_t *payload = (uint8_t *)map_expansion.data + start;
            MAP_LOAD_CHECK(read_contiguous_status(&patch_file, patch_bank.index_bytes, payload, size));
            patch_payload = payload;
            patch_high_bytes = size;
            patch_in_expansion = true;
            map_expansion.used = start + size;
            return HC_OK;
        }
    }
    uint32_t candidate = size < budget ? size : budget;
    while (candidate) {
        uint8_t *payload = jo_malloc(candidate);
        if (payload && (uintptr_t)payload >= JO_WORK_RAM_HIGH) {
            patch_payload = payload;
            patch_high_bytes = candidate;
            return read_contiguous_status(&patch_file, patch_bank.index_bytes, payload, candidate);
        }
        if (payload) jo_free(payload);
        candidate = candidate > 32768u ? (candidate - 1u) & ~32767u : 0u;
    }
    return HC_OK;
}
#endif

static HcStatus open_streamed_patches(uint8_t *work)
{
    HcMapBankLimits limits = {128u << 10, 16u << 20, 1024, 1};
    HcBuffer header, contents;
    uint32_t size, slots = 1024;
    size_t cache_bytes;
#if defined(HC_RENDER_PROBE_STATIC_VIEW) && !defined(HC_RENDER_WORLD_CLIP)
    memset(static_world_views, 0, sizeof(static_world_views));
    memset((void *)hc_render_static_view, 0, sizeof(hc_render_static_view));
    memset((void *)hc_render_mesh_expand, 0, sizeof(hc_render_mesh_expand));
#endif
    MAP_LOAD_CHECK(take_work_buffer(&work, HC_MAP_SECTOR_BYTES, &header));
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
    MAP_LOAD_CHECK(open_selective_map(&work, &limits));
#else
#ifdef HC_RENDER_PROBE_COMBINED
    MAP_LOAD_CHECK(hc_saturn_disc_open(&map_file, combined_maps[combined_map].map));
#else
    MAP_LOAD_CHECK(hc_saturn_disc_open(&map_file, "WORLD.HCM"));
#endif
#ifdef HC_RENDER_PROBE_MAP
    HcStatus map_status = open_resident_map(&work, &limits);
    hc_saturn_disc_close(&map_file);
    if (map_status != HC_OK) return map_status;
#else
    HcMapEntry entry;
    MAP_LOAD_CHECK(hc_saturn_disc_read(&map_file, 0, HC_MAP_SECTOR_BYTES, &header));
    MAP_LOAD_CHECK(hc_map_index_size(header.data, header.used, &limits, &size));
    MAP_LOAD_CHECK(take_work_buffer(&work, size, &contents));
    MAP_LOAD_CHECK(hc_saturn_disc_read(&map_file, 0, size, &contents));
    MAP_LOAD_CHECK(hc_map_open(contents.data, contents.used, map_file.bytes, &limits, &map_bank));
    MAP_LOAD_CHECK(hc_map_find(&map_bank, HC_MAP_MATERIALS, 0, 0, &entry));
    MAP_LOAD_CHECK(take_work_buffer(&work, entry.bytes, &contents));
    MAP_LOAD_CHECK(hc_saturn_disc_read(&map_file, entry.offset, entry.bytes, &contents));
    MAP_LOAD_CHECK(hc_map_materials_open(&entry, contents.data, contents.used, &material_table));
    hc_saturn_disc_close(&map_file);
#endif
#endif

#ifdef HC_RENDER_PROBE_MAP
#ifdef HC_RENDER_PROBE_PVS_CACHE
    MAP_LOAD_CHECK(open_map_masks(&work));
#endif
    hc_render_boot_stage = 6;
#endif
#ifdef HC_RENDER_PROBE_COMBINED
    const HcHash *map_hash = &combined_maps[combined_map].hash;
    MAP_LOAD_CHECK(hc_saturn_disc_open(&patch_file, combined_maps[combined_map].patch));
#else
    const HcHash *map_hash = &stream_map_sha;
    MAP_LOAD_CHECK(hc_saturn_disc_open(&patch_file, "WORLD.HCR"));
#endif
    MAP_LOAD_CHECK(hc_saturn_disc_read(&patch_file, 0, HC_MAP_SECTOR_BYTES, &header));
    MAP_LOAD_CHECK(hc_render_patch_index_size(header.data, header.used, &size));
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
    if (high_contact_data && size <= high_contact_bytes - high_map_used) {
        contents = (HcBuffer){(uint8_t *)high_contact_data + high_map_used, size, 0};
        high_map_used += size;
    } else
#endif
    {
        MAP_LOAD_CHECK(take_work_buffer(&work, size, &contents));
    }
    MAP_LOAD_CHECK(hc_saturn_disc_read(&patch_file, 0, size, &contents));
    MAP_LOAD_CHECK(hc_render_patch_open(contents.data, contents.used, patch_file.bytes, &map_bank,
                                        map_hash, &patch_bank));
#ifdef HC_RENDER_PROBE_RESIDENT
    slots = patch_bank.patches;
#elif defined(HC_RENDER_PROBE_SELECTIVE_MAP)
#if defined(HC_RENDER_PROBE_VIEWMODELS) && defined(HC_RENDER_VIEWMODEL_RESERVE)
    MAP_LOAD_CHECK(selective_texture_budget(header, &slots));
#else
    slots = patch_bank.patches < 3072u ? patch_bank.patches : 3072u;
#endif
#endif
    cache_bytes = hc_saturn_patch_cache_workspace(&patch_bank, slots);
    if (!cache_bytes) return HC_CAPACITY;
    MAP_LOAD_CHECK(take_work_buffer(&work, cache_bytes, &contents));
#ifdef HC_RENDER_PROBE_RESIDENT
    size = patch_bank.file_bytes - patch_bank.index_bytes;
    uint8_t *payload;
#ifdef HC_RENDER_PROBE_MAP
    payload = jo_malloc(size);
    if (!payload || (uintptr_t)payload < JO_WORK_RAM_HIGH) {
        if (payload) jo_free(payload);
        return HC_CAPACITY;
    }
#else
    HcBuffer payload_work;
    MAP_LOAD_CHECK(take_work_buffer(&work, size, &payload_work));
    payload = payload_work.data;
#endif
    HcStatus status = read_contiguous_status(&patch_file, patch_bank.index_bytes, payload, size);
    patch_payload = payload;
    hc_saturn_disc_close(&patch_file);
    if (status == HC_OK)
        status = hc_saturn_patch_cache_open(&texture_cache, &patch_bank, resident_patch_read, &patch_bank,
                                            contents, slots, JO_3D_SINGLE_PLANE);
#ifdef HC_RENDER_PROBE_MAP
    hc_render_boot_stage = 7;
#endif
    if (status == HC_OK)
        status = hc_saturn_patch_cache_prefill(&texture_cache);
#ifdef HC_RENDER_PROBE_MAP
    jo_free(payload);
    patch_payload = NULL;
#endif
    if (status != HC_OK) return status;
#elif defined(HC_RENDER_PROBE_SELECTIVE_MAP)
    MAP_LOAD_CHECK(hc_saturn_patch_cache_open(&texture_cache, &patch_bank, selective_patch_read, &patch_bank,
                                             contents, slots, JO_3D_SINGLE_PLANE));
#else
    MAP_LOAD_CHECK(hc_saturn_patch_cache_open(&texture_cache, &patch_bank, hc_saturn_disc_read, &patch_file,
                                             contents, slots, JO_3D_SINGLE_PLANE));
#endif
    MAP_LOAD_CHECK(hc_saturn_scene_set_batch_resolver(hc_saturn_patch_bind_batch, &texture_cache));
#ifdef HC_RENDER_PROBE_MAP
    HcBuffer meshes_arena = {work, JO_WORK_RAM_LOW + 0x100000u - (uintptr_t)work, 0};
    HcSaturnMapRenderRequest request = map_request();
    hc_render_boot_stage = 8;
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
    size_t extra;
    MAP_LOAD_CHECK(post_mesh_bytes(&extra));
    if (extra > meshes_arena.capacity) return HC_CAPACITY;
    meshes_arena.capacity -= extra;
    if (high_contact_data)
        request.spill_bounds = (HcBuffer){(uint8_t *)high_contact_data + high_map_used,
                                         high_contact_bytes - high_map_used, 0};
#endif
    MAP_LOAD_CHECK(hc_saturn_map_prepare(&request, &meshes_arena, &prepared));
#ifdef HC_RENDER_PROBE_MUZZLE
#ifdef HC_RENDER_PROBE_COMBINED
    const HcMatchOptions *options = &interactive.game.session.launch.options;
    if (options->gun1 == HC_ASSAULT_RIFLE || options->gun1 == HC_PISTOL ||
        options->gun2 == HC_ASSAULT_RIFLE || options->gun2 == HC_PISTOL)
#endif
        MAP_LOAD_CHECK(hc_saturn_muzzle_open(active_views));
#endif
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
    high_map_used += prepared.spill_bounds_used;
    hc_stream_metrics_v2[3] = prepared.streamed_pages;
    if (!prepared.streamed_pages) hc_saturn_disc_close(&streamed_map.geometry_file);
    MAP_LOAD_CHECK(cache_high_map_data());
#endif
    hc_map_render_probe[0] = 0x48434d52;
    hc_map_render_probe[7] = unresolved;
    hc_map_render_probe[8] = (uintptr_t)work - JO_WORK_RAM_LOW + meshes_arena.used;
#if defined(HC_RENDER_PROBE_RETICLES) || defined(HC_RENDER_PROBE_RIFLE_DISPLAY) || defined(HC_RENDER_PROBE_PLAYER_HUD)
    uint8_t *reticle_cursor = work+meshes_arena.used;
#ifdef HC_RENDER_PROBE_RETICLES
    MAP_LOAD_CHECK(reserve_hud_blob(&reticle_cursor,"RETICLE.HUD",HC_SATURN_RETICLE_BYTES,&reticle_work));
#ifdef HC_RENDER_PROBE_AMMO
    MAP_LOAD_CHECK(reserve_hud_blob(&reticle_cursor,"AMMO.HUD",HC_SATURN_AMMO_HUD_BYTES,&ammo_work));
#endif
#endif
#ifdef HC_RENDER_PROBE_RIFLE_DISPLAY
#ifdef HC_RENDER_PROBE_RIFLE_COMPACT
    const size_t rifle_bytes = active_views == 1 ? HC_SATURN_RIFLE_DISPLAY_SOLO_BYTES : HC_SATURN_RIFLE_DISPLAY_SPLIT_BYTES;
    MAP_LOAD_CHECK(take_work_buffer(&reticle_cursor, rifle_bytes, &rifle_work));
#else
    MAP_LOAD_CHECK(reserve_hud_blob(&reticle_cursor,"RIFLE.HUD",HC_SATURN_RIFLE_DISPLAY_BYTES,&rifle_work));
#endif
#endif
#ifdef HC_RENDER_PROBE_PLAYER_HUD
    MAP_LOAD_CHECK(reserve_hud_blob(&reticle_cursor,"PLAYER.HUD",HC_SATURN_PLAYER_HUD_BYTES,&player_hud_work));
#endif
    hc_map_render_probe[8] = (uintptr_t)reticle_cursor - JO_WORK_RAM_LOW;
#endif
#ifdef HC_RENDER_PROBE_MATCH_AUDIO
#ifdef HC_SATURN_CHARGE_AUDIO
    /* Reuse the temporary load workspace after the other audio banks are resident. */
    uintptr_t charge_base = (JO_WORK_RAM_LOW+hc_map_render_probe[8]+3u)&~(uintptr_t)3u;
    if (active_views == 1)
        charge_work = (HcBuffer){(void *)charge_base,JO_WORK_RAM_LOW+0x100000u-charge_base,0};
#endif
    uintptr_t audio_base = ((uintptr_t)work+meshes_arena.used+31u)&~(uintptr_t)31u;
    uint8_t *audio_cursor = (uint8_t *)audio_base;
    size_t sound_bytes = MATCH_SOUND_MAP_BYTES+MATCH_SOUND_CLIP_BYTES;
    MAP_LOAD_CHECK(take_work_buffer(&audio_cursor,sound_bytes,&sound_work));
    if ((uintptr_t)audio_cursor - JO_WORK_RAM_LOW > hc_map_render_probe[8])
        hc_map_render_probe[8] = (uintptr_t)audio_cursor - JO_WORK_RAM_LOW;
#endif
#ifdef HC_RENDER_PROBE_VIEWMODELS
    work += meshes_arena.used;
    MAP_LOAD_CHECK(take_work_buffer(&work,HC_FP_SPRITE_INDEX_MAX,&viewmodel_index));
    const unsigned scratch_bytes = viewmodel_scratch_size();
    MAP_LOAD_CHECK(take_work_buffer(&work,scratch_bytes,&viewmodel_scratch));
    if ((uintptr_t)work - JO_WORK_RAM_LOW > hc_map_render_probe[8])
        hc_map_render_probe[8] = (uintptr_t)work - JO_WORK_RAM_LOW;
#endif
#ifdef HC_SATURN_MATCH_VOICE_STREAM
    uint8_t *announcer_cursor = (uint8_t *)((JO_WORK_RAM_LOW+hc_map_render_probe[8]+31u)&~(uintptr_t)31u);
    MAP_LOAD_CHECK(take_work_buffer(&announcer_cursor,HC_MATCH_ANNOUNCER_BLOCK_BYTES,&announcer_work));
    hc_map_render_probe[8] = (uintptr_t)announcer_cursor - JO_WORK_RAM_LOW;
#ifdef HC_SATURN_CHARGE_AUDIO
    if (active_views == 1)
        charge_work = (HcBuffer){announcer_cursor,JO_WORK_RAM_LOW+0x100000u-(uintptr_t)announcer_cursor,0};
#endif
#endif
#ifdef HC_RENDER_PROBE_RIFLE_COMPACT
    /* HUD selection runs after aliased boot reads. Keep its transient
       input outside the selected HUD and any persistent audio buffer. */
    uint8_t *rifle_scratch_cursor = reticle_cursor;
#if !defined(HC_RENDER_PROBE_MATCH_AUDIO) || defined(HC_SATURN_CHARGE_AUDIO) || defined(HC_SATURN_MATCH_VOICE_STREAM)
    rifle_scratch_cursor = (uint8_t *)(JO_WORK_RAM_LOW + hc_map_render_probe[8]);
#endif
    MAP_LOAD_CHECK(reserve_hud_blob(&rifle_scratch_cursor,"RIFLE.HUD",HC_SATURN_RIFLE_DISPLAY_BYTES,&rifle_boot_scratch));
#endif
#endif
    return HC_OK;
}

#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
volatile uint32_t hc_render_backing_fault[5];

static HcStatus check_patch_sector(uint32_t offset, const uint8_t *sector)
{
    MAP_LOAD_CHECK(hc_render_patch_validate_sector(&patch_bank, offset, sector, HC_MAP_SECTOR_BYTES));
    const uint32_t first = ((offset - patch_bank.index_bytes) / HC_MAP_SECTOR_BYTES) * HC_RENDER_PATCH_PER_SECTOR;
    for (uint32_t id = first; id < patch_bank.patches && id - first < HC_RENDER_PATCH_PER_SECTOR; ++id) {
        HcRenderPatch patch;
        hc_render_frame_phase = id + 1;
        MAP_LOAD_CHECK(hc_render_patch_at(&patch_bank, (uint16_t)id, &patch));
        MAP_LOAD_CHECK(hc_render_patch_validate(&patch, sector + patch.patch_offset, HC_RENDER_PATCH_BYTES));
    }
    return HC_OK;
}

static HcStatus validate_patch_backing(const uint8_t *payload, uint32_t start, uint32_t *bytes)
{
    for (uint32_t at = 0; at < *bytes; at += HC_MAP_SECTOR_BYTES) {
        const uint32_t offset = patch_bank.index_bytes + start + at;
        const uint8_t *sector = payload + at;
        HcStatus status = check_patch_sector(offset, sector);
        if (status == HC_OK) continue;
        if (status != HC_INTEGRITY) return status;
        /* Keep the verified prefix only. Independently reread the rejected
           sector before trusting the disc fallback or admitting the map. */
        HcBuffer bounce = {texture_cache.sector, HC_MAP_SECTOR_BYTES, 0};
        hc_render_backing_fault[0] = offset;
        hc_render_backing_fault[1] = (uintptr_t)sector;
        hc_render_backing_fault[2] = hc_map_crc32(sector, HC_MAP_SECTOR_BYTES);
        MAP_LOAD_CHECK(hc_saturn_disc_read(&patch_file, offset, HC_MAP_SECTOR_BYTES, &bounce));
        MAP_LOAD_CHECK(check_patch_sector(offset, bounce.data));
        hc_render_backing_fault[3] = hc_map_crc32(bounce.data, HC_MAP_SECTOR_BYTES);
        ++hc_render_backing_fault[4];
        *bytes = at;
        return HC_OK;
    }
    return HC_OK;
}

#ifdef HC_RENDER_PROBE_MATCH_AUDIO
static HcBuffer retired_sound_scratch(void)
{
    const HcBuffer persistent[] = {
#ifdef HC_RENDER_PROBE_VIEWMODELS
        viewmodel_scratch,
#endif
#ifdef HC_RENDER_PROBE_RETICLES
        reticle_work,
#ifdef HC_RENDER_PROBE_AMMO
        ammo_work,
#endif
#endif
#ifdef HC_RENDER_PROBE_RIFLE_DISPLAY
        rifle_work,
#endif
#ifdef HC_RENDER_PROBE_PLAYER_HUD
        player_hud_work,
#endif
        {0},
    };
    uintptr_t first = (uintptr_t)sound_work.data;
    const uintptr_t end = first + sound_work.capacity;
#ifdef HC_SATURN_CHARGE_AUDIO
    if (charge_audio.low_cache_bytes) return (HcBuffer){0};
#endif
    for (unsigned i = 0; i < sizeof(persistent) / sizeof(*persistent); ++i) {
        const uintptr_t last = (uintptr_t)persistent[i].data + persistent[i].capacity;
        if (last > first) first = last;
    }
    first = (first + 3u) & ~(uintptr_t)3u;
    return first < end ? (HcBuffer){(void *)first, end - first, 0} : (HcBuffer){0};
}
#endif

static HcStatus cache_remaining_patch_sectors(void)
{
    const uint32_t payload_bytes = patch_bank.file_bytes - patch_bank.index_bytes;
    hc_render_boot_stage = 16;
    MAP_LOAD_CHECK(validate_patch_backing(patch_payload, 0, &patch_high_bytes));
#ifndef HC_SATURN_CHARGE_AUDIO
    hc_render_boot_stage = 17;
    const uint32_t high_water = (hc_map_render_probe[8] + 3u) & ~3u;
    const uint32_t free_bytes = (0x100000u - high_water) & ~(HC_MAP_SECTOR_BYTES - 1u);
    const uint32_t remaining = payload_bytes - patch_high_bytes;
    patch_low_bytes = free_bytes < remaining ? free_bytes : remaining;
    if (patch_low_bytes) {
        patch_low_payload = (uint8_t *)(JO_WORK_RAM_LOW + high_water);
        MAP_LOAD_CHECK(read_contiguous_status(&patch_file, patch_bank.index_bytes + patch_high_bytes,
                                             patch_low_payload, patch_low_bytes));
        MAP_LOAD_CHECK(validate_patch_backing(patch_low_payload, patch_high_bytes, &patch_low_bytes));
        hc_map_render_probe[8] = high_water + patch_low_bytes;
    }
#endif
#ifdef HC_RENDER_PROBE_MATCH_AUDIO
    /* Match/voice PCM now resides in SCSP. The active stream has its own
       independent workspace. Keep both CD windows outside every HUD asset. */
    HcBuffer retired = retired_sound_scratch();
    if (!patch_read_ahead.data && patch_high_bytes + patch_low_bytes < payload_bytes &&
        retired.capacity >= PATCH_READAHEAD_BYTES) {
        retired.capacity -= PATCH_READAHEAD_BYTES;
        patch_read_ahead = (HcBuffer){(uint8_t *)retired.data + retired.capacity, PATCH_READAHEAD_BYTES, 0};
    }
    if (!geometry_cache.data && geometry_projection_end && retired.capacity >= 8192u) {
        const uint32_t cap = retired.capacity >= 32768u ? 32768u :
            retired.capacity & ~(HC_MAP_SECTOR_BYTES - 1u);
        geometry_cache = (HcBuffer){retired.data, cap, 0};
    }
#endif
    if (patch_high_bytes + patch_low_bytes == payload_bytes) {
        hc_saturn_disc_close(&patch_file);
        if (texture_cache.slots == patch_bank.patches)
            MAP_LOAD_CHECK(hc_saturn_patch_cache_prefill(&texture_cache));
    }
#if defined(HC_RENDER_PROBE_STATIC_VIEW) && !defined(HC_RENDER_WORLD_CLIP)
    if (texture_cache.resident && active_views > 1) {
        /* Prefill has retired the disc reader and its low RAM backing. */
        uintptr_t first = patch_low_bytes ? (uintptr_t)patch_low_payload :
            JO_WORK_RAM_LOW + ((hc_map_render_probe[8] + 3u) & ~3u);
        size_t available = JO_WORK_RAM_LOW + 0x100000u - first;
        const size_t minimum_per_view = 48u << 10;
        if (available > active_views * minimum_per_view) {
            HcBuffer expanded = {(void *)first, available - active_views * minimum_per_view, 0};
            hc_render_mesh_expand[0] = hc_saturn_map_expand(&prepared, &expanded);
            hc_render_mesh_expand[1] = expanded.used;
            first += expanded.used;
            available -= expanded.used;
        }
        const size_t per_view = (available / active_views) & ~(size_t)3u;
        if (per_view >= 32768u) {
            for (unsigned view = 0; view < active_views; ++view)
                static_world_views[view].commands = (HcBuffer){(void *)(first + view * per_view), per_view, 0};
            hc_render_static_view[0] = per_view * active_views;
        }
    }
#ifdef HC_RENDER_PROBE_MATCH_AUDIO
    else if (active_views > 1 && !prepared.streamed_pages && retired.capacity >= 32768u) {
        /* Preserve the live patch read-ahead and every persistent HUD bank. */
        static_world_views[1].commands = retired;
        hc_render_static_view[0] = retired.capacity;
    }
#endif
#endif
    hc_render_frame_phase = 0;
    hc_render_boot_stage = 15;
    return HC_OK;
}

#ifdef HC_RENDER_PROBE_COMBINED
static void close_selective_map(void)
{
    hc_saturn_disc_close(&patch_file);
    hc_saturn_runtime_map_close(&streamed_map);
    if (patch_payload && !patch_in_expansion) jo_free((void *)patch_payload);
    if (geometry_cache_owned) jo_free(geometry_cache_owned);
    if (high_contact_data) jo_free(high_contact_data);
    patch_payload = NULL;
    patch_in_expansion = false;
    map_expansion = (HcBuffer){0};
    patch_low_payload = NULL;
    patch_high_bytes = patch_low_bytes = 0;
    patch_read_ahead = (HcBuffer){0};
    patch_read_ahead_offset = 0;
    geometry_cache = (HcBuffer){0};
    geometry_cache_resident = false;
    geometry_cache_offset = 0;
    geometry_projection_end = 0;
    geometry_cache_owned = NULL;
    high_contact_data = NULL;
    high_contact_bytes = 0;
    high_map_used = 0;
    deferred_pad_count = 0;
    deferred_pad_head = 0;
    deferred_pad_frames = 0;
    deferred_sink = false;
}
#endif
#endif
#undef MAP_LOAD_CHECK
#endif

#ifdef HC_RENDER_PROBE_INTERACTIVE
#ifdef HC_RENDER_PROBE_TRACERS
static void observe_tracers(const HcMatch *match, const HcMatchEvents *events)
{
    if (hc_live_tracers[1] == match->tick) return;
    hc_live_tracers[1] = match->tick;
    unsigned int began = 0;
    for (unsigned int i = 0; i < HC_MATCH_PROJECTILES; ++i) {
        const HcMatchProjectile *p = &match->projectiles[i];
        if (!p->trace_segment || p->weapon != HC_ASSAULT_RIFLE || p->owner >= HC_HUMANS) continue;
        volatile uint32_t *out = hc_live_tracers + 2 + 4*p->owner;
        ++out[2];
        if (!p->active) ++out[3];
        for (unsigned int j = 0; j < events->count; ++j) {
            const HcMatchEvent *event = &events->items[j];
            if (event->kind == HC_MATCH_FIRED && event->actor == p->owner && event->weapon == p->weapon &&
                event->position.x == p->trace_start.x && event->position.y == p->trace_start.y &&
                event->position.z == p->trace_start.z) began |= 1u << p->owner;
        }
    }
    for (unsigned int j = 0; j < events->count; ++j) {
        const HcMatchEvent *event = &events->items[j];
        if (event->kind != HC_MATCH_FIRED || event->weapon != HC_ASSAULT_RIFLE || event->actor >= HC_HUMANS) continue;
        volatile uint32_t *out = hc_live_tracers + 2 + 4*event->actor;
        if (out[0] < 32 && (began & (1u << event->actor))) out[1] |= UINT32_C(1) << out[0];
        ++out[0];
    }
}
#endif

#ifdef HC_SATURN_WEAPON_VENT
enum { VENT_TRACE_PULSES = 128, VENT_TRACE_EDGES = 16 };
volatile uint32_t hc_vent_trace[HC_VIEWS][1+VENT_TRACE_PULSES];
volatile uint32_t hc_vent_edges[HC_VIEWS][1+VENT_TRACE_EDGES];
#endif

static void observe_match(const HcCapturedPads *pads)
{
    static HcMatchEvent storage[HC_MATCH_EVENT_CAPACITY];
    HcMatchEvents events = {storage, HC_MATCH_EVENT_CAPACITY, 0};
    HcStatus status = hc_saturn_match_driver_observe(&interactive,pads,&events);
    if (status != HC_OK) {
#ifdef HC_RENDER_PROBE_MAP
        hc_render_frame_phase = 7;
#endif
        stop(status);
    }
    const HcMatch *match = &interactive.game.match;
#ifdef HC_RENDER_PROBE_WEAPON_IMPACTS
    hc_saturn_weapon_impacts_record(hc_render_map_index,match->tick,&events);
#endif
#ifdef HC_RENDER_PROBE_TRACERS
#if defined(HC_RENDER_PROBE_TRACER_VISUAL) && !defined(HC_RENDER_PROBE_TRACER_CONTROL)
    if (hc_live_tracers[1] != match->tick) {
        for (unsigned i = 0; i < HC_MATCH_PROJECTILES; ++i) {
            const HcMatchProjectile *p = &match->projectiles[i];
            if (p->trace_segment && p->weapon == HC_ASSAULT_RIFLE && p->owner < HC_ACTORS) {
                tracer_paths[p->owner] = (HcSaturnTracerPath){p->trace_start,p->position,p->velocity};
                tracer_pending |= 1u << p->owner;
            }
        }
    }
#endif
    observe_tracers(match,&events);
#endif
#ifdef HC_RENDER_PROBE_MATCH_AUDIO
    hc_live_match_audio[3] = weapon_audio.replaced;
    hc_live_match_audio[4] = weapon_audio.missing;
    hc_live_match_audio[5] = grenade_audio.launched;
    hc_live_match_audio[6] = grenade_audio.contacted;
    hc_live_match_audio[7] = grenade_audio.detonated;
    hc_live_match_audio[8] = grenade_audio.deferred;
    hc_live_match_audio[9] = match->tick;
#ifdef HC_SATURN_MATCH_VOICE
    for (unsigned i = 0; i < HC_RESIDENT_MATCH_VOICE_COUNT; ++i) {
        hc_live_match_voice[2+HC_RESIDENT_MATCH_VOICE_COUNT+i] = voice_audio.last_tick[i];
        hc_live_match_voice[i] = voice_audio.started[i];
    }
    hc_live_match_voice[HC_RESIDENT_MATCH_VOICE_COUNT] = voice_audio.busy;
    hc_live_match_voice[HC_RESIDENT_MATCH_VOICE_COUNT+1] = voice_audio.unavailable;
#ifdef HC_SATURN_MATCH_VOICE_STREAM
    hc_live_announcer[0] = voice_audio.stream_started;
    hc_live_announcer[1] = voice_audio.stream_finished;
    hc_live_announcer[2] = voice_audio.stream_refills;
    hc_live_announcer[3] = voice_audio.stream_failures;
    hc_live_announcer[4] = voice_audio.stream_count;
    hc_live_announcer[5] = voice_audio.stream_max_service_gap;
    hc_live_announcer[6] = voice_audio.stream_max_refill;
    hc_live_announcer[7] = voice_audio.stream_min_headroom;
    hc_live_announcer[8] = voice_audio.stream_last_fault;
    hc_live_announcer[9] = voice_audio.stream_next_block;
#endif
#endif
#ifdef HC_SATURN_CHARGE_AUDIO
    hc_live_charge_audio[0] = charge_audio.started;
    hc_live_charge_audio[1] = charge_audio.stopped;
    hc_live_charge_audio[2] = charge_audio.refills;
    hc_live_charge_audio[3] = charge_audio.underruns;
    hc_live_charge_audio[4] = charge_audio.fault;
    hc_live_charge_audio[5] = charge_audio.loop_refills;
    hc_live_thermal_audio[0] = charge_audio.thermal_finished;
    hc_live_thermal_audio[1] = charge_audio.thermal_replaced;
    for (unsigned actor = 0; actor < HC_ACTORS; ++actor) {
        hc_live_thermal_audio[2+2*actor] = charge_audio.thermal_started[actor][0];
        hc_live_thermal_audio[3+2*actor] = charge_audio.thermal_started[actor][1];
        hc_live_charge_audio[6+3*actor] = charge_audio.voices[actor].active;
        hc_live_charge_audio[7+3*actor] = charge_audio.voices[actor].fading;
        hc_live_charge_audio[8+3*actor] = charge_audio.voices[actor].volume;
    }
#endif
    for (unsigned int actor = 0; actor < active_views; ++actor) {
#ifdef HC_RENDER_PROBE_PLASMA
        const uint32_t charged = weapon_audio.plasma_charged[actor];
        hc_live_match_audio[10+2*actor] = weapon_audio.fired[actor][HC_PLASMA_PISTOL] - charged;
        hc_live_match_audio[11+2*actor] = charged;
#else
        hc_live_match_audio[10+2*actor] = weapon_audio.fired[actor][HC_ASSAULT_RIFLE];
        hc_live_match_audio[11+2*actor] = weapon_audio.fired[actor][HC_PISTOL];
#endif
    }
#endif
#if defined(HC_RENDER_PROBE_SANDBOX_CYCLE) || defined(HC_RENDER_PROBE_COMBINED)
    const HcMatchActor *local = &match->actors[0];
    const HcMatchWeapon *active = &local->weapons[local->active_weapon];
    hc_live_radial[0] = interactive.game.session.phase;
    hc_live_radial[1] = active->id;
    hc_live_radial[2] = active->loaded;
    hc_live_radial[3] = active->reserve;
    hc_live_radial[4] = match->tick;
#endif
    hc_interactive_match_probe[MATCH_EXPORT_TICK] = match->tick;
    hc_interactive_match_probe[MATCH_EXPORT_PHASE] = interactive.game.session.phase;
    for (unsigned int i = 0; i < active_views; ++i) {
        const HcMatchActor *actor = &match->actors[i];
        volatile uint32_t *out = hc_interactive_match_probe + MATCH_EXPORT_ACTORS + i*MATCH_ACTOR_WORDS;
        out[0] = (uint32_t)actor->position.x;
        out[1] = (uint32_t)actor->position.y;
        out[2] = (uint32_t)actor->position.z;
        out[3] = actor->yaw;
        out[4] = (uint32_t)(int32_t)actor->pitch;
    }
    for (size_t i = 0; i < events.count; ++i) {
        const HcMatchEvent *event = &events.items[i];
        if (event->actor >= active_views) continue;
        volatile uint32_t *out = hc_interactive_match_probe + MATCH_EXPORT_ACTORS + event->actor*MATCH_ACTOR_WORDS;
#ifdef HC_RENDER_PROBE_PLASMA
        if (event->kind == HC_MATCH_SPAWNED || event->kind == HC_MATCH_WEAPON_SELECTED)
            plasma_pose[event->actor] = HC_FP_IDLE;
        if (event->weapon == HC_PLASMA_PISTOL) {
            if (event->kind == HC_MATCH_FIRED && event->effect_variant)
                plasma_pose[event->actor] = HC_FP_SECONDARY_FIRE;
            if (event->kind == HC_MATCH_WEAPON_OVERHEATED && event->weapon_presented &&
                plasma_pose[event->actor] != HC_FP_SECONDARY_FIRE)
                plasma_pose[event->actor] = event->effect_variant ? HC_FP_OVERHEATED_RECOIL : HC_FP_OVERHEATING;
            if (event->kind == HC_MATCH_WEAPON_RECOVERED && event->weapon_presented)
                plasma_pose[event->actor] = HC_FP_OVERHEATED_EXIT;
#ifdef HC_SATURN_WEAPON_VENT
            if (event->kind == HC_MATCH_WEAPON_OVERHEATED || event->kind == HC_MATCH_WEAPON_RECOVERED) {
                volatile uint32_t *out = hc_vent_edges[event->actor];
                const uint32_t count = out[0];
                if (count < VENT_TRACE_EDGES)
                    out[1+count] = (match->tick<<1) | (event->kind == HC_MATCH_WEAPON_OVERHEATED);
                out[0] = count+1;
            }
#endif
        }
#endif
        if (event->kind == HC_MATCH_FIRED) {
            ++out[5];
#ifdef HC_RENDER_PROBE_VIEWMODELS
            fired_weapon[event->actor] = event->weapon;
            fired_generation[event->actor] = match->actors[event->actor].generation;
#ifdef HC_RENDER_PROBE_MUZZLE
            hc_saturn_muzzle_record(event->actor,event->weapon,match->tick,fired_generation[event->actor]);
#endif
#endif
        }
#ifdef HC_RENDER_PROBE_VIEWMODELS
        if (event->kind == HC_MATCH_WEAPON_SELECTED || event->kind == HC_MATCH_SPAWNED) {
            fired_weapon[event->actor] = HC_MATCH_NO_SLOT;
#ifdef HC_RENDER_PROBE_MUZZLE
            hc_saturn_muzzle_reset(event->actor);
#endif
        }
#endif
        if (event->kind == HC_MATCH_GRENADE_THROWN) ++out[6];
        if (event->kind == HC_MATCH_GRENADE_DETONATED) ++out[7];
    }
}
#endif

static HcStatus consume_input(void)
{
    HcCapturedPads pads;
    HcCaptureStats stats;
    HcStatus producer, status;
    unsigned int consumed = 0;
    HcStatus input_status = hc_saturn_pad_capture_status(&stats, &producer);
    if (input_status != HC_OK) return input_status;
#ifdef HC_RENDER_PROBE_MAP
    if (producer != HC_OK) hc_render_frame_phase = 6;
#endif
    if (producer != HC_OK) return producer;
    if (stats.loss_latched)
        return HC_INTEGRITY;
#ifdef HC_RENDER_PROBE_INTERACTIVE
    hc_interactive_match_probe[MATCH_EXPORT_PAD_PEAK] = stats.high_water;
#endif
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
    if (deferred_sink) {
        const unsigned count = deferred_input_count();
        for (unsigned i = 0; i < count; ++i) {
            if (!take_deferred_input(&pads)) return HC_INTEGRITY;
            observe_match(&pads);
        }
        return HC_OK;
    }
    for (unsigned i = deferred_input_count(); i; --i) {
        if (!take_deferred_input(&pads)) return HC_INTEGRITY;
        observe_match(&pads);
    }
#endif
    while (consumed < HC_CAPTURE_FRAMES) {
        status = hc_saturn_pad_capture_take(&pads);
        if (status == HC_NOT_READY)
            return HC_OK;
        if (status != HC_OK) return status;
#ifdef HC_RENDER_PROBE_INTERACTIVE
        observe_match(&pads);
#else
        require(hc_diag_input_apply(&input, &pads, &input_frame));
        if (input_frame.actions[0].look_x) {
            yaw += (int32_t)input_frame.actions[0].look_x * 64 / 32767;
            ++turn_observations;
        }
#ifdef HC_RENDER_PROBE_DUAL_TURN
        if (input_frame.actions[1].look_x) {
            second_yaw += (int32_t)input_frame.actions[1].look_x * 64 / 32767;
            ++second_observations;
        }
#endif
#endif
        ++consumed;
    }
    return HC_OK;
}

#ifdef HC_RENDER_PROBE_EFFECTS
static HcEffectRect effect_clip(const jo_vdp1_window *window)
{
    return (HcEffectRect){window->left, window->top,
                          window->right - window->left + 1, window->bottom - window->top + 1};
}

#ifdef HC_RENDER_PROBE_EFFECTS_LIVE
static void load_match_data(HcSaturnRuntimeMap *out)
{
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
    *out = streamed_map;
#else
    static HcMatchSpawn spawns[128];
    HcMapEntry entry;
    HcMapTable table;
    *out = (HcSaturnRuntimeMap){0};
    out->bank = map_bank;
    out->collision = map_collision;
    const uint8_t *data = map_section(HC_MAP_CONTACT_MATERIALS, &entry);
    require(hc_collision_materials_open(data, entry.bytes, &out->contact_materials));
    if (out->contact_materials.plane_count != map_collision.plane_count ||
        out->contact_materials.leaf_count != map_collision.leaf_count) stop(HC_INTEGRITY);
    data = map_section(HC_MAP_SPAWNS, &entry);
    require(hc_map_spawns_open(&entry, data, entry.bytes, &table));
    out->source_spawns = table;
    for (uint32_t i = 0; i < table.count; ++i) {
        HcMapSpawn spawn;
        require(hc_map_spawn_at(&table, i, &spawn));
        if (!(spawn.flags & HC_MAP_SPAWN_SLAYER)) continue;
        if (out->spawn_count == sizeof(spawns)/sizeof(*spawns)) stop(HC_CAPACITY);
        spawns[out->spawn_count++] = (HcMatchSpawn){{spawn.position[0],spawn.position[1],spawn.position[2]},
                                                  spawn.source_index,spawn.yaw};
    }
#ifdef HC_RENDER_PROBE_ACTOR_FRAMING
    /* This replay starts from two authored sites on the same side of the creek. */
    const uint32_t framing[] = {1,67};
    for (unsigned int slot = 0; slot < HC_HUMANS; ++slot) {
        uint32_t at = slot;
        while (at < out->spawn_count && spawns[at].source_index != framing[slot]) ++at;
        if (at == out->spawn_count) stop(HC_INTEGRITY);
        HcMatchSpawn selected = spawns[at];
        spawns[at] = spawns[slot];
        spawns[slot] = selected;
    }
#endif
    out->spawns = spawns;
#ifdef HC_RENDER_PROBE_INTERACTIVE
    static HcMapTeleporter teleporters[HC_SATURN_PORTAL_LANDINGS];
    data = map_section(HC_MAP_PICKUPS, &entry);
    require(hc_map_pickups_open(&entry, data, entry.bytes, &out->pickups));
    data = map_section(HC_MAP_NETGAME_FLAGS, &entry);
    require(hc_map_flags_open(&entry, data, entry.bytes, &table));
    HcStatus ctf = hc_map_ctf_bases(&table, out->ctf_bases);
    if (ctf == HC_OK) out->ctf_available = 1;
    else if (ctf != HC_MISSING_SOURCE) stop(ctf);
    require(hc_map_teleporters(&table, teleporters, HC_SATURN_PORTAL_LANDINGS, &out->teleporter_count));
    out->teleporters = teleporters;
    HcStatus ladder = hc_map_find(&map_bank, HC_MAP_LADDERS, 0, 0, &entry);
    if (ladder == HC_OK)
        require(hc_map_ladders_open(&entry, map_payload + entry.offset, entry.bytes, &out->ladders));
    else if (ladder != HC_MISSING_SOURCE)
        stop(ladder);
#endif
#endif
}

#ifndef HC_RENDER_PROBE_INTERACTIVE
static void pick_replay_eyes(unsigned int type, HcCollisionPoint focus, HcSweepScratch *scratch)
{
    enum { ONE = 65536 };
    static const int8_t offsets[][2] = {{-3,0},{0,3},{3,0},{0,-3},{-2,2},{2,2},{2,-2},{-2,-2}};
    unsigned int count = 0;
    HcCollisionPoint aim = focus;
    aim.z += ONE/8;
    for (unsigned int i = 0; i < sizeof(offsets)/sizeof(*offsets) && count < HC_RENDER_PROBE_VIEWS; ++i) {
        HcCollisionPoint eye = {focus.x + offsets[i][0]*ONE, focus.y + offsets[i][1]*ONE, focus.z+ONE};
        HcSweepHit ray;
        require(hc_collision_sweep(&map_collision, eye, aim, (HcSweepBody){0,0}, scratch, &ray));
        if (!ray.hit) live_eyes[type][count++] = eye;
    }
    if (count != HC_RENDER_PROBE_VIEWS) stop(HC_NOT_READY);
}

static HcMatch replay_match;
static HcMatchConfig replay_config;
static HcMatchEvent replay_events[HC_MATCH_EVENT_CAPACITY];

static void begin_replay_throw(unsigned int type, HcGrenadeVfx *visual)
{
    require(hc_grenade_vfx_init(visual, effect_lifetimes));
    require(hc_match_begin(&replay_match, &replay_config));
    replay_match.actors[0].selected_grenade = (uint8_t)type;
    replay_match.actors[0].grenades[type] = 1;
    replay_match.actors[0].pitch = -14000;
}

static void step_replay_throw(HcGrenadeVfx *visual)
{
    HcMatchEvents events = {replay_events, HC_MATCH_EVENT_CAPACITY, 0};
    HcActions input[HC_ACTORS] = {{0}};
    if (!replay_match.tick)
        input[0].pressed = input[0].held = HC_ACTION_BIT(HC_THROW_GRENADE);
    require(hc_match_tick(&replay_match, input, &events));
    require(hc_grenade_vfx_commit(visual, replay_match.tick, &events));
}

static void run_grenade_replay(void)
{
    static HcSweepInterval intervals[256];
    static HcSweepScratch scratch = {intervals, 256, 32768};
    static HcSaturnRuntimeMap gameplay_map;
    load_match_data(&gameplay_map);
    replay_config = (HcMatchConfig){
        .rules = hc_gameplay_rules, .spawns = gameplay_map.spawns, .spawn_count = gameplay_map.spawn_count,
        .collision = &map_collision, .collision_scratch = &scratch,
        .roster = {1,0,HC_GAMEPLAY}, .time_limit_ticks = 300, .score_limit = 10,
        .weapon_primary = HC_ASSAULT_RIFLE, .weapon_secondary = HC_PISTOL,
        .contact_materials = &gameplay_map.contact_materials
    };
    for (unsigned int type = 0; type < HC_GRENADES; ++type) {
        HcGrenadeVfx visual;
        begin_replay_throw(type, &visual);
        for (unsigned int tick = 0; tick < 200 && !visual.count; ++tick)
            step_replay_throw(&visual);
        if (visual.count != 1 || visual.flashes[0].grenade != type) stop(HC_INTEGRITY);
        live_flashes[type] = visual.flashes[0];
        const HcCollisionPoint point = live_flashes[type].position;
        if (point.x < -INT32_MAX/16 || point.x > INT32_MAX/16 || point.y < -INT32_MAX/16 ||
            point.y > INT32_MAX/16 || point.z < -INT32_MAX/16 || point.z > INT32_MAX/16) stop(HC_CAPACITY);
        pick_replay_eyes(type, point, &scratch);
        hc_live_effect_probe[type*4] = live_flashes[type].born;
        hc_live_effect_probe[type*4+1] = (uint32_t)live_flashes[type].position.x;
        hc_live_effect_probe[type*4+2] = (uint32_t)live_flashes[type].position.y;
        hc_live_effect_probe[type*4+3] = (uint32_t)live_flashes[type].position.z;
    }
}
#else
#ifdef HC_RENDER_PROBE_MATCH_AUDIO
static HcStatus open_match_audio(const HcSaturnRuntimeMap *map, const HcMatchConfig *config,
                                 uint16_t weapons)
{
    HcSaturnDiscFile file = {0};
    HcGameSfxMap sound_map;
    const bool expanded = (weapons & (1u << HC_SHOTGUN)) != 0;
    const uint32_t voice_begin = expanded ? HC_SATURN_EXPANDED_VOICE_PCM_BEGIN : HC_SATURN_PORTAL_PCM_BEGIN;
    HcStatus status = hc_saturn_disc_open(&file,"MATCHSFX.HCA");
    if (status == HC_OK)
        status = hc_saturn_sfx_read_map(&file,map->bank.map_index,
            (HcBuffer){sound_work.data,MATCH_SOUND_MAP_BYTES,0},&sound_map);
#ifdef HC_RENDER_PROBE_SHOTGUN
    hc_live_match_audio[10] = status;
#endif
    if (status == HC_OK) {
        const HcSaturnSfxPlayer source = {.map = &sound_map,.read = hc_saturn_sfx_disc_read,.context = &file,
            .scratch = (uint8_t *)sound_work.data+MATCH_SOUND_MAP_BYTES,.scratch_bytes = MATCH_SOUND_CLIP_BYTES,
            .sound_offset = HC_SATURN_GAME_PCM_BEGIN};
        const HcGrenadePhysics *physics = config->rules->grenade_physics;
        const uint64_t material_mask = hc_collision_materials_mask(&map->contact_materials) |
            (UINT64_C(1) << physics->body_material) | (UINT64_C(1) << physics->shield_material);
        status = hc_saturn_weapon_audio_prepare(&weapon_audio,&source,weapons);
#ifdef HC_RENDER_PROBE_SHOTGUN
        hc_live_match_audio[11] = status;
        hc_live_match_audio[12] = weapon_audio.resident_bytes;
#endif
        if (status == HC_OK) {
            uint32_t grenade_begin = HC_SATURN_GAME_PCM_BEGIN + weapon_audio.resident_bytes;
#ifdef HC_SATURN_CHARGE_AUDIO
            uint32_t charge_begin = grenade_begin;
            grenade_begin += HC_CHARGE_RESIDENT_BYTES;
#endif
            if (grenade_begin < HC_SATURN_MATCH_GRENADE_PCM_BEGIN) grenade_begin = HC_SATURN_MATCH_GRENADE_PCM_BEGIN;
            if (status == HC_OK)
                status = hc_saturn_grenade_audio_prepare_range(&grenade_audio,&source,material_mask,grenade_begin,voice_begin);
#ifdef HC_RENDER_PROBE_SHOTGUN
            hc_live_match_audio[13] = status;
#endif
#ifdef HC_SATURN_CHARGE_AUDIO
            if (status == HC_OK) status = hc_saturn_charge_audio_open(&charge_audio,&source,&weapon_audio,charge_begin,charge_work);
            if (status == HC_OK && charge_audio.low_cache_bytes) {
                uint32_t used = (uintptr_t)charge_work.data-JO_WORK_RAM_LOW+charge_audio.low_cache_bytes;
                if (used > hc_map_render_probe[8]) hc_map_render_probe[8] = used;
            }
#endif
        }
    }
    hc_saturn_disc_close(&file);
#ifdef HC_SATURN_MATCH_VOICE
    if (status == HC_OK) {
#ifdef HC_SATURN_MATCH_VOICE_STREAM
        status = hc_saturn_match_voice_open_stream(&voice_audio,map->bank.map_index,sound_work,announcer_work,
                                                    voice_begin,HC_SATURN_THERMAL_PCM_BEGIN);
#else
        const uint32_t voice_end = expanded ? HC_SATURN_PCM_END : HC_SATURN_MENU_PCM_BEGIN;
        status = hc_saturn_match_voice_open_range(&voice_audio,map->bank.map_index,sound_work,voice_begin,voice_end);
#endif
    }
#endif
    if (status != HC_OK) {
#ifdef HC_SATURN_CHARGE_AUDIO
        hc_saturn_charge_audio_close(&charge_audio);
#endif
        hc_saturn_weapon_audio_stop(&weapon_audio);
        hc_saturn_grenade_audio_stop(&grenade_audio);
        return status;
    }
    interactive.game.weapon_audio = &weapon_audio;
    interactive.game.grenade_audio = &grenade_audio;
#ifdef HC_SATURN_MATCH_VOICE
    interactive.game.voice_audio = &voice_audio;
#endif
#ifdef HC_SATURN_CHARGE_AUDIO
    interactive.game.charge_audio = &charge_audio;
#endif
    hc_live_match_audio[0] = UINT32_C(0x48434d41);
    hc_live_match_audio[1] = weapon_audio.resident_bytes;
    hc_live_match_audio[2] = grenade_audio.resident_bytes;
    return HC_OK;
}
#endif

#ifdef HC_SATURN_WEAPON_VENT
#include "overheat_clock.h"

static void record_vent_pulses(void *context, const HcMatch *match, const HcVentBatch *batch)
{
    (void)context;
    for (unsigned i = 0; i < batch->count; ++i) {
        const HcVentPulse *pulse = &batch->pulses[i];
#ifdef HC_RENDER_PROBE_VENT_SPANS
        hc_saturn_plasma_vent_record(match,pulse);
#endif
        if (pulse->actor >= HC_VIEWS || pulse->weapon != HC_PLASMA_PISTOL) continue;
        volatile uint32_t *out = hc_vent_trace[pulse->actor];
        const uint32_t count = out[0];
        if (count < VENT_TRACE_PULSES)
            out[1+count] = (match->tick<<2) | (pulse->slot<<1) | pulse->half_tick;
        out[0] = count+1;
    }
}
#endif

static HcStatus open_interactive_match(void)
{
    static HcSaturnRuntimeMap gameplay_map;
    static HcSweepInterval intervals[256];
    static HcSweepScratch scratch = {intervals, 256, 32768};
    hc_render_boot_stage = 9;
    load_match_data(&gameplay_map);
#ifdef HC_RENDER_PROBE_COMBINED
    hc_render_boot_stage = 10;
    interactive.field_ready = 0;
    const HcMatchOptions *options = &interactive.game.session.launch.options;
    const uint16_t practice_weapons = (1u << HC_ASSAULT_RIFLE) | (1u << HC_PISTOL);
    interactive.game.test_weapon_mask = options->roster.humans == 1 && options->radial_solo_diagnostic &&
        (options->gun1 == HC_ASSAULT_RIFLE || options->gun1 == HC_PISTOL) ? practice_weapons : 0;
    HcStatus status = hc_saturn_match_driver_load(&interactive, &gameplay_map, hc_gameplay_rules, &scratch,
                effect_lifetimes, interactive.game.session.launch.generation, 0, 0);
    if (status != HC_OK) return status;
#else
    const HcCalibrationPolicy policy = {12,3,3600,6,2,2,24,32,512,64,128};
    HcProfile profiles[HC_HUMANS] = {{.name = "PLAYER ONE",.color = 2}, {.name = "PLAYER TWO",.color = 3}};
    for (unsigned int i = 0; i < HC_HUMANS; ++i)
        require(hc_input_make_profile(HC_PRESET_3D_PRECISION,&profiles[i].controls));
    hc_render_boot_stage = 10;
    require(hc_saturn_match_driver_open(&interactive,&gameplay_map,hc_gameplay_rules,&scratch,profiles,&policy,
            (HcRoster){HC_RENDER_PROBE_VIEWS,0,HC_GAMEPLAY},effect_lifetimes,
#ifdef HC_RENDER_PROBE_PLASMA
            true,
#else
            false,
#endif
#ifdef HC_RENDER_PROBE_SANDBOX_CYCLE
            (1u<<HC_ASSAULT_RIFLE)|(1u<<HC_PISTOL),
#else
            0,
#endif
#ifdef HC_RENDER_PROBE_SHOTGUN
            HC_SHOTGUN, -1
#else
            HC_ASSAULT_RIFLE, HC_PISTOL
#endif
            ));
#endif
    hc_render_boot_stage = 11;
#ifdef HC_RENDER_PROBE_WEAPON_IMPACTS
    hc_saturn_weapon_impacts_reset();
#endif
#if defined(HC_RENDER_PROBE_ACTORS) || defined(HC_RENDER_PROBE_VIEWMODELS) || defined(HC_RENDER_PROBE_RETICLES) || defined(HC_RENDER_PROBE_RIFLE_DISPLAY) || defined(HC_RENDER_PROBE_PLAYER_HUD)
    const HcEdition edition = (HcEdition)gameplay_map.bank.edition;
#endif
    for (unsigned i = 0; i < HC_GRENADES; ++i)
        hc_live_initial_grenades[i] = interactive.game.match.config.rules->grenades[i].initial;
#ifdef HC_SATURN_WEAPON_VENT
    interactive.game.vent_periods = hc_vent_periods;
    interactive.game.vent_emit = record_vent_pulses;
#endif
#ifdef HC_RENDER_PROBE_ACTORS
    static uint32_t actor_scratch[3*1024];
#ifdef HC_RENDER_PROBE_CTF_FLAGS
    if (interactive.game.match.config.mode == HC_GAME_CTF) {
        HcStatus flag_status = hc_saturn_ctf_flags_open(&ctf_flags,edition,
            (HcBuffer){actor_scratch,sizeof(actor_scratch),0});
        if (flag_status != HC_OK) return flag_status;
        for (unsigned i = 0; i < 2+HC_VIEWS; ++i) hc_ctf_flag_probe[i] = 0;
        for (unsigned i = 0; i < HC_CTF_TEAMS; ++i)
            hc_ctf_flag_probe[i] = ctf_flags.sprites[i].address;
    }
#endif
    HcStatus actor_status = hc_saturn_actors_open(&actors,edition,&interactive.game.session,&interactive.game.match,
                                 (HcBuffer){actor_scratch,sizeof(actor_scratch),0});
    if (actor_status != HC_OK) return actor_status;
    hc_actor_layer_probe[0] = actors.address[0];
    hc_actor_layer_probe[1] = actors.address[1];
#endif
#if defined(HC_RENDER_PROBE_VIEWMODELS) || defined(HC_RENDER_PROBE_MATCH_AUDIO)
    const HcMatchConfig *config = &interactive.game.match.config;
    uint16_t weapons = 1u << config->weapon_primary;
    if (config->weapon_secondary >= 0) weapons |= 1u << config->weapon_secondary;
#ifdef HC_RENDER_PROBE_COMBINED
    weapons |= config->test_weapon_mask;
#endif
#endif
#ifdef HC_RENDER_PROBE_VIEWMODELS
    const unsigned int free_before = jo_sprite_free_memory();
    HcStatus viewmodel_status = hc_saturn_viewmodels_open(&viewmodels,edition,active_views,weapons,
                                     viewmodel_index,viewmodel_scratch);
    if (viewmodel_status != HC_OK) return viewmodel_status;
#ifdef HC_RENDER_PROBE_PLASMA
    require(hc_saturn_viewmodels_preload_plasma(&viewmodels,edition,viewmodel_index,viewmodel_scratch));
#endif
    hc_live_viewmodels[0] = free_before - jo_sprite_free_memory();
#endif
    hc_render_boot_stage = 12;
#ifdef HC_RENDER_PROBE_MATCH_AUDIO
    HcStatus audio_status = open_match_audio(&gameplay_map,config,weapons);
    if (audio_status != HC_OK) return audio_status;
#endif
    hc_render_boot_stage = 13;
#ifdef HC_RENDER_PROBE_RETICLES
    /* The earlier audio and viewmodel reads have released this Work RAM. */
    HcStatus reticle_status = hc_saturn_reticles_open(&reticles,edition,active_views,reticle_work);
    if (reticle_status != HC_OK) return reticle_status;
#endif
#ifdef HC_RENDER_PROBE_AMMO
    HcStatus ammo_status = hc_saturn_ammo_hud_open(&ammo_hud,edition,active_views,ammo_work);
    if (ammo_status != HC_OK) return ammo_status;
#endif
#ifdef HC_RENDER_PROBE_RIFLE_DISPLAY
#ifdef HC_RENDER_PROBE_RIFLE_COMPACT
#ifdef HC_SATURN_CHARGE_AUDIO
    if (charge_audio.low_cache_bytes && (uintptr_t)rifle_boot_scratch.data <
        (uintptr_t)charge_work.data + charge_audio.low_cache_bytes) return HC_CAPACITY;
#endif
    HcStatus rifle_status = hc_saturn_rifle_display_open_compact(&rifle_display,edition,active_views,
                                         gameplay_map.bank.map_index,rifle_work,rifle_boot_scratch);
#else
    HcStatus rifle_status = hc_saturn_rifle_display_open(&rifle_display,edition,active_views,
                                         gameplay_map.bank.map_index,rifle_work);
#endif
    if (rifle_status != HC_OK) return rifle_status;
#endif
#ifdef HC_RENDER_PROBE_PLAYER_HUD
    HcStatus player_hud_status = hc_saturn_player_hud_open(&player_hud, edition, active_views, player_hud_work);
    if (player_hud_status != HC_OK) return player_hud_status;
#endif
#ifdef HC_RENDER_PROBE_TRACERS
    memset((void *)hc_live_tracers,0,sizeof(hc_live_tracers));
    hc_live_tracers[0] = UINT32_C(0x48435452);
#ifdef HC_RENDER_PROBE_TRACER_VISUAL
    memset((void *)hc_live_tracer_stage,0,sizeof(hc_live_tracer_stage));
#ifndef HC_RENDER_PROBE_TRACER_CONTROL
    tracer_pending = 0;
#endif
#endif
#endif
#if defined(HC_RENDER_PROBE_MUZZLE) && !defined(HC_RENDER_PROBE_MAP)
    HcStatus muzzle_status = hc_saturn_muzzle_open(active_views);
    if (muzzle_status != HC_OK) return muzzle_status;
#endif
#ifdef HC_RENDER_PROBE_VENT_SPANS
    HcSaturnDiscFile vent_file = {0};
    require(hc_saturn_disc_open(&vent_file,"PLASVENT.BIN"));
    if (!vent_file.bytes || vent_file.bytes > 400000u) stop(HC_CAPACITY);
    /* The prepared mesh owns all geometry needed by this diagnostic.
       Reuse the raw geometry prefix after map, collision and material binding. */
    HcMapEntry entry;
    require(hc_map_entry_at(&map_bank,0,&entry));
    if (entry.kind != HC_MAP_GEOMETRY || !prepared.count) stop(HC_INTEGRITY);
    const uint32_t start = entry.offset;
    uint32_t end = start;
    for (uint32_t i = 0; i < map_bank.entries; ++i) {
        require(hc_map_entry_at(&map_bank,i,&entry));
        if (entry.kind != HC_MAP_GEOMETRY) break;
        if (entry.offset != end) stop(HC_INTEGRITY);
        if (entry.bytes > UINT32_MAX-2047u-entry.offset) stop(HC_CAPACITY);
        end = (entry.offset+entry.bytes+2047u)&~2047u;
    }
    if (vent_file.bytes > end-start) stop(HC_CAPACITY);
    uint8_t *vent_data = map_payload+start;
    map_geometry_released = true;
    read_contiguous(&vent_file,0,vent_data,vent_file.bytes);
    require(hc_saturn_plasma_vent_bind(vent_data,vent_file.bytes));
    hc_saturn_disc_close(&vent_file);
#endif
    hc_interactive_match_probe[0] = UINT32_C(0x4843494d);
    hc_interactive_match_probe[MATCH_EXPORT_PLAYERS] = active_views;
    hc_render_boot_stage = 14;
    return HC_OK;
}
#endif

#ifdef HC_RENDER_PROBE_EFFECTS_TIMED
#ifndef HC_RENDER_PROBE_EFFECTS_LIVE_CONTROL
static unsigned int modulate(unsigned int a, unsigned int b)
{
    unsigned int n = a*b + 128u;
    return (n + (n >> 8)) >> 8;
}

static void prepare_live_layer(LiveLayer *layer, const HcGrenadeVisualSample *sample, unsigned int slot)
{
    unsigned int frame = sample->frames[slot];
    const HcEffectFrame *source = effect_frames + frame;
    const HcBillboardExtent *extent = effect_extents + frame;
    unsigned int a = modulate(sample->rgba[3],sample->weights[slot]);
    uint32_t lookup[4][256];
    unsigned int rgb[3];
    if (source->bytes > sizeof(layer->pixels)) stop(HC_CAPACITY);
    for (unsigned int c = 0; c < 3; ++c)
        rgb[c] = source->blend == HC_EFFECT_ADD ? modulate(sample->rgba[c],a) : sample->rgba[c];
    for (unsigned int i = 0; i < 256; ++i) {
        lookup[0][i] = modulate(i,rgb[0]) << 24;
        lookup[1][i] = modulate(i,rgb[1]) << 16;
        lookup[2][i] = modulate(i,rgb[2]) << 8;
        lookup[3][i] = source->blend == HC_EFFECT_ADD ? i : modulate(i,a);
    }
    /* Target words are big endian and the blender consumes RGBA byte order. */
    for (size_t i = 0; i < source->bytes; i += 4) {
        const uint8_t *p = source->rgba + i;
        layer->pixels[i/4] = lookup[0][p[0]] | lookup[1][p[1]] | lookup[2][p[2]] | lookup[3][p[3]];
    }
    layer->frame = *source;
    layer->frame.rgba = (const uint8_t *)layer->pixels;
    layer->extent = (HcBillboardExtent){
        (int32_t)(((int64_t)extent->width*sample->scale_q16) >> 16),
        (int32_t)(((int64_t)extent->height*sample->scale_q16) >> 16),
        (int32_t)(((int64_t)extent->anchor_x*sample->scale_q16) >> 16),
        (int32_t)(((int64_t)extent->anchor_y*sample->scale_q16) >> 16)
    };
}
#endif

#ifdef HC_RENDER_PROBE_INTERACTIVE
static void prepare_match_layers(void)
{
    const HcGrenadeVfx *visual = &interactive.effects;
    match_layers.count = 0;
    hc_interactive_match_probe[MATCH_EXPORT_ACTIVE] = visual->count;
    unsigned int first = visual->count > MATCH_FLASH_LIMIT ? visual->count - MATCH_FLASH_LIMIT : 0;
    hc_interactive_match_probe[MATCH_EXPORT_EFFECTS_OMITTED] += first;
    for (unsigned int i = first; i < visual->count; ++i) {
        const HcGrenadeFlash *flash = &visual->flashes[i];
        const HcGrenadeVisualStage *track = flash->grenade == HC_FRAG ? frag_stages : plasma_stages;
        HcGrenadeVisualSample sample;
        require(hc_grenade_vfx_sample(track,sizeof(frag_stages)/sizeof(*frag_stages),
                                      visual->tick-flash->born,&sample));
        for (unsigned int slot = 0; slot < 2; ++slot) {
            if (!sample.weights[slot]) continue;
            unsigned int index = match_layers.count++;
            prepare_live_layer(&match_layers.layer[index],&sample,slot);
            match_layers.positions[index] = flash->position;
            match_layers.grenade[index] = flash->grenade;
        }
    }
}
#else
static void advance_timed_replay(void)
{
    enum { TICKS_PER_TRIAL = 180 };
    uint32_t field = jo_core_get_vblank_count();
    if (!replay_clock) {
        if (replay_config.rules->tick_hz != 30) stop(HC_UNSUPPORTED_VERSION);
        replay_clock = field;
        begin_replay_throw(HC_FRAG, &replay_visual);
    }
    uint32_t elapsed = (field - replay_clock) / 2;
    if (elapsed - replay_ticks > 24) stop(HC_CAPACITY);
    for (; replay_ticks < elapsed; ++replay_ticks) {
        if (replay_ticks && replay_ticks % TICKS_PER_TRIAL == 0) {
            live_type ^= 1u;
            begin_replay_throw(live_type, &replay_visual);
        }
        step_replay_throw(&replay_visual);
    }
    live_mask = 0;
    if (!replay_visual.count) return;
    const HcGrenadeFlash *flash = replay_visual.flashes;
    const HcGrenadeFlash *expected = &live_flashes[live_type];
    if (replay_visual.count != 1 || flash->grenade != live_type || flash->born != expected->born ||
        flash->position.x != expected->position.x || flash->position.y != expected->position.y ||
        flash->position.z != expected->position.z) stop(HC_INTEGRITY);
    HcGrenadeVisualSample sample;
    const HcGrenadeVisualStage *track = live_type == HC_FRAG ? frag_stages : plasma_stages;
    require(hc_grenade_vfx_sample(track, sizeof(frag_stages)/sizeof(*frag_stages),
                                  replay_match.tick - flash->born, &sample));
    for (unsigned int i = 0; i < 2; ++i) {
        if (!sample.weights[i]) continue;
        live_mask |= (uint8_t)(1u << sample.frames[i]);
#ifndef HC_RENDER_PROBE_EFFECTS_LIVE_CONTROL
        prepare_live_layer(&live_layers[i], &sample, i);
#endif
    }
}
#endif
#endif

#ifndef HC_RENDER_PROBE_EFFECTS_LIVE_CONTROL
static HcStatus paint_live_effect(void *context, const jo_vdp1_window *window)
{
    const LivePaint *paint = context;
    HcEffectBlendStats stats;
    HcStatus status = hc_effect_blit((void *)JO_VDP1_FB, 512, 256, effect_clip(window),
                                    paint->rect, paint->frame, &stats);
    unsigned int at = 8 + 2*(paint->type*HC_VIEWS + paint->view);
    if (status == HC_OK && stats.changed > hc_live_effect_probe[at]) hc_live_effect_probe[at] = stats.changed;
#ifdef HC_RENDER_PROBE_INTERACTIVE
    if (status == HC_OK) hc_interactive_match_probe[MATCH_EXPORT_VIEW0_EFFECT+paint->view] += stats.changed;
#endif
    return status;
}

static void stage_live_layer(unsigned int view, unsigned int slot, unsigned int grenade, const HcEffectFrame *frame,
                             HcBillboardExtent extent, HcCollisionPoint position, const int32_t matrix[12])
{
    uint16_t depth;
    const jo_vdp1_window *window = &__jo_vdp1_windows[view];
    LivePaint *paint = &live_paints[view][slot];
    HcStatus status = hc_grenade_billboard(matrix, __jo_vdp1_projection_distance, __jo_vdp1_near_z,
        window->center_x, window->center_y, position, extent, &paint->rect, &depth);
    if (status == HC_NOT_READY) return;
    require(status);
    paint->frame = frame;
    paint->type = grenade;
    paint->view = view;
    int key = (int)depth + __jo_vdp1_depth_bias;
    depth = key < 0 ? 0 : key > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)key;
    hc_live_effect_probe[9 + 2*(grenade*HC_VIEWS + view)] = depth;
    require(hc_saturn_scene_paint(paint_live_effect, paint, depth));
}

static void stage_live_effect(unsigned int view)
{
    jo_fixed native[12];
    int32_t matrix[12];
#ifdef HC_RENDER_PROBE_INTERACTIVE
    if (!match_layers.count) return;
#elif defined(HC_RENDER_PROBE_EFFECTS_TIMED)
    if (!live_mask) return;
#endif
    jo_3d_get_matrix(native);
    for (unsigned int i = 0; i < 12; ++i) matrix[i] = native[i];
#ifdef HC_RENDER_PROBE_INTERACTIVE
    for (unsigned int i = 0; i < match_layers.count; ++i)
        stage_live_layer(view,i,match_layers.grenade[i],&match_layers.layer[i].frame,
                         match_layers.layer[i].extent,match_layers.positions[i],matrix);
#elif defined(HC_RENDER_PROBE_EFFECTS_TIMED)
    const HcCollisionPoint point = replay_visual.flashes[0].position;
    stage_live_layer(view,0,live_type,&live_layers[0].frame,live_layers[0].extent,point,matrix);
    if (live_mask == 3) stage_live_layer(view,1,live_type,&live_layers[1].frame,live_layers[1].extent,point,matrix);
#else
    unsigned int frame = live_type == HC_FRAG ? 0 : 2;
    stage_live_layer(view,0,live_type,&effect_frames[frame],effect_extents[frame],live_flashes[live_type].position,matrix);
#endif
}
#endif
#else
static HcStatus paint_effects(void *context, const jo_vdp1_window *window)
{
    unsigned int view = *(const unsigned int *)context;
    HcEffectRect clip = effect_clip(window);
    HcEffectBlendStats total = {0};
    for (unsigned int i = 0; i < sizeof(effect_frames) / sizeof(*effect_frames); ++i) {
        HcEffectBlendStats stats;
        HcEffectRect dest = {clip.x + 61 + 64*i, clip.y + 26, 52, 52};
#ifdef HC_RENDER_PROBE_EFFECTS_PREPARED
        HcStatus status = hc_effect_blit_prepared((void *)JO_VDP1_FB, 512, 256, clip, dest.x, dest.y,
                                                 &prepared_effects[i], &stats);
#else
        HcStatus status = hc_effect_blit((void *)JO_VDP1_FB, 512, 256, clip, dest, effect_frames + i, &stats);
#endif
        if (status != HC_OK) return status;
        total.sampled += stats.sampled;
        total.changed += stats.changed;
        total.non_rgb += stats.non_rgb;
    }
    hc_effect_probe[1+view*3] = total.sampled;
    hc_effect_probe[2+view*3] = total.changed;
    hc_effect_probe[3+view*3] = total.non_rgb;
    return HC_OK;
}
#endif

#ifdef HC_RENDER_PROBE_EFFECTS_PREPARED
static void prepare_effects(void)
{
    unsigned int start = jo_core_get_vblank_count();
    for (unsigned int i = 0; i < EFFECT_FRAMES; ++i) {
        const HcEffectStorage storage = {
            prepared_rows[i], EFFECT_SIZE + 1,
            prepared_samples[i], EFFECT_SIZE * EFFECT_SIZE,
            prepared_lookup[i], HC_EFFECT_PALETTE_LIMIT * HC_EFFECT_LOOKUP_COLORS
        };
        require(hc_effect_prepare(effect_frames + i, EFFECT_SIZE, EFFECT_SIZE, &storage, prepared_effects + i));
        hc_effect_prepare_probe[0] += sizeof(prepared_rows[i]) +
            prepared_effects[i].sample_count * sizeof(HcEffectSample) +
            prepared_effects[i].colors * HC_EFFECT_LOOKUP_COLORS * sizeof(uint16_t);
    }
    hc_effect_prepare_probe[1] = jo_core_get_vblank_count() - start;
    hc_effect_prepare_probe[2] = sizeof(prepared_rows) + sizeof(prepared_samples) + sizeof(prepared_lookup);
}
#endif

static HcStatus paint_order_test(void *context, const jo_vdp1_window *window)
{
    static const uint8_t pixel[] = {248, 0, 0, 255};
    const HcEffectFrame frame = {pixel, sizeof(pixel), 1, 1, HC_EFFECT_ADD};
    HcEffectRect dest = {window->left + 9, window->top + 5, 4, 2};
    volatile uint16_t *sample = (void *)(JO_VDP1_FB + (512 * dest.y + dest.x) * 2);
    HcEffectBlendStats stats;
    (void)context;
    if (sample[0] != 0x83e0 || sample[3] != 0x83e0) return HC_INTEGRITY;
    HcStatus status = hc_effect_blit((void *)JO_VDP1_FB, 512, 256, effect_clip(window), dest, &frame, &stats);
    return status == HC_OK && stats.changed == 8 ? HC_OK : HC_INTEGRITY;
}

static HcStatus check_paint_order(void *context, const jo_vdp1_window *window)
{
    volatile uint16_t *sample = (void *)(JO_VDP1_FB + (512 * (window->top + 5) + window->left + 9) * 2);
    (void)context;
    if (sample[0] != 0x83ff || sample[3] != 0xfc00) return HC_INTEGRITY;
    hc_effect_probe[0] = 1;
    return HC_OK;
}

static void stage_paint_order(int top)
{
    jo_vdp1_command backdrop = {.ctrl = JO_VDP1_CMD_POLYGON, .pmod = JO_VDP1_WINDOW_IN | 0xc0,
        .colr = 0x83e0, .xa = 16, .ya = top+3, .xb = 25, .yb = top+3,
        .xc = 25, .yc = top+8, .xd = 16, .yd = top+8};
    jo_vdp1_command cover = backdrop;
    cover.xa = cover.xd = 19;
    cover.colr = 0xfc00;
    require(hc_saturn_scene_append(&backdrop, 2));
    require(hc_saturn_scene_paint(paint_order_test, NULL, 1));
    require(hc_saturn_scene_append(&cover, 0));
    require(hc_saturn_scene_paint(check_paint_order, NULL, 0));
}
#endif

#ifdef HC_RENDER_PROBE_PLASMA
static void prepare_plasma_viewmodels(void)
{
    const HcMatch *match = &interactive.game.match;
    for (unsigned int view = 0; view < viewmodels.views; ++view) {
        const HcMatchActor *actor = &match->actors[view];
        const HcMatchWeapon *weapon = &actor->weapons[actor->active_weapon];
        if (!actor->alive || weapon->id != HC_PLASMA_PISTOL) continue;
        HcFpPose pose = plasma_pose[view];
        if (pose == HC_FP_IDLE) {
            if (weapon->overheated) pose = HC_FP_OVERHEATED;
            else if (weapon->charge_ticks > match->config.rules->plasma_trigger->charge_ticks)
                pose = HC_FP_OVERCHARGED;
            else if (fired_weapon[view] == weapon->id && fired_generation[view] == actor->generation)
                pose = HC_FP_FIRE;
        }
        require(hc_saturn_viewmodels_prepare_plasma(&viewmodels,pose));
        plasma_scene_pose[view] = pose;
        plasma_pose[view] = pose == HC_FP_SECONDARY_FIRE && weapon->overheated ? HC_FP_OVERHEATED_RECOIL : HC_FP_IDLE;
    }
}
#endif

#ifdef HC_RENDER_PROBE_VIEWMODELS
static void stage_viewmodel(unsigned int view)
{
    const HcMatchActor *actor = &interactive.game.match.actors[view];
    staged_weapon[view] = UINT32_MAX;
    if (!actor->alive) {
        fired_weapon[view] = HC_MATCH_NO_SLOT;
        return;
    }
    const HcMatchWeapon *weapon = &actor->weapons[actor->active_weapon];
    HcFpPose pose = HC_FP_IDLE, drawn;
    if (weapon->reload_phase == HC_RELOAD_ENTER)
        pose = HC_FP_RELOAD_ENTER;
    else if (weapon->reload_phase == HC_RELOAD_EXIT_EMPTY)
        pose = HC_FP_RELOAD_EXIT_EMPTY;
    else if (weapon->reload_phase == HC_RELOAD_EXIT_FULL)
        pose = HC_FP_RELOAD_EXIT_FULL;
    else if (weapon->reload_wait)
        pose = weapon->loaded ? HC_FP_RELOAD_FULL : HC_FP_RELOAD_EMPTY;
    else if (fired_weapon[view] == weapon->id && fired_generation[view] == actor->generation)
        pose = HC_FP_FIRE;
#ifdef HC_RENDER_PROBE_MUZZLE
    else if (hc_saturn_muzzle_firing(view,weapon->id,interactive.game.match.tick,actor->generation))
        pose = HC_FP_FIRE;
#endif
#ifdef HC_RENDER_PROBE_PLASMA
    if (weapon->id == HC_PLASMA_PISTOL) pose = plasma_scene_pose[view];
#endif
    fired_weapon[view] = HC_MATCH_NO_SLOT;
    require(hc_saturn_viewmodels_stage(&viewmodels,view,(HcWeaponId)weapon->id,pose,&drawn));
    staged_weapon[view] = ((uint32_t)weapon->id << 8) | drawn;
}
#endif

static HcStatus world_view(unsigned int view)
{
#ifndef HC_RENDER_PROBE_MAP
    jo_fixed native_matrix[12];
    int32_t checked_matrix[12];
#endif
    jo_camera camera;
    int y = 32 + 88 * view;
    int height = 80;
#ifdef HC_RENDER_PROBE_RIFLE_DISPLAY
    /* The short navigation viewport cuts through the solo rifle's compass. */
    if (active_views == 1) height = 96;
#endif
#ifdef HC_RENDER_PROBE_COMBINED
    if (active_views == 1) {
        y = 20;
        height = 184;
    }
#endif

    jo_3d_select_window(view);
    jo_3d_window(8, y, 311, y + height-1, 32000, 160, y + height/2-1);
    jo_3d_window_clip(true);
#ifdef HC_RENDER_PROBE_INTERACTIVE
    require(hc_saturn_match_driver_camera(&interactive,(uint8_t)view,&camera));
#else
    for (unsigned int i = 0; i < 3; ++i) {
        camera.viewpoint[i] = world_cameras[view].position[i];
        camera.target[i] = world_cameras[view].target[i];
    }
    if (!view
#ifdef HC_RENDER_PROBE_DUAL_TURN
        || view == 1
#endif
    ) {
        uint16_t heading = yaw;
#ifdef HC_RENDER_PROBE_DUAL_TURN
        if (view == 1)
            heading = second_yaw;
#endif
        camera.target[0] = camera.viewpoint[0] + jo_sin_angle((jo_angle)heading) * 16;
        camera.target[1] = camera.viewpoint[1];
        camera.target[2] = camera.viewpoint[2] + jo_cos_angle((jo_angle)heading) * 16;
    }
#ifdef HC_RENDER_PROBE_EFFECTS_LIVE
    const HcCollisionPoint focus = live_flashes[live_type].position;
    const HcCollisionPoint eye = live_eyes[live_type][view];
    camera.viewpoint[0] = eye.x * 16;
    camera.viewpoint[1] = -eye.z * 16;
    camera.viewpoint[2] = eye.y * 16;
    camera.target[0] = focus.x * 16;
    camera.target[1] = -focus.z * 16;
    camera.target[2] = focus.y * 16;
#endif
    camera.z_angle = 0;
#endif
    jo_3d_push_matrix();
    jo_3d_camera_look_at(&camera);
#ifdef HC_RENDER_PROBE_MAP
    HcSaturnMapRenderRequest request = map_request();
    HcSaturnMapRenderStats stats;
    request.prepared = &prepared;
#ifdef HC_RENDER_PROBE_PVS_CACHE
    request.mask_cache = &map_masks[view];
#endif
    for (unsigned int i = 0; i < 3; ++i)
        request.eye[i] = camera.viewpoint[i];
    HcStatus status;
#if defined(HC_RENDER_PROBE_STATIC_VIEW) && !defined(HC_RENDER_WORLD_CLIP)
    StaticWorldView *cached_view = &static_world_views[view];
    const bool cacheable = cached_view->commands.data != NULL;
    const jo_camera *cached = &cached_view->camera;
    const bool repeated = cacheable && cached_view->observed && camera.z_angle == cached->z_angle &&
        cached_view->projection == __jo_vdp1_projection_distance && cached_view->near == __jo_vdp1_near_z &&
        !memcmp(camera.viewpoint, cached->viewpoint, sizeof(camera.viewpoint)) &&
        !memcmp(camera.target, cached->target, sizeof(camera.target));
    if (repeated && cached_view->valid) {
        status = hc_saturn_scene_replay_commands(&cached_view->commands);
        stats = cached_view->stats;
        if (status == HC_OK) ++hc_render_static_view[1];
    } else {
        const uint32_t first = hc_saturn_scene_command_mark();
        status = hc_saturn_map_stage_view(&request, &stats);
        if (cacheable && status == HC_OK) {
            cached_view->valid = repeated && hc_saturn_scene_copy_commands(first, &cached_view->commands);
            if (cached_view->valid) {
                cached_view->stats = stats;
                ++hc_render_static_view[2];
            } else if (repeated) {
                ++hc_render_static_view[3];
            }
            cached_view->observed = true;
            cached_view->camera = camera;
            cached_view->projection = __jo_vdp1_projection_distance;
            cached_view->near = __jo_vdp1_near_z;
        }
    }
#else
    status = hc_saturn_map_stage_view(&request, &stats);
#endif
    if (status != HC_OK) {
        jo_3d_pop_matrix();
        return status;
    }
#ifdef HC_RENDER_PROBE_PVS_CACHE
    const unsigned result = stats.pvs_applied ? stats.pvs_reused : 2u;
    ++hc_map_mask_reuse[3*view+result];
#endif
    hc_map_render_probe[1 + view * 3] = stats.pages_staged;
    hc_map_render_probe[2 + view * 3] = stats.surfaces;
    hc_map_render_probe[3 + view * 3] = stats.pvs_applied ? stats.cluster : UINT32_MAX;
#else
    jo_3d_get_matrix(native_matrix);
    for (unsigned int i = 0; i < 12; ++i)
        checked_matrix[i] = native_matrix[i];
    require(source_projection_domain(checked_matrix, navigation_bounds,
                                     __jo_vdp1_projection_distance, __jo_vdp1_near_z));
    for (unsigned int i = 0; i < NAV_BATCHES; ++i) {
        const WorldBatch *batch = &navigation_batches[i];
        jo_3d_mesh *mesh = &meshes[batch->material];
        if (!jo_3d_mesh_draw_ranges(mesh, mesh->data.point_count,
                                     navigation_ranges + batch->first, batch->count))
            stop(HC_CAPACITY);
    }
#endif
#if defined(HC_RENDER_PROBE_EFFECTS_LIVE) && !defined(HC_RENDER_PROBE_EFFECTS_LIVE_CONTROL)
    stage_live_effect(view);
#endif
#ifdef HC_RENDER_PROBE_WEAPON_IMPACTS
    require(hc_saturn_weapon_impacts_stage(view,interactive.game.match.tick));
#endif
#if defined(HC_RENDER_PROBE_TRACER_VISUAL) && !defined(HC_RENDER_PROBE_TRACER_CONTROL)
    if (tracer_pending) {
        ++hc_live_tracer_stage[0];
        require(hc_saturn_tracers_stage(tracer_paths,tracer_pending,(HcEdition)map_bank.edition,
                                        view,&staged_tracers[view]));
        hc_live_tracer_stage[2] += staged_tracers[view];
    }
#endif
#ifdef HC_RENDER_PROBE_ACTORS
    uint32_t actor_mask;
    require(hc_saturn_actors_stage(&actors,&interactive.game.match,(uint8_t)view,&actor_mask));
    hc_actor_layer_probe[2+view*2] = actor_mask;
    if (actor_mask) ++hc_actor_layer_probe[3+view*2];
#endif
#ifdef HC_RENDER_PROBE_CTF_FLAGS
    if (ctf_flags.ready) {
        uint32_t flag_mask;
        require(hc_saturn_ctf_flags_stage(&ctf_flags,&interactive.game.match,(uint8_t)view,&flag_mask));
        hc_ctf_flag_probe[2+view] |= flag_mask;
    }
#endif
#ifdef HC_RENDER_PROBE_VIEWMODELS
    stage_viewmodel(view);
#endif
#ifdef HC_RENDER_PROBE_PLASMA_METER
    require(hc_saturn_plasma_meter_stage(&interactive.game.match,(HcEdition)map_bank.edition,
                                        active_views,view,(HcFpPose)(staged_weapon[view] & 255u)));
#endif
#ifdef HC_RENDER_PROBE_EFFECTS
    if (!view && !hc_effect_probe[0]) stage_paint_order(y);
#endif
#if defined(HC_RENDER_PROBE_RIFLE_DISPLAY) && !defined(HC_RENDER_PROBE_RIFLE_DISPLAY_CONTROL)
    if (staged_weapon[view]>>8 == HC_ASSAULT_RIFLE) {
        const HcMatchActor *rifle_actor = &interactive.game.match.actors[view];
        const unsigned loaded = rifle_actor->weapons[rifle_actor->active_weapon].loaded;
        const HcFpPose pose = (HcFpPose)(staged_weapon[view]&255u);
        require(hc_saturn_rifle_display_stage(&rifle_display,view,pose,loaded,rifle_actor->yaw,rifle_actor->pitch));
        staged_rifle[2*view] = (uint32_t)loaded<<16 | rifle_actor->yaw;
        staged_rifle[2*view+1] = (uint32_t)pose<<8 | rifle_display.eyes[view].compass;
    }
#endif
#ifdef HC_RENDER_PROBE_MUZZLE
    const uint32_t key = staged_weapon[view];
    require(hc_saturn_muzzle_stage(view,key>>8,(HcFpPose)(key&255u),interactive.game.match.tick,
                                  interactive.game.match.actors[view].generation));
#endif
#ifdef HC_RENDER_PROBE_VENT_SPANS
    require(hc_saturn_plasma_vent_stage(&interactive.game.match,view));
#endif
#ifdef HC_RENDER_PROBE_RETICLES
    const HcMatchActor *actor = &interactive.game.match.actors[view];
    if (actor->alive)
        require(hc_saturn_reticle_stage(&reticles,(HcWeaponId)actor->weapons[actor->active_weapon].id));
#endif
#ifdef HC_RENDER_PROBE_PLAYER_HUD
    require(hc_saturn_player_hud_stage(&player_hud, &interactive.game.match, view));
#endif
#ifdef HC_RENDER_PROBE_AMMO
    if (actor->alive) {
        const HcMatchWeapon *weapon = &actor->weapons[actor->active_weapon];
        const HcMatchWeaponRules *rules = &interactive.game.match.config.rules->weapons[weapon->id];
        require(hc_saturn_ammo_hud_stage(&ammo_hud,view,weapon,rules->magazine));
        staged_ammo[2*view] = weapon->id;
        staged_ammo[2*view+1] = (uint32_t)weapon->loaded<<16 | weapon->reserve;
    }
#endif
    jo_3d_pop_matrix();
#ifdef HC_RENDER_PROBE_EFFECTS
#ifndef HC_RENDER_PROBE_EFFECTS_LIVE
    require(hc_saturn_scene_paint(paint_effects, &effect_views[view], 0));
#endif
#endif
    return HC_OK;
}

static HcStatus draw_scene(void)
{
    HcSaturnSceneMetrics metrics;
#ifdef HC_RENDER_PROBE_MAP
    hc_render_frame_phase = 1;
#endif
    const uint32_t frame_start = hc_render_profile_time();
#if defined(HC_RENDER_PROBE_EFFECTS_TIMED) && !defined(HC_RENDER_PROBE_INTERACTIVE)
    advance_timed_replay();
#elif defined(HC_RENDER_PROBE_EFFECTS_LIVE) && !defined(HC_RENDER_PROBE_INTERACTIVE)
    live_type = jo_core_get_vblank_count() / 120 % HC_GRENADES;
#endif
#ifdef HC_RENDER_PROBE_STREAM
    HcStatus status = capture_ready ? consume_input() : HC_OK;
#else
    HcStatus status = consume_input();
#endif
    if (status != HC_OK) return status;
#ifdef HC_RENDER_PROBE_INTERACTIVE
    prepare_match_layers();
#endif
#ifdef HC_RENDER_PROBE_VIEWMODELS
    if (viewmodels.views && interactive.game.session.phase == HC_SESSION_MENU)
        require(hc_saturn_viewmodels_close(&viewmodels));
#ifdef HC_RENDER_PROBE_PLASMA
    prepare_plasma_viewmodels();
#endif
    for (unsigned int i = 0; i < HC_VIEWS; ++i) staged_weapon[i] = UINT32_MAX;
#endif
#ifdef HC_RENDER_PROBE_AMMO
    for (unsigned int i = 0; i < 2*HC_VIEWS; ++i) staged_ammo[i] = UINT32_MAX;
#endif
#ifdef HC_RENDER_PROBE_RIFLE_DISPLAY
    for (unsigned int i = 0; i < 2*HC_VIEWS; ++i) staged_rifle[i] = UINT32_MAX;
#endif
#ifdef HC_RENDER_PROBE_ACTORS
    if (actors.humans && interactive.game.session.phase == HC_SESSION_MENU)
        require(hc_saturn_actors_close(&actors));
#endif
#ifdef HC_RENDER_PROBE_CTF_FLAGS
    if (ctf_flags.ready && interactive.game.session.phase == HC_SESSION_MENU)
        require(hc_saturn_ctf_flags_close(&ctf_flags));
#endif
#if defined(HC_RENDER_PROBE_TRACER_VISUAL) && !defined(HC_RENDER_PROBE_TRACER_CONTROL)
    memset(staged_tracers,0,sizeof(staged_tracers));
#endif
    hc_render_profile_add(HC_PROFILE_INPUT,frame_start);
#ifdef HC_RENDER_PROBE_MAP
    hc_render_frame_phase = 2;
#endif
    bool sequential = false;
#ifdef HC_RENDER_PROBE_SEQUENTIAL_VIEWS
    sequential = active_views > 1;
#ifdef HC_RENDER_PROBE_INTERACTIVE
    sequential = sequential && interactive.game.session.phase != HC_SESSION_MENU;
#endif
#endif
    status = sequential ? hc_saturn_scene_begin_views(active_views) : hc_saturn_scene_begin();
    if (status != HC_OK) return status;
#ifdef HC_RENDER_PROBE_INTERACTIVE
    if (interactive.game.session.phase != HC_SESSION_MENU)
#endif
    for (unsigned int view = 0; view < active_views; ++view) {
#ifdef HC_RENDER_PROBE_MAP
        hc_render_frame_phase = 3 + view;
#endif
        const uint32_t start = hc_render_profile_time();
        status = world_view(view);
        if (status != HC_OK) return status;
        hc_render_profile_add(HC_PROFILE_VIEW0+view,start);
#ifdef HC_SATURN_MATCH_VOICE_STREAM
        hc_saturn_match_voice_service(interactive.game.voice_audio);
#endif
        if (sequential) {
            status = hc_saturn_scene_flush_view(view);
            if (status != HC_OK) return status;
        }
    }
    const uint32_t submit_start = hc_render_profile_time();
#ifdef HC_RENDER_PROBE_MAP
    hc_render_frame_phase = 5;
#endif
    status = hc_saturn_scene_submit();
    if (status != HC_OK) return status;
#ifdef HC_SATURN_MATCH_VOICE_STREAM
    hc_saturn_match_voice_service(interactive.game.voice_audio);
#endif
#ifdef HC_RENDER_PROBE_MAP
    hc_render_frame_phase = 0;
#endif
    hc_render_profile_add(HC_PROFILE_SUBMIT,submit_start);
    hc_render_profile_add(HC_PROFILE_FRAME,frame_start);
#if defined(HC_RENDER_PROBE_TRACER_VISUAL) && !defined(HC_RENDER_PROBE_TRACER_CONTROL)
    /* Each viewport samples the paths collected since the previous scene. */
    tracer_pending = 0;
#endif
    metrics = hc_saturn_scene_metrics();
    hc_render_profile_publish(metrics.completed);
#ifdef HC_RENDER_PROBE_VENT_SPANS
    volatile uint32_t *vent = hc_vent_paint[metrics.completed%4];
    for (unsigned int view = 0; view < HC_VIEWS; ++view) {
        uint32_t stats[3];
        hc_saturn_plasma_vent_stats(view,stats);
        for (unsigned i = 0; i < 3; ++i) vent[1+3*view+i] = stats[i];
    }
    vent[0] = metrics.completed;
#endif
#ifdef HC_RENDER_PROBE_TRACER_VISUAL
    volatile uint32_t *trail_tag = hc_live_tracer_frames[metrics.completed%4];
    for (unsigned i = 0; i < HC_VIEWS; ++i) {
#ifdef HC_RENDER_PROBE_TRACER_CONTROL
        trail_tag[i+1] = 0;
#else
        trail_tag[i+1] = staged_tracers[i] ? hc_saturn_tracers_pixels(i) : 0;
        hc_live_tracer_stage[3] += trail_tag[i+1];
#endif
    }
    trail_tag[0] = metrics.completed;
#endif
#ifdef HC_RENDER_PROBE_VIEWMODELS
    volatile uint32_t *viewmodel_tag = hc_live_viewmodels + 1 + (metrics.completed % 4)*(1+HC_VIEWS);
    for (unsigned int i = 0; i < HC_VIEWS; ++i) viewmodel_tag[i+1] = staged_weapon[i];
    viewmodel_tag[0] = metrics.completed;
#endif
#ifdef HC_RENDER_PROBE_PLASMA_METER
    hc_saturn_plasma_meter_publish(metrics.completed);
#endif
#ifdef HC_RENDER_PROBE_MUZZLE
    volatile uint32_t *muzzle_tag = hc_live_muzzle[metrics.completed%4];
    for (unsigned int i = 0; i < HC_VIEWS; ++i) {
        muzzle_tag[1+i*2] = staged_weapon[i];
        muzzle_tag[2+i*2] = hc_saturn_muzzle_pixels(i);
    }
    muzzle_tag[0] = metrics.completed;
#endif
#ifdef HC_RENDER_PROBE_AMMO
    volatile uint32_t *ammo_tag = hc_live_ammo+(metrics.completed%4)*AMMO_TAG_WORDS;
    for (unsigned int i = 0; i < 2*HC_VIEWS; ++i) ammo_tag[i+1] = staged_ammo[i];
    ammo_tag[0] = metrics.completed;
#endif
#ifdef HC_RENDER_PROBE_RIFLE_DISPLAY
    volatile uint32_t *rifle_tag = hc_live_rifle+(metrics.completed%4)*(1+2*HC_VIEWS);
    for (unsigned int i = 0; i < 2*HC_VIEWS; ++i) rifle_tag[i+1] = staged_rifle[i];
    rifle_tag[0] = metrics.completed;
#endif
#ifdef HC_RENDER_PROBE_INTERACTIVE
    if (match_layers.count) ++hc_interactive_match_probe[MATCH_EXPORT_PUBLISHED_ACTIVE];
#elif defined(HC_RENDER_PROBE_EFFECTS_TIMED)
    volatile uint32_t *tag = hc_timed_effect_frames[metrics.completed % 4];
    tag[1] = live_type;
    tag[2] = replay_match.tick;
    tag[3] = live_mask;
    tag[0] = metrics.completed;
#endif
    hc_render_benchmark[3] = metrics.completed;
    hc_render_benchmark[5] = yaw;
    hc_render_benchmark[6] = metrics.commands;
    hc_render_benchmark[7] = turn_observations;
    hc_render_benchmark[8] = metrics.batches;
    hc_render_benchmark[9] = metrics.maximum_list;
    hc_render_benchmark[10] = metrics.dma_wait_fields;
    hc_render_benchmark[11] = metrics.draw_wait_fields;
    hc_render_benchmark[12] = metrics.flip_wait_fields;
#ifdef HC_RENDER_PROBE_DUAL_TURN
    hc_render_second_eye[0] = second_yaw;
    hc_render_second_eye[1] = second_observations;
#endif
#ifdef HC_RENDER_PROBE_STREAM
    hc_render_benchmark[13] = texture_cache.uploads;
    hc_render_benchmark[14] = texture_cache.sector_reads;
    hc_render_benchmark[15] = texture_cache.evictions;
    if (!capture_ready) {
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
        const unsigned int saved = __jo_core_disable_interrupts();
#endif
        status = hc_saturn_pad_capture_start();
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
        if (status == HC_OK) {
            hc_saturn_pad_capture_sink(retain_frame_input);
            deferred_sink = true;
        }
        __jo_core_restore_interrupts(saved);
#endif
        if (status != HC_OK) return status;
        capture_ready = 1;
    }
#endif
#ifndef HC_RENDER_PROBE_COMBINED
    if ((metrics.completed & 7u) == 1u) {
#ifdef HC_RENDER_PROBE_INTERACTIVE
        jo_printf(1, 0, "%s MATCH TEST",hc_maps[map_bank.map_index].name);
        jo_printf(1, 1, "TICK %u  VIEWS %u    ", (unsigned int)interactive.game.match.tick, active_views);
        if (interactive.game.session.phase == HC_SESSION_RADIAL)
            jo_printf(1, 26, "SANDBOX  %s      ",hc_session_radial_label(interactive.game.session.radial_choice));
        else if (interactive.game.session.phase == HC_SESSION_PAUSED)
            jo_printf(1, 26, "PAUSED  %s       ", hc_session_pause_label(interactive.game.session.pause_row));
        else if (interactive.game.session.phase == HC_SESSION_MENU)
            jo_printf(1, 26, "MATCH LEFT - RESET TO TEST");
        else if (interactive.game.session.phase == HC_SESSION_CONTROLS)
            jo_printf(1, 26, "CONTROLS - START TO RETURN");
        else
            jo_printf(1, 26, "D-PAD MOVE  X/Y/B/Z AIM   ");
#ifdef HC_RENDER_PROBE_SANDBOX_CYCLE
        jo_printf(1, 27, interactive.game.session.phase == HC_SESSION_RADIAL ?
            "A SELECT  B CANCEL          " : "START+L SANDBOX  R FIRE     ");
#else
        jo_printf(1, 27, "L GRENADE  R FIRE  START MENU");
#endif
#else
        jo_printf(1, 0, "ORDERED SOURCE SCENE PROBE");
        jo_printf(1, 1, "VIEWS %u  SCENE %u  YAW %u    ", HC_RENDER_PROBE_VIEWS, metrics.published, (unsigned int)yaw);
        jo_printf(1, 2, "CMD %u  BATCH %u  LIST %u    ", metrics.commands, metrics.batches, metrics.maximum_list);
        jo_printf(1, 26, "LIGHTMAP CLUT DIAGNOSTIC");
        jo_printf(1, 27, "SOURCE SHADER PASSES INCOMPLETE");
#endif
    }
#endif
    return HC_OK;
}

#ifndef HC_RENDER_PROBE_COMBINED
static void draw(void)
{
    require(draw_scene());
}
#endif

#ifdef HC_RENDER_PROBE_COMBINED
static HcSaturnFrontend front;
static HcSaturnMatchMenu match_menu;
static const HcCalibrationPolicy front_policy = {12,3,3600,6,2,2,24,32,512,64,128};
static uint32_t front_started, front_intro_starts;
static bool front_scene_enabled, front_match, front_music;
volatile uint32_t hc_combined_export[8];
volatile uint32_t hc_combined_menu_scene[3];
volatile uint32_t hc_combined_match_menu[2];
volatile uint32_t hc_combined_recovery[3];

static void open_frontend(void)
{
    HcSaturnGame *game = &interactive.game;
    require(hc_game_input_init(&game->controls, &game->session, &front_policy));
    require(hc_saturn_frontend_open(&front, (void *)JO_WORK_RAM_LOW, 1u << 20));
    require(hc_saturn_pad_capture_start());
    front_started = jo_core_get_vblank_count();
    front_intro_starts = 0;
    front_music = false;
    front_match = false;
}

static void recover_combined_match(HcStatus status);

static void start_frontend_match(void)
{
    HcSaturnGame *game = &interactive.game;
    const HcSessionLaunch *launch = &game->session.launch;
    const HcMatchOptions *options = &launch->options;
    bool supported_weapons =
        (options->gun1 == HC_ASSAULT_RIFLE || options->gun1 == HC_PISTOL) &&
        (options->gun2 < 0 || options->gun2 == HC_ASSAULT_RIFLE || options->gun2 == HC_PISTOL);
#ifdef HC_RENDER_PROBE_COMBINED_SHOTGUN
    supported_weapons |= options->gun1 == HC_SHOTGUN && options->gun2 < 0;
#endif
    bool supported_mode = options->mode == HC_GAME_SLAYER;
#ifdef HC_RENDER_PROBE_CTF_FLAGS
    supported_mode |= options->mode == HC_GAME_CTF && options->roster.humans + options->roster.bots >= 2;
#endif
    if (options->map >= HC_MAPS || !combined_maps[options->map].map ||
        !options->roster.humans || options->roster.humans > HC_RENDER_PROBE_VIEWS ||
        !supported_mode ||
        !supported_weapons) {
        require(hc_session_loaded(&game->session, launch->generation, HC_SCOPE_UNRESOLVED));
        front.drawn_revision = UINT32_MAX;
        return;
    }
    HcStatus status = hc_saturn_menu_music_suspend(&front.audio);
    if (status == HC_NOT_READY) return;
    require(status);
    front_intro_starts = front.audio.intro_starts;
    require(hc_saturn_match_menu_open(&match_menu, &front.assets));
    hc_saturn_frontend_close(&front);
    require(hc_saturn_pad_capture_stop());
    capture_ready = 0;
    require(hc_game_input_init(&game->controls, &game->session, &front_policy));
    jo_set_displayed_screens(JO_NBG0_SCREEN | JO_SPRITE_SCREEN);
    size_t arena_bytes = hc_saturn_scene_workspace(PROBE_COMMAND_CAPACITY);
    if (!front_scene_enabled) {
        require(hc_saturn_scene_enable((void *)JO_WORK_RAM_LOW, arena_bytes, PROBE_COMMAND_CAPACITY));
        front_scene_enabled = true;
    }
    combined_map = options->map;
    active_views = options->roster.humans;
    hc_render_benchmark[2] = active_views;
    status = open_streamed_patches((uint8_t *)(JO_WORK_RAM_LOW + arena_bytes));
    if (status == HC_OK) status = open_interactive_match();
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
    if (status == HC_OK) status = cache_remaining_patch_sectors();
#endif
    if (status != HC_OK) {
        recover_combined_match(status);
        return;
    }
    front_match = true;
    hc_combined_export[1] = launch->generation;
    hc_combined_export[2] = options->map;
}

static void return_to_frontend(void)
{
#ifdef HC_RENDER_PROBE_PLAYER_HUD
    hc_saturn_player_hud_hide();
#endif
#ifdef HC_RENDER_PROBE_MUZZLE
    hc_saturn_muzzle_close();
#endif
    if (capture_ready) require(hc_saturn_pad_capture_stop());
    capture_ready = 0;
    if (texture_cache.bank) require(hc_saturn_patch_cache_close(&texture_cache));
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
    close_selective_map();
#else
    hc_saturn_disc_close(&map_file);
    hc_saturn_disc_close(&patch_file);
    if (patch_payload) jo_free((void *)patch_payload);
    patch_payload = NULL;
#endif
    hc_saturn_match_menu_close(&match_menu);
    jo_clear_screen();
    open_frontend();
    ++hc_combined_export[3];
}

static void recover_combined_match(HcStatus status)
{
    hc_combined_recovery[0] = status;
    hc_combined_recovery[1] = hc_render_frame_phase;
    require(hc_saturn_scene_recover());
#ifdef HC_RENDER_PROBE_VIEWMODELS
    if (viewmodels.views) require(hc_saturn_viewmodels_close(&viewmodels));
#endif
#ifdef HC_RENDER_PROBE_ACTORS
    if (actors.humans) require(hc_saturn_actors_close(&actors));
#endif
#ifdef HC_RENDER_PROBE_CTF_FLAGS
    if (ctf_flags.ready) require(hc_saturn_ctf_flags_close(&ctf_flags));
#endif
    require(hc_saturn_game_abort(&interactive.game, status));
    return_to_frontend();
    ++hc_combined_recovery[2];
}

static void combined_frame(void)
{
    HcSaturnGame *game = &interactive.game;
    if (front_match) {
        HcStatus status = draw_scene();
        if (status != HC_OK) {
            recover_combined_match(status);
        } else if (game->session.phase == HC_SESSION_MENU) {
            require(hc_saturn_scene_wait_published());
            return_to_frontend();
        } else {
#ifdef HC_RENDER_PROBE_PLAYER_HUD
            if (game->session.phase != HC_SESSION_PLAYING)
                hc_saturn_player_hud_hide();
#endif
            require(hc_saturn_match_menu_update(&match_menu, &game->session, &game->match, &game->controls));
#ifdef HC_RENDER_PROBE_PLAYER_HUD
            if (game->session.phase == HC_SESSION_PLAYING) {
                status = hc_saturn_player_hud_present(&player_hud, &game->match, &game->session,
                    &match_menu.font, game->scoreboard_mask, hc_saturn_scene_metrics().completed);
                if (status != HC_OK) recover_combined_match(status);
            }
#endif
        }
        hc_combined_match_menu[0] = match_menu.draws;
        hc_combined_match_menu[1] = match_menu.visible;
    } else {
        if (!front_music && jo_core_get_vblank_count() - front_started >= 16u) {
            require(hc_saturn_menu_music_start(&front.audio));
            front_music = true;
        }
        if (front_music) require(hc_saturn_menu_music_step(&front.audio));
        HcCapturedPads captured;
        HcCaptureStats stats;
        HcStatus producer, status;
        require(hc_saturn_pad_capture_status(&stats, &producer));
        require(producer);
        while ((status = hc_saturn_pad_capture_take(&captured)) == HC_OK) {
            const HcUseIntent intents[HC_HUMANS] = {HC_INTENT_RELOAD, HC_INTENT_RELOAD};
            HcGameMenuBatch events;
            require(hc_game_input_observe(&game->controls, &game->input_runtime, &game->session,
                                           &captured, intents, &events));
            for (size_t i = 0; i < events.count; ++i) {
                const HcGameMenuEvent *event = &events.events[i];
                HcStatus cue = hc_saturn_menu_audio_event(&front.audio, event->action,
                                                          &event->result.menu, game->session.menu.note);
                if (cue != HC_CAPACITY) require(cue);
                if (event->result.menu.request == HC_MENU_SAVE_PROFILE)
                    require(hc_menu_ack_profile_save(&game->session.menu, HC_OK));
            }
        }
        if (status != HC_NOT_READY) stop(status);
        require(hc_saturn_frontend_draw(&front, &game->session, &game->controls, jo_core_get_vblank_count()));
        if (game->session.phase == HC_SESSION_LOADING) start_frontend_match();
    }
    hc_combined_export[0] = front_match;
    hc_combined_export[4] = front_match ? front_intro_starts : front.audio.intro_starts;
    hc_combined_export[5] = game->session.menu.screen;
    hc_combined_export[6] = game->session.phase;
    hc_combined_export[7] = game->session.pause_row;
    hc_combined_menu_scene[0] = front.drawn_scene_frame;
    hc_combined_menu_scene[1] = front.scene_draws;
    hc_combined_menu_scene[2] = front.audio.loop_starts;
}
#endif

void jo_main(void)
{
#ifndef HC_RENDER_PROBE_STREAM
    jo_color patch[48] __attribute__((aligned(4)));
#endif
#ifndef HC_RENDER_PROBE_COMBINED
    size_t arena_bytes = hc_saturn_scene_workspace(PROBE_COMMAND_CAPACITY);
#endif
    jo_core_init(JO_COLOR_Black);
#ifdef HC_RENDER_PROFILE
    require(hc_render_profile_open());
#endif
#ifdef HC_RENDER_PROBE_EFFECTS_PREPARED
    prepare_effects();
#endif
    hc_render_benchmark[0] = 0x48435242;
    hc_render_benchmark[1] = 2;
    hc_render_benchmark[2] = HC_RENDER_PROBE_VIEWS;
#ifdef HC_RENDER_PROBE_COMBINED
    HcProfile profiles[HC_HUMANS] = {{.name = "PLAYER ONE", .color = 2}, {.name = "PLAYER TWO", .color = 3}};
    for (unsigned port = 0; port < HC_HUMANS; ++port)
        require(hc_input_make_profile(HC_PRESET_3D_PRECISION, &profiles[port].controls));
    require(hc_saturn_game_init(&interactive.game, profiles, 0, &front_policy));
    require(hc_menu_select_map(&interactive.game.session.menu, HC_SELECTED_MAP));
    interactive.game.session.menu.options.roster = (HcRoster){HC_RENDER_PROBE_VIEWS, 0, HC_GAMEPLAY};
    jo_3d_perspective_angle(WORLD_FOV_DEGREES);
    jo_3d_display_level(8);
    open_frontend();
    jo_core_add_callback(combined_frame);
#else
    /* The fixture owns the entire unused low Work RAM. The game supplies an arena. */
    require(hc_saturn_scene_enable((void *)JO_WORK_RAM_LOW, arena_bytes, PROBE_COMMAND_CAPACITY));
#ifdef HC_RENDER_PROBE_STREAM
    require(open_streamed_patches((uint8_t *)(JO_WORK_RAM_LOW + arena_bytes)));
#ifdef HC_RENDER_PROBE_INTERACTIVE
    require(open_interactive_match());
#ifdef HC_RENDER_PROBE_SELECTIVE_MAP
    hc_render_boot_stage = 15;
    require(cache_remaining_patch_sectors());
#endif
#elif defined(HC_RENDER_PROBE_EFFECTS_LIVE)
    run_grenade_replay();
#endif
#else
    for (unsigned int i = 0; i < WORLD_TEXTURES; ++i) {
        const unsigned char *data = world_texture_lz + world_texture_offsets[i];
        if (jo_lz_size(data) != sizeof(patch) ||
            jo_lz_decompress(data, (unsigned char *)patch) != sizeof(patch) ||
            jo_sprite_add_4bits_lut(((unsigned char *)patch) + 32, 16, 8, patch) != (int)i)
            stop(HC_CAPACITY);
    }
#endif
#ifdef HC_SCENE_TEST_FAIL_SECOND
    require(hc_saturn_scene_set_batch_resolver(fail_second_batch, NULL));
#endif
#ifndef HC_RENDER_PROBE_MAP
    for (unsigned int i = 0; i < WORLD_MATERIALS; ++i) {
        const WorldMaterial *material = &world_materials[i];
#ifdef HC_RENDER_PROBE_STREAM
        HcMapMaterial source_material;
        require(hc_map_material_at(&material_table, i, &source_material));
        if (source_material.first_surface != material->first_polygon || source_material.surfaces != material->polygons)
            stop(HC_INTEGRITY);
#endif
        meshes[i].data.points = world_points + material->first_vertex;
        meshes[i].data.point_count = material->vertices;
        meshes[i].data.polygons = world_polygons + material->first_polygon;
        meshes[i].data.polygon_count = material->polygons;
        meshes[i].data.attributes = attributes + material->first_polygon;
        for (unsigned int p = 0; p < material->polygons; ++p) {
            unsigned int global = material->first_polygon + p;
            attributes[global].plane = JO_3D_SINGLE_PLANE;
            if (world_texture_ids[global] != 65535) {
#ifdef HC_RENDER_PROBE_STREAM
                require(hc_saturn_patch_style(&texture_cache, &source_material, global, &attributes[global]));
#else
                jo_3d_set_mesh_polygon_texture(&meshes[i], world_texture_ids[global], p);
#endif
            }
        }
    }
#endif
    jo_3d_perspective_angle(WORLD_FOV_DEGREES);
    jo_3d_display_level(8);
#ifdef HC_RENDER_PROBE_DUAL_TURN
    second_yaw = jo_atan2_fixed(world_cameras[1].target[0] - world_cameras[1].position[0],
                               world_cameras[1].target[2] - world_cameras[1].position[2]);
#endif
#ifndef HC_RENDER_PROBE_INTERACTIVE
    require(hc_diag_input_init(&input));
#endif
#ifndef HC_RENDER_PROBE_STREAM
    require(hc_saturn_pad_capture_start());
#endif
    jo_core_add_callback(draw);
#endif
    jo_core_run();
}
