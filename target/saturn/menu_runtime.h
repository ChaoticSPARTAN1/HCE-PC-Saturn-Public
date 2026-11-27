#ifndef HC_SATURN_MENU_RUNTIME_H
#define HC_SATURN_MENU_RUNTIME_H

#include <jo/jo.h>
#include "hc/input_calibration.h"
#include "hc/menu.h"
#include "hc/session.h"
#include "hc/sim.h"
#include "menu_mapcards.h"

enum { HC_SATURN_MENU_WIDTH = 320, HC_SATURN_MENU_HEIGHT = 224,
       HC_SATURN_MENU_PIXELS = HC_SATURN_MENU_WIDTH * HC_SATURN_MENU_HEIGHT,
       HC_SATURN_MENU_SOUNDS = 4, HC_SATURN_MENU_MAX_ASSET_BYTES = 256 * 1024 };

typedef struct {
    const unsigned char *data;
    size_t bytes;
    unsigned frames, fields_per_frame;
    const volatile uint32_t *spill;
    size_t resident_bytes;
    uint32_t *scratch;
    size_t scratch_bytes;
} HcSaturnTitleScene;

typedef struct {
    const unsigned char *data;
    size_t bytes;
    int leading_width, baseline;
} HcSaturnMenuAssets;

enum { HC_SATURN_MATCH_MENU_FONT_BYTES = 7584 };

typedef struct {
    jo_sound sounds[HC_SATURN_MENU_SOUNDS];
    uint32_t events_started[HC_SATURN_MENU_SOUNDS];
    uint32_t music_wait_started, intro_starts, loop_starts;
    uint8_t first_channel, channel_count, initialized, music_phase, music_resume_phase;
} HcSaturnMenuAudio;

/* Asset storage is caller-owned, 32-byte aligned and immutable until menu
   drawing/audio end. Load only with the CD drive in data mode. */
HcStatus hc_saturn_menu_assets_open(HcSaturnMenuAssets *, const void *, size_t bytes);
HcStatus hc_saturn_menu_assets_load(HcSaturnMenuAssets *, void *, size_t capacity);

/* Backdrop storage stays immutable and caller-owned until drawing ends. */
HcStatus hc_saturn_title_scene_open(HcSaturnTitleScene *, const void *, size_t);
/* An aligned prefix in work RAM owns the index; an aligned suffix in sound RAM
   is only read a longword at a time. Scratch is required for frames in the suffix. */
HcStatus hc_saturn_title_scene_open_split(HcSaturnTitleScene *, const void *, size_t,
                                         const volatile uint32_t *, size_t, HcBuffer);
HcStatus hc_saturn_menu_draw_frame(const HcSaturnMenuAssets *, const HcMenuState *,
                                  const HcSaturnTitleScene *, unsigned frame, uint16_t *, size_t);

/* Composition is separate from display ownership. Supply a naturally aligned
   320x224 RGB555 surface. The caller restores its gameplay layers on exit. */
HcStatus hc_saturn_menu_draw(const HcSaturnMenuAssets *, const HcMenuState *, uint16_t *, size_t pixel_count);
HcStatus hc_saturn_menu_panel(const HcSaturnMenuAssets *, const char *title, const char *const *rows,
                             unsigned count, int selected, uint16_t *, size_t pixel_count);
HcStatus hc_saturn_menu_draw_session(const HcSaturnMenuAssets *, const HcSession *, const HcMatch *,
                                    uint16_t *, size_t pixel_count);
HcStatus hc_saturn_menu_draw_session_frame(const HcSaturnMenuAssets *, const HcSession *, const HcMatch *,
                                          const HcSaturnTitleScene *, unsigned frame, uint16_t *, size_t pixel_count);
HcStatus hc_saturn_match_menu_font(HcSaturnMenuAssets *, const HcSaturnMenuAssets *, HcBuffer);
int hc_saturn_menu_text_width(const HcSaturnMenuAssets *, const char *);
typedef void (*HcSaturnTextPixel)(void *, int x, int y, uint16_t color, unsigned alpha);
void hc_saturn_menu_text_pixels(const HcSaturnMenuAssets *, int x, int y, const char *text,
                                uint16_t color, HcSaturnTextPixel, void *context);
HcStatus hc_saturn_match_menu_present(const HcSaturnMenuAssets *, const HcSession *, const HcMatch *,
                                      const HcInputCalibration *);
HcStatus hc_saturn_menu_draw_calibration(const HcSaturnMenuAssets *, const HcInputCalibration *,
                                        uint16_t *, size_t pixel_count);
HcStatus hc_saturn_menu_draw_map_card(const HcSaturnMenuCard *, const HcSession *, uint16_t *, size_t pixel_count);
HcStatus hc_saturn_menu_present(uint16_t *, size_t pixel_count);

/* Reserve contiguous logical SCSP channels for menu events. The PCM is
   uploaded to the menu partition in sound_layout.h and bypasses Jo's dynamic
   allocator. Call event only after an accepted owner menu action. */
HcStatus hc_saturn_menu_audio_init(HcSaturnMenuAudio *, const HcSaturnMenuAssets *, unsigned first_channel, unsigned channel_count);
HcStatus hc_saturn_menu_audio_event(HcSaturnMenuAudio *, HcMenuAction, const HcMenuResult *, HcMenuNote);
HcStatus hc_saturn_menu_music_start(HcSaturnMenuAudio *);
HcStatus hc_saturn_menu_music_step(HcSaturnMenuAudio *);
/* Pause before a serialized CD data operation. Resume also after a failed read.
   NOT_READY means the drive is still starting or resuming title playback. */
HcStatus hc_saturn_menu_music_suspend(HcSaturnMenuAudio *);
HcStatus hc_saturn_menu_music_resume(HcSaturnMenuAudio *);
void hc_saturn_menu_music_stop(HcSaturnMenuAudio *);
void hc_saturn_menu_audio_stop(HcSaturnMenuAudio *);

#endif
