#include <jo/jo.h>
#include <jo/vdp1_command_pipeline.h>
#include "world_clut_assets.h"

/* Source-channel diagnostic. This is not the complete material renderer. */
static jo_3d_polygon_attribute attributes[WORLD_TRIANGLES];
static jo_3d_mesh meshes[WORLD_MATERIALS];
static unsigned int frame_count, high_commands, failed;

static void view(unsigned int player, bool split)
{
    unsigned int i;
    jo_camera camera;
    const WorldCamera *source = &world_cameras[player];
    int top = split ? (player == 0 ? 32 : 120) : 32;
    int bottom = split ? (player == 0 ? 111 : 199) : 199;
    jo_3d_select_window((int)player);
    jo_3d_window(8, top, 311, bottom, 32000, 160, (top + bottom) / 2);
    jo_3d_window_clip(true);
    for (i = 0; i < 3; ++i)
    {
        camera.viewpoint[i] = source->position[i];
        camera.target[i] = source->target[i];
    }
    camera.z_angle = 0;
    jo_3d_push_matrix();
    jo_3d_camera_look_at(&camera);
    for (i = 0; i < source->batch_count; ++i)
    {
        const WorldBatch *batch = &source->batches[i];
        jo_3d_mesh *mesh = &meshes[batch->material];
        if (!jo_3d_mesh_draw_ranges(mesh, mesh->data.point_count,
                                   source->ranges + batch->first, batch->count))
        {
            failed = 1;
            break;
        }
    }
    jo_3d_pop_matrix();
}

static void draw(void)
{
    unsigned int commands;
    bool split = frame_count >= 120;
    if (!failed)
    {
        view(0, split);
        if (split && !failed)
            view(1, true);
    }
    commands = (unsigned int)jo_vdp1_command_count();
    if (commands > high_commands)
        high_commands = commands;
    ++frame_count;
    if ((frame_count & 7) == 1 || failed)
    {
        jo_printf(1, 0, "SOURCE WORLD CLUT16X8 DIAGNOSTIC");
        jo_printf(1, 1, "BASE*LM / LOSSY CLUT14 / NO FIDELITY");
        jo_printf(1, 2, "TEX %uK FREE %uK  Q16.16", WORLD_TEXTURE_BYTES / 1024,
                  jo_sprite_free_memory() / 1024);
        jo_printf(1, 3, "2X HORIZONTAL SAMPLING / FIXED VIEWS");
        jo_printf(1, 25, "FULL %u OMIT %u CMD %u/%u", WORLD_TRIANGLES, WORLD_UNSUPPORTED,
                  commands, high_commands);
        jo_printf(1, 26, "F%u VBL%u VIEW%u ERR%u", frame_count, jo_core_get_vblank_count(), split ? 2 : 1, failed);
        jo_printf(1, 27, "DETAIL/BUMP/REFLECT/WATER/SKY OPEN");
    }
}

void jo_main(void)
{
    unsigned int i, p;
    jo_color patch[48] __attribute__((aligned(4)));
    jo_core_init(JO_COLOR_Black);
    for (i = 0; i < WORLD_TEXTURES; ++i)
    {
        if (jo_lz_size(world_texture_lz + world_texture_offsets[i]) != sizeof(patch) ||
            jo_lz_decompress(world_texture_lz + world_texture_offsets[i], (unsigned char *)patch) != sizeof(patch) ||
            jo_sprite_add_4bits_lut(((unsigned char *)patch) + 32, 16, 8, patch) != (int)i)
        {
            failed = 2;
            break;
        }
    }
    for (i = 0; i < WORLD_MATERIALS; ++i)
    {
        const WorldMaterial *material = &world_materials[i];
        meshes[i].data.points = world_points + material->first_vertex;
        meshes[i].data.point_count = material->vertices;
        meshes[i].data.polygons = world_polygons + material->first_polygon;
        meshes[i].data.polygon_count = material->polygons;
        meshes[i].data.attributes = attributes + material->first_polygon;
        for (p = 0; p < material->polygons; ++p)
        {
            unsigned int global = material->first_polygon + p;
            attributes[global].plane = JO_3D_SINGLE_PLANE;
            if (world_texture_ids[global] != 65535)
                jo_3d_set_mesh_polygon_texture(&meshes[i], world_texture_ids[global], p);
        }
    }
    jo_3d_set_windows_apart(true);
    jo_3d_perspective_angle(WORLD_FOV_DEGREES);
    jo_3d_display_level(8);
    jo_core_add_callback(draw);
    jo_core_run();
}
