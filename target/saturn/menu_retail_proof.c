#include "menu_runtime.h"
#include "game_input.h"
#include "pad_capture.h"
#if defined(HC_MENU_CARDS_PROOF) || defined(HC_MENU_RING_PROOF) || defined(HC_MENU_ACTOR_PREVIEW)
#include "disc_io.h"
#endif
#ifdef HC_MENU_ACTOR_PREVIEW
#include "hc/actor_color_sprite.h"
#endif
#include <string.h>

static HcRuntime runtime;
static HcSession session;
static HcGameInput controls;
static HcSaturnMenuAudio audio;
static HcSaturnMenuAssets assets;
static unsigned char asset_data[HC_SATURN_MENU_MAX_ASSET_BYTES] __attribute__((aligned(32)));
static uint16_t pixels[HC_SATURN_MENU_PIXELS] __attribute__((aligned(4)));
static HcStatus fault, music_fault;
static uint32_t drawn_revision = UINT32_MAX;
static uint32_t observations, draws, events_deferred, launches;
static bool music_requested;
volatile uint32_t retail_menu_export[26];
volatile uint32_t retail_menu_launch_export[7];

#ifdef HC_MENU_ACTOR_PREVIEW
static uint8_t actor_data[192u * 1024u] __attribute__((aligned(32)));
static HcActorColorBank actor_bank;

static HcStatus open_actor_preview(void) {
    HcSaturnDiscFile file = {0};
    HcBuffer buffer = {actor_data,sizeof(actor_data),0};
    HcStatus status = hc_saturn_disc_open(&file,"ACTORCOL.HCC");
    if (status == HC_OK) status = hc_saturn_disc_read(&file,0,HC_DISC_SECTOR_BYTES,&buffer);
    if (status == HC_OK) {
        unsigned int width = (unsigned int)actor_data[8] << 8 | actor_data[9];
        unsigned int height = (unsigned int)actor_data[10] << 8 | actor_data[11];
        if (!width || width > 64 || !height || height > 144) status = HC_INTEGRITY;
        else status = hc_saturn_disc_read(&file,0,12u+2u*width*height*HC_MENU_COLORS,&buffer);
    }
    hc_saturn_disc_close(&file);
    return status == HC_OK ? hc_actor_color_preview_open(buffer.data,buffer.used,&actor_bank) : status;
}

static HcStatus draw_actor_preview(void) {
    HcActorColorSprite sprite;
    HcStatus status = hc_actor_color_sprite(&actor_bank,HC_XBOX,session.menu.draft.color,&sprite);
    if (status != HC_OK) return status;
    if (sprite.width > 64 || sprite.height > 144) return HC_CAPACITY;
    const uint8_t *source = sprite.pixels.data;
    unsigned int x0 = 272u - sprite.width/2u;
    for (unsigned int y = 0; y < sprite.height; ++y) {
        for (unsigned int x = 0; x < sprite.width; ++x, source += 2) {
            uint16_t color = (uint16_t)((uint16_t)source[0] << 8 | source[1]);
            if (color) pixels[(56u+y)*HC_SATURN_MENU_WIDTH+x0+x] = color;
        }
    }
    return HC_OK;
}
#endif

#ifdef HC_MENU_RING_PROOF
static HcSaturnTitleScene title_scene;
static unsigned drawn_scene_frame = UINT32_MAX, scene_draws;

static HcStatus open_title_scene(void) {
    HcSaturnDiscFile file = {0};
    HcBuffer buffer = {(void *)JO_WORK_RAM_LOW, 1024u*1024u, 0};
    HcStatus status = hc_saturn_disc_open(&file, "MENURING.BIN");
    if (status == HC_OK) status = hc_saturn_disc_read(&file, 0, file.bytes, &buffer);
    hc_saturn_disc_close(&file);
    if (status == HC_OK) status = hc_saturn_title_scene_open(&title_scene, buffer.data, buffer.used);
    return status;
}
#endif

#ifdef HC_MENU_CARDS_PROOF
static HcSaturnDiscFile card_file;
static HcSaturnMenuCardIndex card_index;
static HcSaturnMenuCard card;
static unsigned char card_bytes[HC_SATURN_CARD_READ_BYTES] __attribute__((aligned(32)));
static unsigned card_map = HC_MAPS, card_reads, card_resumes;

static HcStatus open_cards(void) {
    HcBuffer buffer = {card_bytes, sizeof(card_bytes), 0};
    HcStatus status = hc_saturn_disc_open(&card_file, "MENUCARD.BIN");
    if (status == HC_OK) status = hc_saturn_disc_read(&card_file, 0, HC_SATURN_CARD_SECTOR, &buffer);
    if (status == HC_OK) status = hc_saturn_menu_cards_open(&card_index, buffer.data, buffer.used, card_file.bytes);
    return status;
}

static HcStatus update_card(void) {
    HcStatus status, resumed;
    unsigned map = session.menu.options.map;
    HcBuffer buffer = {card_bytes, sizeof(card_bytes), 0};
    if (session.menu.screen != HC_QUICK_BATTLE || card_map == map) return HC_OK;
    if (!card_index.sectors[map]) {
        card = (HcSaturnMenuCard){0};
        card_map = map;
        return HC_OK;
    }
    status = hc_saturn_menu_music_suspend(&audio);
    if (status != HC_OK) return status;
    status = hc_saturn_menu_card_load(&card_index, map, hc_saturn_disc_read, &card_file, buffer, &card);
    resumed = hc_saturn_menu_music_resume(&audio);
    if (resumed != HC_OK) return resumed;
    ++card_resumes;
    if (status != HC_OK) return status;
    ++card_reads;
    card_map = map;
    return HC_OK;
}
#endif

static HcStatus observe(const HcCapturedPads *frame) {
    static const HcUseIntent intents[HC_HUMANS] = {HC_INTENT_RELOAD, HC_INTENT_RELOAD};
    HcGameMenuBatch batch;
    HcStatus status = hc_game_input_observe(&controls, &runtime, &session, frame, intents, &batch);
    if (status != HC_OK) return status;
    ++observations;
    for (size_t i = 0; i < batch.count; ++i) {
        const HcGameMenuEvent *event = &batch.events[i];
        const HcMenuResult *result = &event->result.menu;
        status = hc_saturn_menu_audio_event(&audio, event->action, result, session.menu.note);
        if (status == HC_CAPACITY) ++events_deferred;
        else if (status != HC_OK) return status;
        status = HC_OK;
        if (event->result.command == HC_SESSION_LOAD) {
            const HcSessionLaunch *launch = &session.launch;
            ++launches;
            retail_menu_launch_export[0] = launch->generation;
            retail_menu_launch_export[1] = launch->options.map;
            retail_menu_launch_export[2] = launch->options.roster.humans;
            retail_menu_launch_export[3] = launch->options.roster.bots;
            retail_menu_launch_export[4] = launch->human_port[0];
            retail_menu_launch_export[5] = launch->human_port[1];
            /* The menu fixture has no match resources. Acknowledge the same
               generation a game backend would receive. */
            status = hc_session_loaded(&session, launch->generation, HC_SCOPE_UNRESOLVED);
            retail_menu_launch_export[6] = session.backend_status;
        } else if (result->request == HC_MENU_SAVE_PROFILE) {
            status = hc_menu_ack_profile_save(&session.menu, HC_OK);
        } else if (result->request != HC_MENU_NO_REQUEST && result->request != HC_MENU_CALIBRATE_PAD) {
            status = hc_menu_clear_request(&session.menu);
        }
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

static void frame(void) {
    const HcMenuState *menu = &session.menu;
    HcCapturedPads captured;
    HcCaptureStats stats = {0};
    HcStatus status = HC_NOT_READY, producer = HC_OK;
    unsigned index;
    bool card_changed = false;
    bool scene_changed = false;
#ifdef HC_MENU_RING_PROOF
    const HcSaturnTitleScene *scene = NULL;
    unsigned scene_frame = 0;
#endif
    if (!music_requested && jo_core_get_vblank_count() >= 16u && fault == HC_OK) {
        music_requested = true;
        music_fault = hc_saturn_menu_music_start(&audio);
    }
    if (music_requested && music_fault == HC_OK) music_fault = hc_saturn_menu_music_step(&audio);
    while (fault == HC_OK && (status = hc_saturn_pad_capture_take(&captured)) == HC_OK) fault = observe(&captured);
    if (fault == HC_OK && status != HC_NOT_READY) fault = status;
    status = hc_saturn_pad_capture_status(&stats, &producer);
    if (fault == HC_OK && status != HC_OK) fault = status;
#ifdef HC_MENU_CARDS_PROOF
    if (fault == HC_OK) {
        unsigned previous = card_map;
        status = update_card();
        if (status != HC_OK && status != HC_NOT_READY) fault = status;
        card_changed = previous != card_map;
    }
#endif
#ifdef HC_MENU_RING_PROOF
    if (fault == HC_OK && (menu->screen == HC_TITLE || menu->screen == HC_MAIN)) {
        scene = &title_scene;
        scene_frame = (jo_core_get_vblank_count() / scene->fields_per_frame) % scene->frames;
        scene_changed = scene_frame != drawn_scene_frame;
    }
#endif
    if (fault == HC_OK && (drawn_revision != menu->revision || card_changed || scene_changed)) {
#ifdef HC_MENU_RING_PROOF
        fault = hc_saturn_menu_draw_frame(&assets, menu, scene, scene_frame, pixels, HC_SATURN_MENU_PIXELS);
#else
        fault = hc_saturn_menu_draw(&assets, menu, pixels, HC_SATURN_MENU_PIXELS);
#endif
#ifdef HC_MENU_CARDS_PROOF
        if (fault == HC_OK && card.pixels && card.map == menu->options.map && menu->screen == HC_QUICK_BATTLE) {
            fault = hc_saturn_menu_draw_map_card(&card, &session, pixels, HC_SATURN_MENU_PIXELS);
        }
#endif
#ifdef HC_MENU_ACTOR_PREVIEW
        if (fault == HC_OK && menu->screen == HC_PLAYER_PROFILE) fault = draw_actor_preview();
#endif
        if (fault == HC_OK) fault = hc_saturn_menu_present(pixels, HC_SATURN_MENU_PIXELS);
        if (fault == HC_OK) {
            drawn_revision = menu->revision;
            ++draws;
#ifdef HC_MENU_RING_PROOF
            if (scene) {
                drawn_scene_frame = scene_frame;
                ++scene_draws;
            }
#endif
        }
    }
    retail_menu_export[0] = UINT32_C(0x48434d52);
    retail_menu_export[1] = 1;
    retail_menu_export[2] = observations;
    retail_menu_export[3] = menu->screen;
    retail_menu_export[4] = menu->row[menu->screen];
    retail_menu_export[5] = menu->owner;
    retail_menu_export[6] = fault;
    retail_menu_export[7] = draws;
    for (index = 0; index < HC_SATURN_MENU_SOUNDS; ++index) retail_menu_export[8 + index] = audio.events_started[index];
    retail_menu_export[12] = music_fault;
    retail_menu_export[13] = audio.music_phase;
    retail_menu_export[14] = audio.intro_starts;
    retail_menu_export[15] = audio.loop_starts;
    retail_menu_export[16] = events_deferred;
    retail_menu_export[17] = launches;
    retail_menu_export[18] = producer;
    retail_menu_export[19] = (uint32_t)stats.rejected_full;
#ifdef HC_MENU_CARDS_PROOF
    retail_menu_export[20] = card_map;
    retail_menu_export[21] = card_reads;
    retail_menu_export[22] = card_resumes;
    retail_menu_export[23] = card.pixels != NULL;
#endif
#ifdef HC_MENU_RING_PROOF
    retail_menu_export[24] = drawn_scene_frame;
    retail_menu_export[25] = scene_draws;
#endif
}

void jo_main(void) {
    const HcCalibrationPolicy policy = {12,3,3600,6,2,2,24,32,512,64,128};
    HcProfile profiles[HC_HUMANS] = {0};
    unsigned port;
    jo_core_init(JO_COLOR_Black);
    for (port = 0; port < HC_HUMANS && fault == HC_OK; ++port) {
        memcpy(profiles[port].name, "PLAYER", 7);
        profiles[port].color = 2;
        fault = hc_input_make_profile(port ? HC_PRESET_3D_PRECISION : HC_PRESET_3D_MOVE, &profiles[port].controls);
    }
    if (fault == HC_OK) fault = hc_session_init(&session, profiles, 0);
    if (fault == HC_OK) fault = hc_game_input_init(&controls, &session, &policy);
    if (fault == HC_OK) fault = hc_saturn_menu_assets_load(&assets, asset_data, sizeof(asset_data));
    if (fault == HC_OK) fault = hc_saturn_menu_audio_init(&audio, &assets, 0, 2);
#ifdef HC_MENU_ACTOR_PREVIEW
    if (fault == HC_OK) fault = open_actor_preview();
#endif
#ifdef HC_MENU_RING_PROOF
    if (fault == HC_OK) fault = open_title_scene();
#endif
#ifdef HC_MENU_CARDS_PROOF
    if (fault == HC_OK) fault = open_cards();
#endif
    if (fault == HC_OK) fault = hc_saturn_pad_capture_start();
    jo_core_add_callback(frame);
    jo_core_run();
}
