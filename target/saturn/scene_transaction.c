#include "scene_transaction.h"
#include "scene_order.h"
#include "render_profile.h"
#ifdef HC_RENDER_WORLD_CLIP
#include "render_patch_cache.h"
#endif

#include <string.h>

enum {
    DRAW_BY_REQUEST = 1, MANUAL_FLIP = 3,
    END_FETCHED = 2, COMMAND_DMA = 0, TIMEOUT_FIELDS = 8,
    DMA0_END_VECTOR = 0x4b, DMA0_END_INTERRUPT = 1u << 11,
    DMA_ILLEGAL_VECTOR = 0x4c, DMA_ILLEGAL_INTERRUPT = 1u << 12,
    DMA0_PENDING = (1u << 16) | (1u << 5) | (1u << 4)
};
enum {
    SCENE_RESERVATION = 1, SCENE_APPEND, SCENE_PAINT, SCENE_RESOLVE, SCENE_GENERATION,
    SCENE_VIEW_SEQUENCE, SCENE_VIEW_WINDOW, SCENE_VIEW_COMMAND, SCENE_VIEW_PAINT,
    SCENE_COMMAND_DMA, SCENE_DRAW_END, SCENE_FLIP, SCENE_END_ADDRESS
};

#ifdef HC_SCENE_TEST_LIST_LIMIT
enum { LIST_LIMIT = HC_SCENE_TEST_LIST_LIMIT };
#else
enum { LIST_LIMIT = HC_SATURN_SCENE_LIST_LIMIT };
#endif
_Static_assert(LIST_LIMIT >= 8 && LIST_LIMIT <= (int)HC_SATURN_SCENE_LIST_LIMIT, "Bounded physical lists");

typedef struct {
    HcSaturnScenePaint paint;
    void *context;
    uint16_t depth;
    uint8_t view;
} Paint;

typedef struct {
    jo_vdp1_command *commands;
    uint16_t *keys, *order, *scratch;
    uint8_t *views;
    uint32_t capacity, count, reserved;
    jo_vdp1_window windows[HC_VIEWS];
    HcSaturnViewCommands view_commands[HC_VIEWS];
    uint8_t windows_used[HC_VIEWS];
    uint8_t enabled, building, dma_pending, draw_pending, viewport_count, flushed_views, resolving;
    uint32_t frame_commands;
    HcStatus fault;
    HcSaturnBatchResolve resolve;
    void *resolve_context;
    Paint paints[24];
    unsigned int paint_count;
    HcSaturnSceneMetrics metrics;
} Scene;

_Static_assert(JO_VDP1_WINDOW_COUNT >= HC_VIEWS, "Scene viewport count");
_Static_assert(sizeof(jo_vdp1_command) == 32, "VDP1 command ABI");
_Static_assert(HC_SATURN_SCENE_LIST_LIMIT * sizeof(jo_vdp1_command) <= 0x8000, "Command list VRAM bound");

static Scene scene;
static jo_vdp1_command list[HC_SATURN_SCENE_LIST_LIMIT] __attribute__((aligned(4)));
static volatile uint32_t draw_ends, dma_ends, dma_faults, vertical_ends, ready_tag, flip_tag;
static volatile uint32_t draw_end_field;
static volatile uint16_t draw_end_status, draw_end_address;
static volatile uint8_t manual_init;
volatile uint32_t hc_render_published_tag, hc_render_published_field;
volatile uint32_t hc_render_scene_fault[5];
extern volatile unsigned int __jo_core_vblank_count;

static void record_fault(unsigned operation, unsigned argument)
{
    hc_render_scene_fault[0] = operation;
    hc_render_scene_fault[1] = scene.count;
    hc_render_scene_fault[2] = __jo_vdp1_current_window;
    hc_render_scene_fault[3] = argument;
    hc_render_scene_fault[4] = scene.capacity;
}

static void __attribute__((interrupt_handler)) draw_end_interrupt(void)
{
    /* A later field can reset COPR before the waiting code runs. Save the
       values associated with this draw-end event before signalling it. */
    draw_end_status = JO_VDP1_EDSR;
    draw_end_address = JO_VDP1_COPR;
    draw_end_field = __jo_core_vblank_count;
    ++draw_ends;
    __jo_core_restore_scu_mask();
}

static void __attribute__((interrupt_handler)) dma_end_interrupt(void)
{
    ++dma_ends;
    __jo_core_restore_scu_mask();
}

static void __attribute__((interrupt_handler)) dma_illegal_interrupt(void)
{
    ++dma_faults;
    __jo_core_restore_scu_mask();
}

static void __attribute__((interrupt_handler)) vertical_end_interrupt(void)
{
    if (manual_init == 1) {
        /* Enter manual mode immediately after VBlank-out and wait for its
           initial change before touching the drawing buffer. */
        JO_VDP1_FBCR = MANUAL_FLIP;
        manual_init = 2;
    } else if (manual_init == 2) {
        manual_init = 0;
    }
    ++vertical_ends;
    if (flip_tag) {
        hc_render_published_field = __jo_core_vblank_count;
        hc_render_published_tag = flip_tag;
        flip_tag = 0;
    }
    if (ready_tag) {
        JO_VDP1_FBCR = MANUAL_FLIP;
        flip_tag = ready_tag;
        ready_tag = 0;
    }
    __jo_core_restore_scu_mask();
}

static HcStatus fail(HcStatus status)
{
    scene.fault = status;
    scene.building = 0;
    return status;
}

static int wait_change(volatile uint32_t *word, uint32_t previous)
{
    uint32_t start = __jo_core_vblank_count;
    for (uint32_t spin = 0; *word == previous; ++spin) {
        if (__jo_core_vblank_count - start >= TIMEOUT_FIELDS || spin == UINT32_C(0x200000))
            return 0;
    }
    return 1;
}

size_t hc_saturn_scene_workspace(uint32_t command_capacity)
{
    if (command_capacity == 0 || command_capacity > HC_SATURN_SCENE_MAX_COMMANDS)
        return 0;
    return command_capacity * (sizeof(jo_vdp1_command) + 3u * sizeof(uint16_t) + sizeof(uint8_t));
}

HcStatus hc_saturn_scene_enable(void *arena, size_t bytes, uint32_t command_capacity)
{
    size_t needed = hc_saturn_scene_workspace(command_capacity);
    if (scene.enabled || !arena || ((uintptr_t)arena & 3u) || !needed || bytes < needed)
        return HC_INVALID_ARGUMENT;
    scene.commands = arena;
    scene.keys = (uint16_t *)(scene.commands + command_capacity);
    scene.order = scene.keys + command_capacity;
    scene.scratch = scene.order + command_capacity;
    scene.views = (uint8_t *)(scene.scratch + command_capacity);
    scene.capacity = command_capacity;
    scene.enabled = 1;

    JO_VDP1_PTMR = 0;
    manual_init = 1;
    __jo_core_set_interrupt_handler(JO_VECTOR_SPRITE_END, draw_end_interrupt);
    __jo_core_set_interrupt_handler(JO_VECTOR_VBLANK_OUT, vertical_end_interrupt);
    __jo_core_set_interrupt_handler(DMA0_END_VECTOR, dma_end_interrupt);
    __jo_core_set_interrupt_handler(DMA_ILLEGAL_VECTOR, dma_illegal_interrupt);
    __jo_core_enable_scu_interrupts(JO_SCU_INT_SPRITE_END | JO_SCU_INT_VBLANK_OUT |
                                    DMA0_END_INTERRUPT | DMA_ILLEGAL_INTERRUPT);
    while (manual_init) {
        const uint32_t field = vertical_ends;
        if (manual_init && !wait_change(&vertical_ends, field)) {
            record_fault(SCENE_FLIP, manual_init);
            return fail(HC_IO_ERROR);
        }
    }
    return HC_OK;
}

HcStatus hc_saturn_scene_begin(void)
{
    if (!scene.enabled || scene.building)
        return HC_NOT_READY;
    if (scene.fault)
        return scene.fault;
    scene.count = 0;
    scene.reserved = 0;
    scene.paint_count = 0;
    scene.viewport_count = 0;
    scene.flushed_views = 0;
    scene.frame_commands = 0;
#ifdef HC_RENDER_WORLD_CLIP
    hc_saturn_patch_clip_reset();
#endif
    memset(scene.windows_used, 0, sizeof(scene.windows_used));
    memset(scene.view_commands, 0, sizeof(scene.view_commands));
    scene.building = 1;
    return HC_OK;
}

HcStatus hc_saturn_scene_begin_views(unsigned count)
{
    if (!count || count > HC_VIEWS)
        return HC_INVALID_ARGUMENT;
    const HcStatus status = hc_saturn_scene_begin();
    if (status == HC_OK)
        scene.viewport_count = count;
    return status;
}

HcStatus hc_saturn_scene_set_batch_resolver(HcSaturnBatchResolve resolve, void *context)
{
    if (!scene.enabled || scene.building)
        return HC_NOT_READY;
    if (scene.fault)
        return scene.fault;
    scene.resolve = resolve;
    scene.resolve_context = context;
    return HC_OK;
}

static int same_window(const jo_vdp1_window *a, const jo_vdp1_window *b)
{
    return a->left == b->left && a->top == b->top && a->right == b->right &&
           a->bottom == b->bottom && a->origin_x == b->origin_x && a->origin_y == b->origin_y;
}

static HcStatus record_window(unsigned int view)
{
    const jo_vdp1_window *window = &__jo_vdp1_windows[view];
    if (scene.windows_used[view] && !same_window(window, &scene.windows[view]))
        return fail(HC_INTEGRITY);
    scene.windows[view] = *window;
    scene.windows_used[view] = 1;
    return HC_OK;
}

static void commit(unsigned int used)
{
    int view = __jo_vdp1_current_window;
    if (!scene.building)
        return;
    if (used > scene.reserved || view < 0 || view >= HC_VIEWS) {
        fail(HC_INTEGRITY);
        return;
    }
    scene.reserved = 0;
    if (!used || record_window((unsigned int)view) != HC_OK)
        return;
    HcSaturnViewCommands *range = &scene.view_commands[view];
    if (!range->count) range->first = scene.count;
    memset(scene.views + scene.count, view, used);
    scene.count += used;
    range->end = scene.count;
    range->count += used;
}

jo_vdp1_command *hc_saturn_scene_reserve(unsigned int count, unsigned short **keys, unsigned int *reserved)
{
    unsigned int available;
    if (!scene.enabled)
        return __jo_vdp1_reserve_commands(count, keys, reserved);
    if (!scene.building || scene.reserved) {
        fail(HC_INTEGRITY);
        *keys = scene.keys;
        *reserved = 0;
        return scene.commands;
    }
    available = scene.capacity - scene.count;
    scene.reserved = count < available ? count : available;
    *keys = scene.keys + scene.count;
    *reserved = scene.reserved;
    return scene.commands + scene.count;
}

void hc_saturn_scene_commit(unsigned int used)
{
    if (!scene.enabled)
        __jo_vdp1_commit_commands(used);
    else
        commit(used);
}

jo_vdp1_command *hc_saturn_scene_add(jo_fixed z)
{
    jo_vdp1_command *result;
    int depth;
    if (!scene.enabled)
        return __jo_vdp1_add_command(z);
    if (!scene.building || scene.reserved) {
        fail(HC_INTEGRITY);
        return NULL;
    }
    if (scene.count == scene.capacity) {
        record_fault(SCENE_RESERVATION, 1);
        fail(HC_CAPACITY);
        return NULL;
    }
    result = scene.commands + scene.count;
    memset(result, 0, sizeof(*result));
    depth = JO_FIXED_TO_INT(z) + __jo_vdp1_depth_bias;
    scene.keys[scene.count] = depth < 0 ? 0 : depth > JO_VDP1_MAX_KEY ? JO_VDP1_MAX_KEY : (uint16_t)depth;
    scene.reserved = 1;
    commit(1);
    return scene.building ? result : NULL;
}

HcStatus hc_saturn_scene_append(const jo_vdp1_command *command, uint16_t depth)
{
    jo_vdp1_command *at;
    if (!command)
        return HC_INVALID_ARGUMENT;
    if (!scene.enabled || !scene.building)
        return scene.fault ? scene.fault : HC_NOT_READY;
    if (scene.count == scene.capacity) {
        record_fault(SCENE_APPEND, 1);
        return fail(HC_CAPACITY);
    }
    if (scene.reserved)
        return fail(HC_INTEGRITY);
    at = scene.commands + scene.count;
    *at = *command;
    scene.keys[scene.count] = depth;
    scene.reserved = 1;
    commit(1);
    return scene.fault;
}

uint32_t hc_saturn_scene_command_mark(void)
{
    return scene.count;
}

bool hc_saturn_scene_copy_commands(uint32_t first, HcBuffer *snapshot)
{
    if (!snapshot || !snapshot->data || !scene.building || scene.resolving ||
        scene.reserved || first > scene.count)
        return false;
    const uint32_t count = scene.count - first;
    const size_t command_bytes = count * sizeof(*scene.commands);
    const size_t key_bytes = count * sizeof(*scene.keys);
    const int view = __jo_vdp1_current_window;
    if (command_bytes + key_bytes > snapshot->capacity || view < 0 || view >= HC_VIEWS)
        return false;
    const HcSaturnViewCommands *range = &scene.view_commands[view];
    if (count && (range->end != scene.count || range->count != range->end - range->first ||
                  first < range->first))
        return false;
    memcpy(snapshot->data, scene.commands + first, command_bytes);
    memcpy((uint8_t *)snapshot->data + command_bytes, scene.keys + first, key_bytes);
    snapshot->used = command_bytes + key_bytes;
    return true;
}

HcStatus hc_saturn_scene_replay_commands(const HcBuffer *snapshot)
{
    const size_t stride = sizeof(*scene.commands) + sizeof(*scene.keys);
    if (!snapshot || !snapshot->data || snapshot->used > snapshot->capacity || snapshot->used % stride)
        return HC_INVALID_ARGUMENT;
    if (!scene.building || scene.resolving || scene.reserved)
        return scene.fault ? scene.fault : HC_NOT_READY;
    const size_t count = snapshot->used / stride;
    if (!count) return HC_OK;
    if (count > scene.capacity - scene.count)
        return HC_CAPACITY;
    const size_t command_bytes = count * sizeof(*scene.commands);
    memcpy(scene.commands + scene.count, snapshot->data, command_bytes);
    memcpy(scene.keys + scene.count, (const uint8_t *)snapshot->data + command_bytes,
           count * sizeof(*scene.keys));
    scene.reserved = count;
    commit(count);
    return scene.fault;
}

HcStatus hc_saturn_scene_paint(HcSaturnScenePaint paint, void *context, uint16_t depth)
{
    int view = __jo_vdp1_current_window;
    if (!paint) return HC_INVALID_ARGUMENT;
    if (!scene.enabled || !scene.building) return scene.fault ? scene.fault : HC_NOT_READY;
    if (scene.reserved || view < 0 || view >= HC_VIEWS) return fail(HC_INTEGRITY);
    if (scene.paint_count == sizeof(scene.paints) / sizeof(*scene.paints)) {
        record_fault(SCENE_PAINT, scene.paint_count);
        return fail(HC_CAPACITY);
    }
    HcStatus status = record_window((unsigned int)view);
    if (status != HC_OK) return status;
    unsigned int at = scene.paint_count++;
    while (at && (scene.paints[at-1].view > view ||
                  (scene.paints[at-1].view == view && scene.paints[at-1].depth < depth))) {
        scene.paints[at] = scene.paints[at-1];
        --at;
    }
    scene.paints[at] = (Paint){paint, context, depth, (uint8_t)view};
    return HC_OK;
}

static int coordinate_pair(int x, int y)
{
    return (unsigned int)(x + 1024) < 2048u && (unsigned int)(y + 1024) < 2048u;
}

static inline int valid_command(const jo_vdp1_command *command, int require_texture)
{
    const unsigned kind = command->ctrl & 15u;
    if ((command->ctrl & 0xf000u) || command->link || !coordinate_pair(command->xa, command->ya) ||
        (require_texture && kind <= JO_VDP1_CMD_DISTORTED_SPRITE &&
         command->srca < JO_VDP1_TEXTURE_DEF_BASE_ADDRESS / 8u))
        return 0;
    switch (kind) {
    case JO_VDP1_CMD_NORMAL_SPRITE:
        return 1;
    case JO_VDP1_CMD_SCALED_SPRITE:
        return command->ctrl & 0x0f00u ? coordinate_pair(command->xb, command->yb) :
                                         coordinate_pair(command->xc, command->yc);
    case JO_VDP1_CMD_LINE:
        return coordinate_pair(command->xb, command->yb);
    case JO_VDP1_CMD_DISTORTED_SPRITE:
    case JO_VDP1_CMD_POLYGON:
    case JO_VDP1_CMD_POLYLINE:
        return coordinate_pair(command->xb, command->yb) && coordinate_pair(command->xc, command->yc) &&
               coordinate_pair(command->xd, command->yd);
    default:
        return 0;
    }
}

static void system_clip(unsigned int *used, int right, int bottom)
{
    list[(*used)++] = (jo_vdp1_command){.ctrl = JO_VDP1_CMD_SYSTEM_CLIP, .xc = right, .yc = bottom};
}

static void clear_back(unsigned int *used, int right, int bottom)
{
    list[(*used)++] = (jo_vdp1_command){.ctrl = JO_VDP1_CMD_LOCAL_COORD};
    list[(*used)++] = (jo_vdp1_command){.ctrl = JO_VDP1_CMD_POLYGON, .pmod = 0x00c0,
                                      .xb = right, .xc = right, .yc = bottom, .yd = bottom};
}

static void view_header(unsigned int *used, const jo_vdp1_window *w)
{
    list[(*used)++] = (jo_vdp1_command){.ctrl = JO_VDP1_CMD_USER_CLIP, .xa = w->left,
                                      .ya = w->top, .xc = w->right, .yc = w->bottom};
    list[(*used)++] = (jo_vdp1_command){.ctrl = JO_VDP1_CMD_LOCAL_COORD,
                                      .xa = w->origin_x, .ya = w->origin_y};
}

static int wait_dma(void)
{
    uint32_t start = __jo_core_vblank_count;
    for (uint32_t spin = 0; JO_SCU_DMA_STATUS & DMA0_PENDING; ++spin) {
        if (__jo_core_vblank_count - start >= TIMEOUT_FIELDS || spin == UINT32_C(0x200000))
            return 0;
    }
    return 1;
}

static HcStatus draw_batch(unsigned int used)
{
    uint32_t field = __jo_core_vblank_count;
    uint32_t ends;
    uint32_t start = hc_render_profile_time();
    if (!wait_dma()) {
        record_fault(SCENE_COMMAND_DMA, JO_SCU_DMA_STATUS);
        return HC_IO_ERROR;
    }
    jo_dma_wait();
#ifdef HC_SCENE_DIAGNOSTIC_END_TEST
    extern void hc_saturn_diagnostic_commands(jo_vdp1_command *, unsigned, unsigned);
    hc_saturn_diagnostic_commands(list, used, scene.metrics.batches);
#endif
    const uint32_t previous_ends = dma_ends, previous_faults = dma_faults;
    JO_SCU_DMA_ENABLE(COMMAND_DMA) = 0;
    JO_SCU_DMA_READ(COMMAND_DMA) = (uintptr_t)list;
    JO_SCU_DMA_WRITE(COMMAND_DMA) = JO_VDP1_VRAM;
    JO_SCU_DMA_COUNT(COMMAND_DMA) = used * sizeof(*list);
    JO_SCU_DMA_ADD(COMMAND_DMA) = JO_SCU_DMA_ADD_READ4_WRITE2;
    JO_SCU_DMA_MODE(COMMAND_DMA) = JO_SCU_DMA_MODE_DIRECT;
    scene.dma_pending = 1;
    JO_SCU_DMA_ENABLE(COMMAND_DMA) = JO_SCU_DMA_ENABLE_START;
    /* An idle operation flag immediately after START does not prove that
       the transfer ran. Require the completion of this command upload. */
    if (!wait_change(&dma_ends, previous_ends) || !wait_dma() || dma_faults != previous_faults) {
        record_fault(SCENE_COMMAND_DMA, JO_SCU_DMA_STATUS);
        return HC_IO_ERROR;
    }
    scene.dma_pending = 0;
    scene.metrics.dma_wait_fields += __jo_core_vblank_count - field;
    hc_render_profile_add(HC_PROFILE_DMA,start);

    start = hc_render_profile_time();
    field = __jo_core_vblank_count;
    ends = draw_ends;
    scene.draw_pending = 1;
    JO_VDP1_PTMR = DRAW_BY_REQUEST;
    if (!wait_change(&draw_ends, ends)) {
        record_fault(SCENE_DRAW_END, JO_VDP1_EDSR);
        return HC_IO_ERROR;
    }
    scene.draw_pending = 0;
    const unsigned end_status = draw_end_status;
    if (!(end_status & END_FETCHED)) {
        record_fault(SCENE_DRAW_END, end_status);
        return HC_IO_ERROR;
    }
    const unsigned end_address = draw_end_address;
    const unsigned expected_end = (used - 1u) * (sizeof(*list) / 8u);
    if (end_address != expected_end) {
        /* The pinned emulator clears COPR on VBlank-in, even in manual
           mode. A nonzero unexpected address still identifies an early end. */
        const volatile jo_vdp1_command *uploaded = (const volatile jo_vdp1_command *)JO_VDP1_VRAM;
        if (end_address || draw_end_field == field || uploaded[0].ctrl != JO_VDP1_CMD_SYSTEM_CLIP ||
            uploaded[used - 1u].ctrl != JO_VDP1_CMD_END) {
            record_fault(SCENE_END_ADDRESS, (expected_end << 16) | end_address);
            return HC_INTEGRITY;
        }
    }
    scene.metrics.draw_wait_fields += __jo_core_vblank_count - field;
    hc_render_profile_add(HC_PROFILE_VDP1,start);
    ++scene.metrics.batches;
    if (used > scene.metrics.maximum_list)
        scene.metrics.maximum_list = used;
    return HC_OK;
}

static HcStatus draw_range(unsigned int view, const uint16_t *order, uint32_t start, uint32_t end,
                           int right, int bottom, int *first)
{
    while (start < end || *first) {
        unsigned int used = 0;
        system_clip(&used, right, bottom);
        if (*first) {
            clear_back(&used, right, bottom);
            *first = 0;
        }
        if (start < end) {
            view_header(&used, &scene.windows[view]);
            unsigned int draw_start = used;
#ifdef HC_RENDER_WORLD_CLIP
            unsigned clipped = 0;
            while (start < end && used < LIST_LIMIT - 1 && clipped < HC_SATURN_PATCHES_PER_CLIP_BATCH) {
                const jo_vdp1_command *command = &scene.commands[order[start++]];
                clipped += command->reserved != 0;
                list[used++] = *command;
            }
#else
            while (start < end && used < LIST_LIMIT - 1)
                list[used++] = scene.commands[order[start++]];
#endif
            if (scene.resolve) {
                scene.resolving = 1;
                HcStatus status = scene.resolve(scene.resolve_context, list + draw_start, used - draw_start);
                scene.resolving = 0;
                if (status == HC_CAPACITY) record_fault(SCENE_RESOLVE, used - draw_start);
                if (status != HC_OK) return status;
                for (unsigned int j = draw_start; j < used; ++j)
                    if (!valid_command(list + j, 1))
                        return HC_INTEGRITY;
            }
        }
        list[used++] = (jo_vdp1_command){.ctrl = JO_VDP1_CMD_END};
        HcStatus status = draw_batch(used);
        if (status != HC_OK) return status;
    }
    return HC_OK;
}

static uint32_t depth_boundary(const uint16_t *order, uint32_t first, uint32_t end, uint16_t depth)
{
    while (first < end) {
        uint32_t mid = first + (end - first) / 2;
        if (scene.keys[order[mid]] >= depth) first = mid + 1;
        else end = mid;
    }
    return first;
}

static HcStatus draw_view(unsigned view, unsigned *paint_index, int right, int bottom, int *first)
{
    const uint32_t sort_start = hc_render_profile_time();
    const HcSaturnViewCommands range = scene.view_commands[view];
    const uint16_t *order = hc_saturn_order_view(scene.keys,scene.views,range,view,scene.order,scene.scratch);
    hc_render_profile_add(HC_PROFILE_SORT,sort_start);
    uint32_t start = 0;
    while (*paint_index < scene.paint_count && scene.paints[*paint_index].view == view) {
        const Paint *paint = &scene.paints[(*paint_index)++];
        const uint32_t end = depth_boundary(order, start, range.count, paint->depth);
        HcStatus status = draw_range(view, order, start, end, right, bottom, first);
        if (status == HC_OK) {
            const uint32_t paint_start = hc_render_profile_time();
            status = paint->paint(paint->context, &scene.windows[view]);
            hc_render_profile_add(HC_PROFILE_PAINT,paint_start);
        }
        if (status != HC_OK) return status;
        start = end;
    }
    return draw_range(view, order, start, range.count, right, bottom, first);
}

HcStatus hc_saturn_scene_submit(void)
{
    unsigned int paint_index = 0;
    int right = __jo_vdp1_system_clip_right, bottom = __jo_vdp1_system_clip_bottom;
    int first = 1;
    HcStatus status;
    if (scene.fault)
        return scene.fault;
    if (!scene.building)
        return HC_NOT_READY;
    if (scene.viewport_count) {
        if (scene.count || scene.paint_count || scene.reserved ||
            scene.flushed_views != (1u << scene.viewport_count) - 1u) {
            record_fault(SCENE_VIEW_SEQUENCE, scene.flushed_views);
            return fail(HC_INTEGRITY);
        }
        scene.building = 0;
        scene.metrics.commands = scene.frame_commands;
        ++scene.metrics.completed;
        ready_tag = scene.metrics.completed;
        return HC_OK;
    }
    if (scene.reserved || right < 0 || right >= 512 || bottom < 0 || bottom >= 256)
        return fail(HC_INTEGRITY);
    if (scene.metrics.completed == UINT32_MAX) {
        record_fault(SCENE_GENERATION, scene.metrics.completed);
        return fail(HC_CAPACITY);
    }
    const int split = scene.windows_used[0] && scene.windows_used[1];
    for (uint32_t i = 0; i < scene.count; ++i)
        if (!valid_command(scene.commands + i, !scene.resolve) ||
            (split && (scene.commands[i].pmod & (3u << 9)) != JO_VDP1_WINDOW_IN))
            return fail(HC_INTEGRITY);
    for (unsigned int v = 0; v < HC_VIEWS; ++v) {
        const jo_vdp1_window *w = &scene.windows[v];
        if (scene.windows_used[v] && (w->left < 0 || w->top < 0 || w->right < w->left ||
                                     w->bottom < w->top || w->right > right || w->bottom > bottom))
            return fail(HC_INTEGRITY);
    }
    if (split) {
        const jo_vdp1_window *a = &scene.windows[0], *b = &scene.windows[1];
        if (a->left <= b->right && b->left <= a->right && a->top <= b->bottom && b->top <= a->bottom)
            return fail(HC_INTEGRITY);
    }
    scene.building = 0;
    const uint32_t flip_start = hc_render_profile_time();
    status = hc_saturn_scene_wait_published();
    hc_render_profile_add(HC_PROFILE_FLIP,flip_start);
    if (status != HC_OK)
        return status;
    scene.metrics.commands = scene.count;
    scene.metrics.batches = 0;
    scene.metrics.maximum_list = 0;
    for (unsigned int v = 0; v < HC_VIEWS; ++v) {
        if (!scene.windows_used[v])
            continue;
        status = draw_view(v, &paint_index, right, bottom, &first);
        if (status != HC_OK) return fail(status);
    }
    if (first) {
        status = draw_range(0, NULL, 0, 0, right, bottom, &first);
        if (status != HC_OK) return fail(status);
    }
    ++scene.metrics.completed;
    ready_tag = scene.metrics.completed;
    return HC_OK;
}

HcStatus hc_saturn_scene_flush_view(unsigned view)
{
    if (scene.fault)
        return scene.fault;
    if (!scene.building)
        return HC_NOT_READY;
    if (view >= scene.viewport_count || scene.reserved || scene.flushed_views != (1u << view) - 1u ||
        __jo_vdp1_current_window != (int)view) {
        record_fault(SCENE_VIEW_SEQUENCE, view);
        return fail(HC_INTEGRITY);
    }
    /* A viewport looking out of the world can legitimately emit zero commands. */
    if (record_window(view) != HC_OK) {
        record_fault(SCENE_VIEW_WINDOW, view);
        return scene.fault;
    }
    const int right = __jo_vdp1_system_clip_right, bottom = __jo_vdp1_system_clip_bottom;
    const jo_vdp1_window *window = &scene.windows[view];
    if (right < 0 || right >= 512 || bottom < 0 || bottom >= 256 ||
        window->left < 0 || window->top < 0 || window->right < window->left ||
        window->bottom < window->top || window->right > right || window->bottom > bottom ||
        (view && scene.windows[view - 1].bottom >= window->top) ||
        scene.view_commands[view].count != scene.count) {
        record_fault(SCENE_VIEW_WINDOW, view);
        return fail(HC_INTEGRITY);
    }
    for (uint32_t i = 0; i < scene.count; ++i) {
        if (!valid_command(scene.commands + i, !scene.resolve) ||
            (scene.commands[i].pmod & (3u << 9)) != JO_VDP1_WINDOW_IN) {
            record_fault(SCENE_VIEW_COMMAND, i);
            return fail(HC_INTEGRITY);
        }
    }
    for (unsigned i = 0; i < scene.paint_count; ++i) {
        if (scene.paints[i].view != view) {
            record_fault(SCENE_VIEW_PAINT, i);
            return fail(HC_INTEGRITY);
        }
    }
    int first = !scene.flushed_views;
    if (first) {
        if (scene.metrics.completed == UINT32_MAX) {
            record_fault(SCENE_GENERATION, scene.metrics.completed);
            return fail(HC_CAPACITY);
        }
        const uint32_t flip_start = hc_render_profile_time();
        const HcStatus status = hc_saturn_scene_wait_published();
        hc_render_profile_add(HC_PROFILE_FLIP,flip_start);
        if (status != HC_OK)
            return status;
        scene.metrics.batches = 0;
        scene.metrics.maximum_list = 0;
    }
    unsigned paint_index = 0;
    const HcStatus status = draw_view(view, &paint_index, right, bottom, &first);
    if (status != HC_OK)
        return fail(status);
    scene.frame_commands += scene.count;
    scene.flushed_views |= 1u << view;
    scene.count = 0;
    scene.paint_count = 0;
    memset(scene.view_commands, 0, sizeof(scene.view_commands));
    return HC_OK;
}

HcStatus hc_saturn_scene_wait_published(void)
{
    uint32_t field = __jo_core_vblank_count, published = hc_render_published_tag;
    if (!scene.enabled)
        return HC_NOT_READY;
    if (scene.fault)
        return scene.fault;
    if (published != scene.metrics.completed && !wait_change(&hc_render_published_tag, published))
        return fail(HC_IO_ERROR);
    scene.metrics.flip_wait_fields += __jo_core_vblank_count - field;
    return HC_OK;
}

HcStatus hc_saturn_scene_recover(void)
{
    if (!scene.enabled)
        return HC_NOT_READY;
    /* A missed completion interrupt leaves command or texture ownership
       uncertain. Leave the display alone until hardware is reset. */
    if (manual_init || scene.dma_pending || scene.draw_pending || !wait_dma())
        return fail(HC_IO_ERROR);
    const uint32_t published = hc_render_published_tag;
    if (published != scene.metrics.completed && !wait_change(&hc_render_published_tag, published))
        return fail(HC_IO_ERROR);
    if (hc_render_published_tag != scene.metrics.completed)
        return fail(HC_INTEGRITY);
    jo_dma_wait();
    hc_saturn_scene_abort();
    scene.resolve = NULL;
    scene.resolve_context = NULL;
    scene.fault = HC_OK;
    HcStatus status = hc_saturn_scene_begin();
    if (status == HC_OK) status = hc_saturn_scene_submit();
    if (status == HC_OK) status = hc_saturn_scene_wait_published();
#ifdef HC_SCENE_DIAGNOSTIC_END_TEST
    if (status == HC_OK)
        for (unsigned i = 0; i < sizeof(hc_render_scene_fault) / sizeof(*hc_render_scene_fault); ++i)
            hc_render_scene_fault[i] = 0;
#endif
    return status;
}

void hc_saturn_scene_abort(void)
{
    scene.building = 0;
    scene.count = 0;
    scene.reserved = 0;
    scene.paint_count = 0;
    scene.viewport_count = 0;
    scene.flushed_views = 0;
}

HcSaturnSceneMetrics hc_saturn_scene_metrics(void)
{
    HcSaturnSceneMetrics metrics = scene.metrics;
    metrics.published = hc_render_published_tag;
    return metrics;
}
HcStatus hc_saturn_scene_status(void) { return scene.fault; }
int hc_saturn_scene_is_building(void) { return scene.building && !scene.resolving; }

void hc_saturn_scene_core_end(void)
{
    if (!scene.enabled)
        __jo_vdp1_end_frame();
}

void hc_saturn_scene_core_vblank(void)
{
    if (!scene.enabled)
        __jo_vdp1_vblank();
}
