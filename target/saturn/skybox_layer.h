#ifndef HC_SATURN_SKYBOX_LAYER_H
#define HC_SATURN_SKYBOX_LAYER_H

#include "hc/core.h"

#include <jo/jo.h>
#include <stdbool.h>
#include <stdint.h>

/* Stream the active map's owned 360-degree skybox panorama from SKYBOX.HCB
   directly into VDP2 VRAM_B0 (128 KB) and VDP2 CRAM bank 1 (512 B).
   Uses zero High Work RAM and zero VDP1 VRAM. Enclosed maps return HC_OK
   with hc_saturn_skybox_active() == false. */
HcStatus hc_saturn_skybox_open(unsigned map, HcBuffer scratch);
void hc_saturn_skybox_close(void);
bool hc_saturn_skybox_active(void);

/* Extract Halo yaw (0..65535 CCW) and pitch (-16384..+16384) directly from a
   rendered Jo camera so 1P, 3P vehicle, and death cameras stay phase-locked. */
void hc_saturn_skybox_angles_from_camera(const jo_camera *cam,
                                         uint16_t *yaw_out, int16_t *pitch_out);

/* Snapshot the camera used by the scene being drawn, including sequential views.
   The VBlank state can still describe the previously displayed scene. */
void hc_sky_paint_camera(unsigned view, uint16_t yaw, int16_t pitch);
uint16_t hc_sky_paint_pixel(const jo_vdp1_window *window, int x, int y);

typedef struct {
    int16_t left, top;
    uint16_t srca, lut;
    uint8_t width, height, tex_width, tex_height, flip_x, flip_y;
} HcSkyGlow;

HcStatus hc_sky_paint_glow(void *context, const jo_vdp1_window *w);

/* Stage VDP2 LSTA0 scroll parameters for atomic VBlank application once VDP1
   publishes scene_tag (scene_tag == 0 applies on the next VBlank). */
void hc_saturn_skybox_stage(unsigned views, const uint16_t yaws[HC_VIEWS],
                            const int16_t pitches[HC_VIEWS], uint32_t scene_tag);

/* Compatibility wrapper: stage scroll parameters for the next VBlank (tag = 0). */
void hc_saturn_skybox_update(unsigned views, const uint16_t yaws[HC_VIEWS],
                             const int16_t pitches[HC_VIEWS]);

/* Apply VDP2 NBG0 hardware registers and any ready staged LSTA0 table during VBlank. */
void hc_saturn_skybox_vblank(void);

/* Diagnostic counters: [0]=active, [1]=sky_id, [2]=open_count, [3]=update_count. */
extern volatile uint32_t hc_skybox_probe[4];

#endif
