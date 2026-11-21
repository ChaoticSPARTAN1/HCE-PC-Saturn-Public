#include <jo/jo.h>
#include "hc/input.h"

/* Platform fixture only. These primitives are not game artwork or a game scene. */
static jo_3d_quad panel;
static jo_vertice vertices[4] = {
    {-240, -90, 0}, {240, -90, 0}, {240, 90, 0}, {-240, 90, 0}
};
static HcPadSample pads[HC_HUMANS];
static unsigned int frames;

static void sample_port(unsigned int player)
{
    int port = player == 0 ? JO_INPUT_PORT1_FIRST_DEVICE : JO_INPUT_PORT2_FIRST_DEVICE;
    HcPadSample *out = &pads[player];
    unsigned int sr = __jo_core_disable_interrupts();
    jo_gamepad_type type = jo_get_input_type(port);
    out->physical_port = (uint8_t)player;
    out->family = type == JoRegularGamepad ? HC_PAD_REGULAR :
        type == JoNightsPad ? HC_PAD_NIGHTS :
        type == JoNotConnectedGamepad ? HC_PAD_ABSENT : HC_PAD_UNSUPPORTED;
    out->mode = type == JoNightsPad ? HC_PAD_ANALOG : HC_PAD_DIGITAL;
    out->buttons = out->family == HC_PAD_REGULAR || out->family == HC_PAD_NIGHTS ?
        (uint16_t)~jo_inputs[port].data : 0;
    out->stick_x = out->mode == HC_PAD_ANALOG ? jo_get_input_axis(port, JoAxis1) : 128;
    out->stick_y = out->mode == HC_PAD_ANALOG ? jo_get_input_axis(port, JoAxis2) : 128;
    out->trigger_r = out->mode == HC_PAD_ANALOG ? jo_get_input_axis(port, JoAxis3) : 0;
    out->trigger_l = out->mode == HC_PAD_ANALOG ? jo_get_input_axis(port, JoAxis4) : 0;
    out->sequence = jo_core_get_vblank_count();
    __jo_core_restore_interrupts(sr);
}

static void draw_view(unsigned int player)
{
    int top = player == 0 ? 48 : 136;
    int row = player == 0 ? 7 : 18;
    HcPadSample *pad = &pads[player];
    jo_3d_select_window((int)player);
    jo_3d_window(8, top, 311, top + 71, 1000, 160, top + 36);
    jo_3d_window_clip(true);
    jo_3d_set_color(&panel, player == 0 ? JO_COLOR_Blue : JO_COLOR_Red);
    jo_3d_push_matrix();
    jo_3d_translate_matrix(0, 0, 180);
    jo_3d_rotate_matrix_z((int)(frames % 360));
    jo_3d_draw(&panel);
    jo_3d_pop_matrix();
    jo_printf(2, row, "P%u TYPE %u MODE %u KEY %04X", player + 1,
        (unsigned int)pad->family, (unsigned int)pad->mode, (unsigned int)pad->buttons);
    jo_printf(2, row + 1, "XY %3u %3u  LR %3u %3u", (unsigned int)pad->stick_x,
        (unsigned int)pad->stick_y, (unsigned int)pad->trigger_l, (unsigned int)pad->trigger_r);
}

static void draw_frame(void)
{
    sample_port(0);
    sample_port(1);
    ++frames;
    jo_printf(2, 1, "SATURN DISPLAY PROOF");
    jo_printf(2, 2, "HELLO WORLD - PLATFORM FIXTURE");
    jo_printf(2, 3, "FRAME %8u VBL %8u", frames, jo_core_get_vblank_count());
    jo_printf(2, 4, "TICKS %8u (ENGINE CLOCK)", jo_get_ticks());
    draw_view(0);
    draw_view(1);
    jo_printf(2, 26, "NO GAME CONTENT / NO HW PASS");
}

void jo_main(void)
{
    jo_core_init(JO_COLOR_Black);
    jo_3d_create_plane(&panel, vertices);
    jo_3d_set_windows_apart(true);
    jo_core_add_callback(draw_frame);
    jo_core_run();
}
