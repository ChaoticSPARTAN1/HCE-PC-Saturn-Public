#include "hc/session.h"
#include "hc/actor_color_sprite.h"
#include <assert.h>
#include <string.h>

static HcSessionAction action(HcSession *session, uint8_t port, HcMenuAction button) {
    HcSessionAction result;
    assert(hc_session_action(session, port, button, &result) == HC_OK);
    return result;
}

int main(void) {
    HcProfile profiles[HC_HUMANS] = {0};
    HcSession session;
    HcSessionAction rejected = {0};
    uint32_t first, restart;
    enum { FRAME_BYTES = 16, EDITION_BYTES = 4 + HC_MENU_COLORS*FRAME_BYTES };
    uint8_t sprite_data[8 + 2*EDITION_BYTES] = {'H','C','C','S',0,1,0,HC_MENU_COLORS};
    HcActorColorBank sprites;
    HcActorColorSprite sprite;
    for (unsigned int edition = 0; edition < 2; ++edition) {
        uint8_t *section = sprite_data + 8 + edition*EDITION_BYTES;
        section[1] = 8;
        section[3] = 1;
        for (unsigned int color = 0; color < HC_MENU_COLORS; ++color)
            section[4 + color*FRAME_BYTES] = (uint8_t)(128 + color + edition*32);
    }
    assert(hc_actor_color_bank_open(sprite_data,sizeof(sprite_data)-1,&sprites) == HC_INTEGRITY);
    assert(hc_actor_color_bank_open(sprite_data,sizeof(sprite_data),&sprites) == HC_OK);

    for (unsigned i = 0; i < HC_HUMANS; ++i) {
        memcpy(profiles[i].name, "PLAYER", 7);
        profiles[i].color = (uint8_t)(2+i);
        assert(hc_input_make_profile(HC_PRESET_DIGITAL_CLASSIC, &profiles[i].controls) == HC_OK);
    }
    assert(hc_session_init(&session, profiles, 0) == HC_OK);
    action(&session, 1, HC_MENU_START);
    assert(session.menu.owner == 1 && session.menu.screen == HC_MAIN);
    action(&session, 1, HC_MENU_DOWN);
    action(&session, 1, HC_MENU_CONFIRM);
    action(&session, 1, HC_MENU_DOWN);
    action(&session, 1, HC_MENU_CONFIRM);
    assert(action(&session, 1, HC_MENU_CONFIRM).command == HC_SESSION_LOAD);
    first = session.launch.generation;
    assert(session.phase == HC_SESSION_LOADING && session.launch.human_port[0] == 1 &&
           session.launch.human_port[1] == UINT8_MAX);
    assert(hc_actor_profile_sprite(&sprites,HC_XBOX,&session,0,&sprite) == HC_OK &&
           sprite.pixels.bytes == FRAME_BYTES && ((const uint8_t *)sprite.pixels.data)[0] == 131);
    assert(hc_actor_profile_sprite(&sprites,HC_XBOX,&session,1,&sprite) == HC_NOT_READY);
    assert(hc_session_pause(&session, 1) == HC_NOT_READY);
    assert(hc_session_loaded(&session, first, HC_IO_ERROR) == HC_OK);
    assert(session.phase == HC_SESSION_MENU && session.menu.screen == HC_QUICK_BATTLE &&
           session.menu.pending == HC_MENU_NO_REQUEST && session.backend_status == HC_IO_ERROR);
    assert(action(&session, 1, HC_MENU_START).command == HC_SESSION_LOAD);
    assert(hc_session_loaded(&session, first, HC_OK) == HC_NOT_READY);
    assert(hc_session_loaded(&session, session.launch.generation, HC_OK) == HC_OK);
    assert(hc_session_radial(&session,1) == HC_NOT_READY);
    {
        HcSession test = session;
        test.launch.options.radial_weapon_cycle = 1;
        assert(hc_session_radial(&test,0) == HC_NOT_READY);
        assert(hc_session_radial(&test,1) == HC_OK && test.phase == HC_SESSION_RADIAL);
        assert(hc_session_action(&test,0,HC_MENU_CONFIRM,&rejected) == HC_NOT_READY);
        assert(action(&test,1,HC_MENU_CONFIRM).command == HC_SESSION_CYCLE_WEAPON);
        assert(test.phase == HC_SESSION_PLAYING);
        assert(hc_session_radial(&test,1) == HC_OK);
        assert(action(&test,1,HC_MENU_BACK).command == HC_SESSION_IDLE);
        assert(test.phase == HC_SESSION_PLAYING);
        assert(hc_session_radial(&test,1) == HC_OK);
        action(&test,1,HC_MENU_UP);
        action(&test,1,HC_MENU_CONFIRM);
        assert(test.phase == HC_SESSION_PAUSED && test.pause_row == 0);
    }
    assert(hc_session_pause(&session, 0) == HC_NOT_READY);
    assert(hc_session_pause(&session, 1) == HC_OK);
    assert(hc_session_action(&session, 0, HC_MENU_CONFIRM, &rejected) == HC_NOT_READY);
    assert(session.phase == HC_SESSION_PAUSED && session.pause_row == 0);

    action(&session, 1, HC_MENU_DOWN);
    assert(action(&session, 1, HC_MENU_CONFIRM).command == HC_SESSION_LOAD);
    restart = session.launch.generation;
    assert(restart > first && session.restarting && session.launch.options.map == 0);
    assert(hc_session_loaded(&session, restart, HC_INTEGRITY) == HC_OK);
    assert(session.phase == HC_SESSION_PAUSED && session.pause_row == 1);
    action(&session, 1, HC_MENU_DOWN);
    action(&session, 1, HC_MENU_CONFIRM);
    assert(session.phase == HC_SESSION_CONTROLS && session.menu.player == 1);
    for (unsigned row = 0; row < 3; ++row) action(&session, 1, HC_MENU_DOWN);
    assert(action(&session, 1, HC_MENU_RIGHT).menu.controls_changed);
    assert(session.menu.profiles[0].controls.sensitivity == 5 && session.menu.profiles[1].controls.sensitivity == 6);
    action(&session, 1, HC_MENU_BACK);
    assert(session.phase == HC_SESSION_PAUSED);
    action(&session, 1, HC_MENU_START);
    assert(session.phase == HC_SESSION_PLAYING);

    assert(hc_session_match_finished(&session) == HC_OK);
    assert(hc_session_left(&session, 1, HC_OK) == HC_NOT_READY);
    assert(action(&session, 1, HC_MENU_CONFIRM).command == HC_SESSION_LEAVE);
    assert(hc_session_left(&session, 0, HC_OK) == HC_NOT_READY);
    assert(hc_session_left(&session, 1, HC_OK) == HC_OK);
    assert(session.phase == HC_SESSION_MENU && session.menu.screen == HC_MAIN);

    action(&session, 1, HC_MENU_CONFIRM);
    action(&session, 1, HC_MENU_DOWN);
    action(&session, 1, HC_MENU_CONFIRM);
    action(&session, 1, HC_MENU_DOWN);
    action(&session, 1, HC_MENU_RIGHT);
    assert(action(&session, 1, HC_MENU_START).command == HC_SESSION_LOAD);
    assert(session.launch.options.roster.humans == 2 && session.launch.human_port[0] == 0 &&
           session.launch.human_port[1] == 1);
    assert(hc_actor_profile_sprite(&sprites,HC_PC,&session,0,&sprite) == HC_OK &&
           ((const uint8_t *)sprite.pixels.data)[0] == 162);
    assert(hc_actor_profile_sprite(&sprites,HC_PC,&session,1,&sprite) == HC_OK &&
           ((const uint8_t *)sprite.pixels.data)[0] == 163);
    assert(hc_session_loaded(&session, session.launch.generation, HC_OK) == HC_OK);
    assert(hc_session_pause(&session, 0) == HC_OK);
    action(&session, 0, HC_MENU_UP);
    assert(action(&session, 0, HC_MENU_CONFIRM).command == HC_SESSION_LEAVE);
    assert(hc_session_action(&session, 0, HC_MENU_START, &rejected) == HC_NOT_READY);
    assert(hc_session_left(&session, 0, HC_OK) == HC_OK);
    assert(session.phase == HC_SESSION_MENU);

    /* Phase 5: Quick Battle gametype variant propagates cleanly into launch & restart. */
    assert(hc_menu_open(&session.menu, HC_QUICK_BATTLE) == HC_OK);
    session.menu.row[HC_QUICK_BATTLE] = 1;
    action(&session, session.menu.owner, HC_MENU_RIGHT); /* CTF */
    action(&session, session.menu.owner, HC_MENU_RIGHT); /* TEAM SLAYER */
    assert(session.menu.game_variant == HC_MENU_GAME_TEAM_SLAYER);
    assert(action(&session, session.menu.owner, HC_MENU_START).command == HC_SESSION_LOAD);
    assert(session.launch.game_variant == HC_MENU_GAME_TEAM_SLAYER);
    assert(hc_session_loaded(&session, session.launch.generation, HC_OK) == HC_OK);
    assert(hc_session_pause(&session, session.launch.human_port[0]) == HC_OK);
    action(&session, session.launch.human_port[0], HC_MENU_DOWN);
    assert(action(&session, session.launch.human_port[0], HC_MENU_CONFIRM).command == HC_SESSION_LOAD);
    assert(session.launch.game_variant == HC_MENU_GAME_TEAM_SLAYER);
    assert(hc_session_loaded(&session, session.launch.generation, HC_OK) == HC_OK);
    assert(hc_session_pause(&session, session.launch.human_port[0]) == HC_OK);
    action(&session, session.launch.human_port[0], HC_MENU_UP);
    assert(action(&session, session.launch.human_port[0], HC_MENU_CONFIRM).command == HC_SESSION_LEAVE);
    assert(hc_session_left(&session, session.launch.human_port[0], HC_OK) == HC_OK);
    return 0;
}
