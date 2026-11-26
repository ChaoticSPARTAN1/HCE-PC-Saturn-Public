#include "menu_frontend.h"
#include "disc_io.h"
#include "sound_layout.h"

#include <string.h>

void __jo_vdp2_set_priority(jo_scroll_screen screen, unsigned short priority);

enum {
    CARD_BANK_BYTES = HC_SATURN_CARD_SECTOR + HC_MAPS * HC_SATURN_CARD_READ_BYTES,
    SCRATCH_BYTES = 32 * 1024
};

static HcStatus read_card(void *data, uint32_t offset, uint32_t bytes, HcBuffer *out) {
    if (offset > CARD_BANK_BYTES || bytes > CARD_BANK_BYTES - offset ||
        bytes > out->capacity) return HC_INVALID_ARGUMENT;
    memcpy(out->data, (const uint8_t *)data + offset, bytes);
    out->used = bytes;
    return HC_OK;
}

static HcStatus load_cards(HcSaturnFrontend *front, uint8_t *storage) {
    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "MENUCARD.BIN");
    if (status == HC_OK && file.bytes != CARD_BANK_BYTES) status = HC_INTEGRITY;
    for (unsigned at = 0; status == HC_OK && at < file.bytes; at += SCRATCH_BYTES) {
        unsigned bytes = file.bytes - at;
        if (bytes > SCRATCH_BYTES) bytes = SCRATCH_BYTES;
        HcBuffer part = {storage + at, bytes, 0};
        status = hc_saturn_disc_read(&file, at, bytes, &part);
    }
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    return hc_saturn_menu_cards_open(&front->card_index, storage, HC_SATURN_CARD_SECTOR, CARD_BANK_BYTES);
}

static HcStatus load_ring(HcSaturnTitleScene *scene, HcBuffer resident, HcBuffer scratch) {
    enum { SOUND_BYTES = HC_SATURN_MENU_PCM_BEGIN - HC_SATURN_GAME_PCM_BEGIN };
    uint8_t *const sound = (void *)(JO_SOUND_RAM + HC_SATURN_GAME_PCM_BEGIN);
    HcSaturnDiscFile file = {0};
    HcStatus status = hc_saturn_disc_open(&file, "MENURING.BIN");
    if (status != HC_OK) return status;
    uint32_t prefix = resident.capacity & ~(HC_DISC_SECTOR_BYTES - 1u);
    if (prefix > file.bytes) prefix = file.bytes;
    const uint32_t suffix = file.bytes - prefix;
    if (!prefix || file.bytes > 1024u * 1024u || suffix > SOUND_BYTES) status = HC_CAPACITY;
    for (uint32_t at = 0; status == HC_OK && at < file.bytes;) {
        const bool spill = at >= prefix;
        uint32_t bytes = (spill ? file.bytes : prefix) - at;
        if (bytes > SCRATCH_BYTES) bytes = SCRATCH_BYTES;
        HcBuffer part = {spill ? scratch.data : (uint8_t *)resident.data + at, bytes, 0};
        status = hc_saturn_disc_read(&file, at, bytes, &part);
        if (status == HC_OK && spill) {
            const uint32_t padded = (bytes + 3u) & ~3u;
            memset((uint8_t *)scratch.data + bytes, 0, padded - bytes);
            volatile uint32_t *destination = (volatile uint32_t *)(sound + at - prefix);
            const uint32_t *words = scratch.data;
            for (uint32_t i = 0; i < padded / 4u; ++i) destination[i] = words[i];
        }
        at += bytes;
    }
    hc_saturn_disc_close(&file);
    if (status != HC_OK) return status;
    return hc_saturn_title_scene_open_split(scene, resident.data, prefix, (const volatile uint32_t *)sound,
                                            suffix, scratch);
}


HcStatus hc_saturn_frontend_open(HcSaturnFrontend *out, void *arena, size_t arena_bytes) {
    if (!out || !arena || ((uintptr_t)arena & 31u) || arena_bytes > 1024u * 1024u)
        return HC_INVALID_ARGUMENT;
    enum { PIXEL_BYTES = HC_SATURN_MENU_PIXELS * sizeof(uint16_t) };
    if (arena_bytes < HC_SATURN_MENU_MAX_ASSET_BYTES ||
        arena_bytes < PIXEL_BYTES + CARD_BANK_BYTES + SCRATCH_BYTES) return HC_CAPACITY;
#if defined(JO_COMPILE_WITH_AUDIO_DRIVER_SUPPORT) || defined(JO_COMPILE_WITH_AUDIO_DSP_SUPPORT)
    return HC_UNSUPPORTED_VERSION;
#endif
    for (unsigned channel = 0; channel < JO_SOUND_MAX_CHANNEL; ++channel)
        if (jo_audio_is_channel_playing((unsigned char)channel)) return HC_NOT_READY;

    HcSaturnFrontend next = {0};
    HcStatus status = hc_saturn_menu_assets_load(&next.assets, arena, HC_SATURN_MENU_MAX_ASSET_BYTES);
    if (status != HC_OK) return status;
    const size_t asset_bytes = (next.assets.bytes + 31u) & ~(size_t)31u;
    if (asset_bytes > arena_bytes - PIXEL_BYTES - CARD_BANK_BYTES - SCRATCH_BYTES) return HC_CAPACITY;
    uint8_t *const base = arena;
    uint8_t *const cards = base + asset_bytes + PIXEL_BYTES;
    uint8_t *const scratch = cards + CARD_BANK_BYTES;
    uint8_t *const ring = scratch + SCRATCH_BYTES;
    next.pixels = (uint16_t *)(base + asset_bytes);
    next.cards = cards;
    next.scratch = (HcBuffer){scratch, SCRATCH_BYTES, 0};
    status = load_cards(&next, cards);
    if (status == HC_OK)
        status = load_ring(&next.scene, (HcBuffer){ring, arena_bytes - (size_t)(ring - base), 0}, next.scratch);
    if (status == HC_OK) status = hc_saturn_menu_audio_init(&next.audio, &next.assets, 0, 2);
    if (status != HC_OK) return status;

    next.card = (HcSaturnMenuCard){NULL, HC_MAPS};
    next.drawn_revision = UINT32_MAX;
    next.drawn_scene_frame = UINT32_MAX;
    /* Restore clean NBG1 bitmap state (no match HUD translucency or scroll).
       BGON cannot disable the sprite layer; a higher NBG1 priority covers
       both VDP1 framebuffers while preserving their gameplay priorities. */
    jo_disable_all_screens_transparency();
    jo_vdp2_move_nbg1(0, 0);
    __jo_vdp2_set_priority(JO_NBG1_SCREEN, 7);
    /* The back color needs no BGON flag. Bit 5 selects RBG1. */
    __jo_vdp2_set_priority(JO_NBG0_SCREEN, 0);
    *out = next;
    jo_set_displayed_screens(JO_NBG1_SCREEN);
    return HC_OK;
}

static const HcInputCalibration *active_calibration(const HcGameInput *input) {
    return input && input->calibration_port < HC_HUMANS ? &input->calibration[input->calibration_port] : NULL;
}

HcStatus hc_saturn_frontend_draw(HcSaturnFrontend *front, const HcSession *session,
                                  const HcGameInput *input, uint32_t field) {
    if (!front || !front->assets.data || !session) return HC_INVALID_ARGUMENT;
    const HcMenuState *menu = &session->menu;
    const HcInputCalibration *calibration = active_calibration(input);
    const HcCalibrationPhase cal_phase = calibration ? calibration->phase : HC_CAL_IDLE;
    const bool title = !calibration && session->phase == HC_SESSION_MENU &&
        (menu->screen == HC_TITLE || menu->screen == HC_MAIN);
    const uint32_t frame = title ? (field / front->scene.fields_per_frame) % front->scene.frames : UINT32_MAX;
    if (front->drawn_phase == session->phase && front->drawn_revision == menu->revision &&
        front->drawn_calibration == cal_phase && front->drawn_scene_frame == frame) return HC_OK;
    const bool quick = !calibration && session->phase == HC_SESSION_MENU && menu->screen == HC_QUICK_BATTLE;
    const bool show_card = quick || (!calibration && session->phase == HC_SESSION_LOADING);
    /* Title ring decoding spills into front->scratch, which also backs front->card.pixels.
       Invalidate the cached card whenever drawing the title or leaving Quick Battle/Loading. */
    if (title || !show_card)
        front->card = (HcSaturnMenuCard){NULL, HC_MAPS};
    HcStatus status = calibration ? hc_saturn_menu_draw_calibration(&front->assets, calibration,
                                                                    front->pixels, HC_SATURN_MENU_PIXELS) :
        hc_saturn_menu_draw_session_frame(&front->assets, session, NULL, title ? &front->scene : NULL,
                                          frame, front->pixels, HC_SATURN_MENU_PIXELS);
    if (status == HC_OK && show_card) {
        const unsigned map = quick ? menu->options.map : session->launch.options.map;
        if (front->card.map != map || !front->card.pixels)
            status = hc_saturn_menu_card_load(&front->card_index, map, read_card, (void *)front->cards,
                                              front->scratch, &front->card);
        if (status == HC_OK)
            status = hc_saturn_menu_draw_map_card(&front->card, session, front->pixels, HC_SATURN_MENU_PIXELS);
    }
    if (status == HC_OK) status = hc_saturn_menu_present(front->pixels, HC_SATURN_MENU_PIXELS);
    if (status == HC_OK) {
        front->drawn_phase = session->phase;
        front->drawn_calibration = cal_phase;
        front->drawn_revision = menu->revision;
        front->drawn_scene_frame = frame;
        if (title) ++front->scene_draws;
    }
    return status;
}

void hc_saturn_frontend_close(HcSaturnFrontend *front) {
    if (!front || !front->assets.data) return;
    hc_saturn_menu_audio_stop(&front->audio);
    __jo_vdp2_set_priority(JO_NBG1_SCREEN, 3);
    __jo_vdp2_set_priority(JO_NBG0_SCREEN, 7);
    *front = (HcSaturnFrontend){0};
}

HcStatus hc_saturn_match_menu_open(HcSaturnMatchMenu *menu, const HcSaturnMenuAssets *assets) {
    if (!menu || menu->font.data) return HC_INVALID_ARGUMENT;
    return hc_saturn_match_menu_font(&menu->font, assets, (HcBuffer){menu->font_storage, sizeof(menu->font_storage), 0});
}

HcStatus hc_saturn_match_menu_update(HcSaturnMatchMenu *menu, const HcSession *session,
                                     const HcMatch *match, const HcGameInput *input) {
    if (!menu || !menu->font.data || !session || !match) return HC_INVALID_ARGUMENT;
    switch (session->phase) {
    case HC_SESSION_MENU:
    case HC_SESSION_LOADING:
    case HC_SESSION_PLAYING:
        if (menu->visible) {
            __jo_vdp2_set_priority(JO_NBG1_SCREEN, 3);
            __jo_vdp2_set_priority(JO_NBG0_SCREEN, 7);
            jo_set_displayed_screens(JO_NBG0_SCREEN | JO_SPRITE_SCREEN);
            menu->visible = false;
        }
        return HC_OK;
    default:
        break;
    }
    const HcInputCalibration *calibration = active_calibration(input);
    const HcCalibrationPhase cal_phase = calibration ? calibration->phase : HC_CAL_IDLE;
    if (menu->visible && menu->revision == session->menu.revision && menu->phase == session->phase &&
        menu->calibration == cal_phase && menu->pause_row == session->pause_row &&
        menu->radial_choice == session->radial_choice) return HC_OK;
    HcStatus status = hc_saturn_match_menu_present(&menu->font, session, match, calibration);
    if (status != HC_OK) return status;
    /* The title initialized the NBG1 bitmap. Its RGB panel takes precedence
       over gameplay sprites while the match remains resident. */
    __jo_vdp2_set_priority(JO_NBG1_SCREEN, 7);
    __jo_vdp2_set_priority(JO_NBG0_SCREEN, 0);
    jo_set_displayed_screens(JO_NBG1_SCREEN);
    menu->visible = true;
    menu->revision = session->menu.revision;
    menu->phase = session->phase;
    menu->calibration = cal_phase;
    menu->pause_row = session->pause_row;
    menu->radial_choice = session->radial_choice;
    ++menu->draws;
    return HC_OK;
}

void hc_saturn_match_menu_close(HcSaturnMatchMenu *menu) {
    if (!menu) return;
    menu->font = (HcSaturnMenuAssets){0};
    menu->visible = false;
    menu->draws = 0;
}
