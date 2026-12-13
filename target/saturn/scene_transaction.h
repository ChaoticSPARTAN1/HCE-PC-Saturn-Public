#ifndef HC_SATURN_SCENE_TRANSACTION_H
#define HC_SATURN_SCENE_TRANSACTION_H

#include <jo/jo.h>
#include <jo/vdp1_command_pipeline.h>
#include "hc/core.h"

enum { HC_SATURN_SCENE_LIST_LIMIT = 993, HC_SATURN_SCENE_MAX_COMMANDS = 16384 };

typedef struct {
    uint32_t commands, batches, maximum_list, completed, published;
    uint32_t dma_wait_fields, draw_wait_fields, flip_wait_fields;
} HcSaturnSceneMetrics;

/* Runs after earlier batches finish drawing, before this list's DMA.
   Commands include draw entries only. Return failure to retain the front. */
typedef HcStatus (*HcSaturnBatchResolve)(void *, jo_vdp1_command *, size_t);
typedef HcStatus (*HcSaturnScenePaint)(void *, const jo_vdp1_window *);

/* Arena is exclusive, 4-byte-aligned Work RAM. Enable after jo_core_init and
   before any Jo scene submission. The transaction owns VDP1 until reset. */
size_t hc_saturn_scene_workspace(uint32_t command_capacity);
HcStatus hc_saturn_scene_resize_idle(size_t bytes, uint32_t command_capacity);
HcStatus hc_saturn_scene_enable(void *arena, size_t bytes, uint32_t command_capacity);
HcStatus hc_saturn_scene_set_batch_resolver(HcSaturnBatchResolve resolve, void *context);
HcStatus hc_saturn_scene_set_batch_limit(uint32_t max_draws);
HcStatus hc_saturn_scene_begin(void);
/* Begin a frame with an exact number of sequential, nonoverlapping windows.
   Submit checks that all declared windows were flushed. */
HcStatus hc_saturn_scene_begin_views(unsigned count);
/* Append a sequential draw command. Texture and Gouraud references remain
   resident and immutable until submit returns, including all later batches. */
HcStatus hc_saturn_scene_append(const jo_vdp1_command *command, uint16_t depth);
/* Cache an unchanged run of logical world commands before batch resolution.
   The caller must keep map resources and the projection identical on replay. */
uint32_t hc_saturn_scene_command_mark(void);
bool hc_saturn_scene_copy_commands(uint32_t first, HcBuffer *snapshot);
HcStatus hc_saturn_scene_replay_commands(const HcBuffer *snapshot);
/* Paint the drawing framebuffer while VDP1 is idle, after geometry at this
   depth and before nearer geometry. The context lives until submit returns. */
HcStatus hc_saturn_scene_paint(HcSaturnScenePaint paint, void *context, uint16_t depth);
/* Waits for all draw batches, then queues the complete back buffer for the
   next legal flip. Subsequent CPU preparation can overlap the pending flip. */
HcStatus hc_saturn_scene_submit(void);
/* Draw one complete window into the unpublished backbuffer and reuse the
   command arena. Flush nonoverlapping top-to-bottom windows from view zero.
   Every staged window must be flushed before submit publishes the scene. */
HcStatus hc_saturn_scene_flush_view(unsigned view);
HcStatus hc_saturn_scene_wait_published(void);
/* Discard uncommitted work, release the resolver and fence a complete blank
   frame before releasing map resources. The previous front remains visible
   until the blank publishes. An unfinished draw or DMA fails closed. */
HcStatus hc_saturn_scene_recover(void);
/* Abort an unsubmitted frame. Its staged commands were never sent to VDP1. */
void hc_saturn_scene_abort(void);
HcSaturnSceneMetrics hc_saturn_scene_metrics(void);
HcStatus hc_saturn_scene_status(void);
int hc_saturn_scene_is_building(void);

/* Build-time redirects for Jo core.c and 3d.c. */
void hc_saturn_scene_core_end(void);
void hc_saturn_scene_core_vblank(void);
/* For the VBlank-in callback only. */
int hc_saturn_scene_on_next_scan(uint32_t tag);
jo_vdp1_command *hc_saturn_scene_reserve(unsigned int count, unsigned short **keys, unsigned int *reserved);
void hc_saturn_scene_commit(unsigned int used);
jo_vdp1_command *hc_saturn_scene_add(jo_fixed z);

extern volatile uint32_t hc_render_published_tag, hc_render_published_field;

#endif
