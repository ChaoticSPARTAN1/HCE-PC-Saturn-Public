"""Validate held HUD roster publication against a complete redraw in host RAM."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
TARGET = ROOT / 'target/saturn'


def section(text, start, end):
    index = text.index(start)
    return text[index:text.index(end, index + len(start))]


def harness():
    hud = (TARGET / 'player_hud.c').read_text()
    header = (TARGET / 'player_hud.h').read_text()
    menu = (TARGET / 'menu_runtime.c').read_text()
    return r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "hc/sim.h"
#include "hc/session.h"

typedef struct {int left,top,right,bottom,center_x,center_y;} jo_vdp1_window;
typedef struct {const unsigned char *data; int leading_width,baseline;} HcSaturnMenuAssets;
typedef void (*HcSaturnTextPixel)(void *,int,int,uint16_t,unsigned);
typedef int HcSaturnFpArmMask;
typedef int jo_scroll_screen;
enum { HC_FP_ARM_FX_NONE, JO_NBG1_SCREEN, HC_SATURN_MENU_SOUNDS = 4, JO_VDP2_WIDTH = 512 };
static unsigned JO_VDP2_BGON, hc_render_published_tag;
static uint16_t pixels[224*JO_VDP2_WIDTH], snapshot[224*JO_VDP2_WIDTH];
static jo_vdp1_window __jo_vdp1_windows[2];
#define JO_VDP2_VRAM_A0 pixels
#define JO_COLOR_SATURN_RGB(r,g,b) ((uint16_t)(0x8000u | (r) | (g)<<5 | (b)<<10))
#define hc_saturn_fp_arm_mask_bounds_offset(...) false
#define hc_saturn_fp_arm_mask_paint_offset(...) ((void)0)
#define draw_wheel(...) ((void)0)
#define publish_flash() ((void)0)
""" + section(menu, 'enum { ART_OFFSET', 'enum { MENU_ROW_X') + section(
        menu, 'static unsigned u16(', 'static int signed32('
    ) + section(menu, 'static const unsigned char *glyph_record', 'static void text_pixel') + section(
        menu, 'int hc_saturn_menu_text_width(', 'static void centered('
    ) + r"""
static unsigned font_passes;
#define hc_saturn_menu_text_pixels(...) do { ++font_passes; hc_saturn_menu_text_pixels(__VA_ARGS__); } while (0)
""" + section(header, 'enum { HC_SATURN_PLAYER_HUD_BYTES', 'HcStatus hc_saturn_player_hud_open(') + section(
        hud, 'enum { HEADER_BYTES', '#ifdef HC_RENDER_PROBE_COMBINED'
    ) + section(hud, 'enum { HUD_REGIONS', 'static void wheel_text_pixel') + section(
        hud, 'static void draw_damage_quadrant', '__attribute__((optimize("Os"), noinline))'
    ) + section(hud, 'static const char *score_number(', 'static bool vitals_changed') + r"""
static HcMatch match;
static HcSession session;
static HcMatchRules rules;
static unsigned char menu[256<<10];
static HcSaturnMenuAssets font = {menu, 3, 11};
static unsigned views;
static unsigned use_font;

static void present(void) {
    font_passes=0;
    plane.pending_tag = ++hc_render_published_tag;
    publish_plane();
    assert(!plane.score_dirty && !plane.pending_tag);
}

static void verify(unsigned eye) {
    const jo_vdp1_window *panel = &plane.visible_scores[eye];
    const jo_vdp1_window *bounds = &__jo_vdp1_windows[eye];
    assert(roster_panel(panel) && panel->top >= bounds->top && panel->bottom <= bounds->bottom);
    assert(panel->left >= bounds->left && panel->right <= bounds->right);
    memcpy(snapshot, pixels, sizeof(snapshot));
    copy_region(panel, NULL, false);
    copy_score(panel, eye, SCORE_ALL);
    assert(memcmp(snapshot, pixels, sizeof(snapshot)) == 0);
    assert(hc_player_hud_score_probe[eye] == HC_ACTORS);
    const ScoreList *list = &plane.score[eye];
    assert(list->count == (hud_is_team_variant(&match.config) ? SCORE_TEXT_RUNS : SCORE_TEXT_RUNS-3));
    if (!use_font) return;
    for (unsigned rank=0; rank<HC_ACTORS; ++rank) {
        unsigned total=0;
        for (int y=0; y<SCORE_STEP; ++y)
            for (int x=panel->left; x<=panel->right; ++x)
                total += pixels[(panel->top + SCORE_FIRST_Y + rank*SCORE_STEP + y)*JO_VDP2_WIDTH+x]!=0;
        assert(total > 30);
    }
}

static void scenario(unsigned variant, unsigned players) {
    views=players;
    memset(&match, 0, sizeof(match));
    memset(&plane, 0, sizeof(plane));
    memset(pixels, 0, sizeof(pixels));
    match.config.variant=variant;
    match.config.score_limit=50;
    match.config.rules=&rules;
    match.config.time_limit_ticks=18000;
    match.phase=HC_MATCH_RUNNING;
    rules.tick_hz=30;
    session.launch.options.roster.humans=views;
    session.launch.human_port[1]=1;
    strcpy(session.menu.profiles[0].name, "QQQQQQQQQQQ");
    strcpy(session.menu.profiles[1].name, "WWWWWWWWWWW");
    plane.visible=true;
    for (unsigned i=0; i<HC_ACTORS; ++i) {
        match.actors[i].kind=i<views?HC_HUMAN:HC_BOT;
        match.actors[i].alive=1;
        match.actors[i].team=i%2;
    }
    for (unsigned i=0; i<HC_HUMANS; ++i) {
        plane.scores[i].right=plane.visible_scores[i].right=-1;
        plane.wheels[i].right=plane.visible_wheels[i].right=-1;
        plane.waypoints[i].right=plane.visible_waypoints[i].right=-1;
        plane.visible_arm_clips[i].right=-1;
        if (i>=views) continue;
        const int top=views==1?20:32+88*i, height=views==1?184:80;
        __jo_vdp1_windows[i]=(jo_vdp1_window){8,top,311,top+height-1,160,top+height/2-1};
        for (unsigned j=0; j<HUD_REGIONS; ++j) plane.regions[i][j].clip.right=-1;
        plane.regions[i][0].clip=(jo_vdp1_window){.left=238,.right=300,.top=top,.bottom=top+10};
        plane.pixels[0]=0xfabc;
        plane.dirty[i]=1;
        plane.damage_dir_mask[i]=15;
        plane.damage_dirty|=1u<<i;
        plane.waypoints[i]=(jo_vdp1_window){.left=144,.right=144,.top=top+46,.bottom=top+46};
        plane.waypoint_pixels[i][0]=0x8b00;
        plane.waypoint_dirty|=1u<<i;
        update_score(&match,&session,&font,i,false,false);
    }
    present();
    update_score(&match,&session,&font,0,true,false);
    assert(plane.score[0].dirty_rows==SCORE_ALL);
    present();
    verify(0);
    if (views==2) {
        assert(pixels[32*JO_VDP2_WIDTH+238]==0);
        assert(pixels[120*JO_VDP2_WIDTH+238]==0xfabc);
        assert(!roster_panel(&plane.visible_scores[1]));
        update_score(&match,&session,&font,1,true,false);
        present();
        verify(1);
    }
    match.tick+=30;
    update_score(&match,&session,&font,0,true,false);
    update_score(&match,&session,&font,0,true,false);
    assert(plane.score[0].dirty_rows==SCORE_CLOCK);
    present();
    assert(font_passes==2); /* clock contour and fill only */
    verify(0);
    plane.dirty[0]=1;
    plane.waypoint_dirty=1;
    update_score(&match,&session,&font,0,true,false);
    present();
    assert(font_passes==0);
    verify(0);
    match.actors[2].deaths=10;
    update_score(&match,&session,&font,0,true,false);
    assert(plane.score[0].dirty_rows==(SCORE_ROW<<2));
    match.tick+=30;
    update_score(&match,&session,&font,0,true,false);
    assert(plane.score[0].dirty_rows==((SCORE_ROW<<2)|SCORE_CLOCK));
    present();
    assert(font_passes==9); /* clock plus rank, name, score and deaths */
    verify(0);
    for (unsigned n=0; n<40; ++n) {
        match.tick+=10;
        ++match.actors[(n+3)%4].score;
        ++match.team_score[n%2];
        for (unsigned i=0; i<views; ++i) {
            update_score(&match,&session,&font,i,true,false);
            assert(plane.score[i].dirty_rows!=SCORE_ALL);
            assert(!!(plane.score[i].dirty_rows&SCORE_HEAD)==hud_is_team_variant(&match.config));
            plane.dirty[i]=1;
            plane.waypoint_dirty|=1u<<i;
        }
        present();
        for (unsigned i=0; i<views; ++i) verify(i);
    }
    update_score(&match,&session,&font,0,true,true);
    present();
    assert(plane.visible_scores[0].right<0);
    assert(plane.visible_damage_dir[0]==15);
    assert(pixels[(__jo_vdp1_windows[0].top+46)*JO_VDP2_WIDTH+144]==0x8b00);
    assert(pixels[__jo_vdp1_windows[0].top*JO_VDP2_WIDTH+238]==0xfabc);
    if (views==2) verify(1);
    match.actors[0].alive=0;
    match.actors[0].respawn_at=match.tick+90;
    update_score(&match,&session,&font,0,false,false);
    present();
    assert(!roster_panel(&plane.visible_scores[0]) && plane.score[0].count==1);
    update_score(&match,&session,&font,0,true,false);
    present();
    verify(0);
    if (views==2) verify(1);
}

int main(int argc, char **argv) {
    if (argc>1) {
        FILE *input=fopen(argv[1],"rb");
        assert(input && fread(menu,1,sizeof(menu),input)>COVERAGE_OFFSET && !memcmp(menu,"HCMNUI01",8));
        fclose(input);
        font.leading_width=u32(menu+12);
        font.baseline=u32(menu+16);
        use_font=1;
    }
    for (unsigned v=HC_MODE_SLAYER;v<HC_MODE_COUNT;++v)
        for (unsigned players=1;players<=2;++players) scenario(v,players);
    return 0;
}
"""


class ScoreboardContract(unittest.TestCase):
    def test_incremental_roster(self):
        compiler = shutil.which(os.environ.get('CC', 'gcc')) or shutil.which('clang')
        if not compiler:
            self.skipTest('host C compiler unavailable')
        with tempfile.TemporaryDirectory() as tmp:
            code = Path(tmp) / 'roster.c'
            binary = Path(tmp) / ('roster.exe' if os.name == 'nt' else 'roster')
            code.write_text(harness())
            subprocess.run([compiler, '-std=c11', '-O2', '-I', str(ROOT / 'include'),
                            str(code), '-o', str(binary)], check=True)
            font = os.environ.get('HC_TEST_MENUDATA')
            subprocess.run([str(binary)] + ([font] if font else []), check=True)


if __name__ == '__main__':
    unittest.main()
