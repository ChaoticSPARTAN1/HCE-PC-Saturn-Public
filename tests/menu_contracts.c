#include "hc/menu.h"
#include "hc/session.h"
#include <assert.h>
#include <string.h>

static HcMenuState init(void) {
    HcMenuState state;
    HcProfile profiles[HC_HUMANS];
    memset(profiles,0,sizeof(profiles));
    memcpy(profiles[0].name,"PLAYER",7);memcpy(profiles[1].name,"PLAYER",7);
    profiles[0].color=profiles[1].color=2;
    assert(hc_input_make_profile(HC_PRESET_3D_MOVE,&profiles[0].controls)==HC_OK);
    assert(hc_input_make_profile(HC_PRESET_DIGITAL_CLASSIC,&profiles[1].controls)==HC_OK);
    assert(hc_menu_defaults(&state,profiles,0)==HC_OK);return state;
}
static HcMenuResult act(HcMenuState *s,HcMenuAction a) {
    HcMenuResult r;
    assert(hc_menu_action(s,s->owner,a,&r)==HC_OK);return r;
}
static void navigation_and_all_rosters(void) {
    HcMenuState s=init();
    HcMenuResult r;
    unsigned humans,bots;
    assert(s.screen==HC_TITLE && s.row[HC_MAIN]==0 && hc_menu_quality(&s.presentation)==2);
    act(&s,HC_MENU_START);
    assert(hc_menu_row_count(HC_MAIN)==5 && !strcmp(hc_menu_row_label(HC_MAIN,2),"SETTINGS"));
    assert(!act(&s,HC_MENU_CONFIRM).screen_changed && s.note==HC_MENU_NOTE_UNAVAILABLE);
    assert(act(&s,HC_MENU_DOWN).row_changed);
    act(&s,HC_MENU_CONFIRM);
    assert(s.screen==HC_MULTIPLAYER && hc_menu_row_count(HC_MULTIPLAYER)==4);
    assert(!strcmp(hc_menu_row_label(HC_MULTIPLAYER,2),"SYSTEM LINK PLAY"));
    act(&s,HC_MENU_DOWN);act(&s,HC_MENU_CONFIRM);
    act(&s,HC_MENU_BACK);
    assert(s.screen==HC_MULTIPLAYER && s.row[HC_MULTIPLAYER]==1);
    act(&s,HC_MENU_CONFIRM);
    assert(s.screen==HC_QUICK_BATTLE && s.row[HC_QUICK_BATTLE]==11);
    assert(s.options.gun1==HC_ASSAULT_RIFLE && s.options.gun2==HC_PISTOL && s.options.score_limit==15 && s.options.time_limit_seconds==600);
    s.row[HC_QUICK_BATTLE]=0;act(&s,HC_MENU_DOWN);assert(s.row[HC_QUICK_BATTLE]==1);
    act(&s,HC_MENU_RIGHT);assert(s.options.mode==HC_GAME_CTF && s.options.score_limit==3);
    act(&s,HC_MENU_LEFT);assert(s.options.mode==HC_GAME_SLAYER && s.options.score_limit==15);
    act(&s,HC_MENU_UP);assert(s.row[HC_QUICK_BATTLE]==0);
    act(&s,HC_MENU_LEFT);assert(s.options.map==18);act(&s,HC_MENU_RIGHT);assert(s.options.map==0);
    for(humans=1;humans<=2;++humans) {
        s.row[HC_QUICK_BATTLE]=12;
        while(s.options.roster.humans!=humans) act(&s,HC_MENU_RIGHT);
        for(bots=0;bots<=HC_ACTORS-humans;++bots) {
            HcRosterLayout layout;
            s.row[HC_QUICK_BATTLE]=2;
            while(s.options.roster.bots>bots) act(&s,HC_MENU_LEFT);
            while(s.options.roster.bots<bots) act(&s,HC_MENU_RIGHT);
            assert(hc_roster_layout(s.options.roster,&layout)==HC_OK && layout.views==humans);
            s.row[HC_QUICK_BATTLE]=11;r=act(&s,HC_MENU_CONFIRM);
            assert(r.request==HC_MENU_START_MATCH && s.screen==HC_QUICK_BATTLE);
            assert(hc_menu_clear_request(&s)==HC_OK);
        }
    }
}
static void weapon_cycle_and_solo_policy(void) {
    HcMenuState s=init();
    unsigned gun,step;
    assert(hc_menu_open(&s,HC_QUICK_BATTLE)==HC_OK);
    for(gun=0;gun<HC_WEAPONS;++gun) {
        s.options.gun1=(HcWeaponId)gun;s.options.gun2=-1;s.row[HC_QUICK_BATTLE]=6;
        for(step=0;step<HC_WEAPONS+1;++step) {act(&s,HC_MENU_RIGHT);assert(s.options.gun2!=(int)s.options.gun1);}
        s.row[HC_QUICK_BATTLE]=5;
        for(step=0;step<HC_WEAPONS;++step) {act(&s,HC_MENU_LEFT);assert(s.options.gun2!=(int)s.options.gun1);}
    }
    assert(hc_menu_open(&s,HC_SANDBOX)==HC_OK);act(&s,HC_MENU_CONFIRM);assert(s.options.radial_weapon_cycle==1);
    assert(hc_menu_open(&s,HC_QUICK_BATTLE)==HC_OK);s.row[HC_QUICK_BATTLE]=12;act(&s,HC_MENU_CONFIRM);
    /* Local-human changes are explicit left/right choices. */
    act(&s,HC_MENU_RIGHT);assert(s.options.roster.humans==2 && s.options.radial_weapon_cycle);
    assert(hc_menu_open(&s,HC_SANDBOX)==HC_OK);
    act(&s,HC_MENU_CONFIRM);assert(!s.options.radial_weapon_cycle);
    act(&s,HC_MENU_CONFIRM);assert(s.options.radial_weapon_cycle);
}
static void profile_draft_and_keyboard(void) {
    HcMenuState s=init();HcProfile original=s.profiles[0];HcMenuResult r;
    assert(hc_menu_open(&s,HC_PLAYER_PROFILE)==HC_OK);s.row[HC_PLAYER_PROFILE]=1;
    act(&s,HC_MENU_RIGHT);assert(s.draft.color==3 && s.profiles[0].color==2);
    s.row[HC_PLAYER_PROFILE]=0;act(&s,HC_MENU_CONFIRM);assert(s.screen==HC_NAME_KEYBOARD);
    while(s.draft.name[0]) act(&s,HC_MENU_BACK);
    act(&s,HC_MENU_START);assert(s.screen==HC_NAME_KEYBOARD);
    act(&s,HC_MENU_CONFIRM);act(&s,HC_MENU_START);assert(s.screen==HC_PLAYER_PROFILE && strcmp(s.draft.name,"A")==0);
    act(&s,HC_MENU_BACK);assert(memcmp(&s.profiles[0],&original,sizeof(original))==0);
    assert(hc_menu_open(&s,HC_PLAYER_PROFILE)==HC_OK);s.row[HC_PLAYER_PROFILE]=1;act(&s,HC_MENU_RIGHT);
    s.row[HC_PLAYER_PROFILE]=2;r=act(&s,HC_MENU_CONFIRM);assert(r.request==HC_MENU_SAVE_PROFILE);
    assert(hc_menu_ack_profile_save(&s,HC_IO_ERROR)==HC_IO_ERROR && s.profiles[0].color==2);
    assert(hc_menu_ack_profile_save(&s,HC_OK)==HC_OK && s.profiles[0].color==3 && s.profiles[1].color==2);
}
static void independent_controls_quality_and_failure_boundaries(void) {
    HcMenuState s=init(),before;HcMenuResult r={0},unchanged=r;unsigned i;
    HcRuntime runtime={0};HcMenuAction events[2]={HC_MENU_DOWN,HC_MENU_CONFIRM};
    HcUiRequest request={0};
    assert(hc_menu_open(&s,HC_SETTINGS)==HC_OK);s.row[HC_SETTINGS]=5;act(&s,HC_MENU_RIGHT);assert(s.player==1);
    s.row[HC_SETTINGS]=2;act(&s,HC_MENU_CONFIRM);s.row[HC_CONTROLS]=3;act(&s,HC_MENU_RIGHT);
    assert(s.profiles[1].controls.sensitivity==6 && s.profiles[0].controls.sensitivity==5);
    s.row[HC_CONTROLS]=1;act(&s,HC_MENU_RIGHT);assert(s.note==HC_MENU_NOTE_UNAVAILABLE);
    s.row[HC_CONTROLS]=11;act(&s,HC_MENU_RIGHT);assert(s.profiles[1].controls.preset==HC_PRESET_3D_MOVE);
    assert(hc_menu_open(&s,HC_PERFORMANCE)==HC_OK);s.row[HC_PERFORMANCE]=0;
    for(i=0;i<6;++i) {act(&s,HC_MENU_RIGHT);assert(hc_menu_quality(&s.presentation)<6);}
    s.row[HC_PERFORMANCE]=4;act(&s,HC_MENU_RIGHT);assert(hc_menu_quality(&s.presentation)==6);
    before=s;
    assert(hc_menu_action(&s,1,HC_MENU_DOWN,&r)==HC_NOT_READY);
    assert(memcmp(&s,&before,sizeof(s))==0 && memcmp(&r,&unchanged,sizeof(r))==0);
    assert(hc_menu_action(&s,0,HC_MENU_DOWN,(HcMenuResult *)&s)==HC_INVALID_ARGUMENT);
    request.state=&s;request.result=&r;request.events=events;request.event_count=2;
    assert(hc_ui_navigate(&runtime,&request)==HC_CAPACITY && memcmp(&s,&before,sizeof(s))==0);
    request.event_count=1;assert(hc_ui_navigate(&runtime,&request)==HC_OK);
    before=s;assert(hc_ui_draw(&runtime,&request)==HC_NOT_IMPLEMENTED && memcmp(&s,&before,sizeof(s))==0);
}
static void vehicle_choices_follow_source_policy(void) {
    HcMenuState s=init();
    HcMenuVehiclePolicy policy={0};
    uint32_t revision;
    policy.qualified=1;
    policy.allowed[0][HC_WARTHOG_XBOX]=3;
    policy.defaults[0][HC_WARTHOG_XBOX]=1;
    policy.defaults[1][HC_GHOST_XBOX]=2;
    assert(hc_menu_set_vehicle_policy(&s,&policy)==HC_OK);
    revision=s.revision;
    assert(hc_menu_set_vehicle_policy(&s,&policy)==HC_OK && s.revision==revision);
    assert(hc_menu_open(&s,HC_QUICK_BATTLE)==HC_OK);
    s.row[HC_QUICK_BATTLE]=7;
    act(&s,HC_MENU_CONFIRM);
    assert(s.screen==HC_VEHICLE_OPTIONS && hc_menu_vehicle_available(&s));
    s.row[HC_VEHICLE_OPTIONS]=1;
    act(&s,HC_MENU_LEFT);
    assert(s.screen==HC_CUSTOM_VEHICLES && !hc_menu_vehicle_custom_capacity(&s,2));
    act(&s,HC_MENU_BACK);
    assert(act(&s,HC_MENU_START).request==HC_MENU_NO_REQUEST && s.note==HC_MENU_NOTE_SOURCE_PENDING);
    act(&s,HC_MENU_CONFIRM);
    s.row[HC_CUSTOM_VEHICLES]=1;
    act(&s,HC_MENU_RIGHT);
    act(&s,HC_MENU_RIGHT);
    act(&s,HC_MENU_RIGHT);
    assert(s.screen==HC_VEHICLE_OPTIONS && s.options.vehicle_set[0]==HC_VEHICLE_SET_WARTHOGS);
    act(&s,HC_MENU_BACK);
    assert(act(&s,HC_MENU_START).request==HC_MENU_START_MATCH);
    assert(s.options.vehicles[0][HC_WARTHOG_XBOX]==3 && s.options.vehicles[1][HC_GHOST_XBOX]==2);
    assert(hc_menu_clear_request(&s)==HC_OK);
    s.row[HC_QUICK_BATTLE]=0;
    act(&s,HC_MENU_RIGHT);
    assert(s.options.map==1 && s.options.vehicle_set[0]==HC_VEHICLE_SET_WARTHOGS);
    assert(!s.options.vehicles[0][HC_WARTHOG_XBOX] && !hc_menu_vehicle_available(&s));
    assert(hc_menu_set_vehicle_policy(&s,&policy)==HC_INVALID_ARGUMENT);
    assert(act(&s,HC_MENU_START).request==HC_MENU_NO_REQUEST && s.note==HC_MENU_NOTE_SOURCE_PENDING);
    memset(&policy,0,sizeof(policy));policy.qualified=1;policy.map=1;
    assert(hc_menu_set_vehicle_policy(&s,&policy)==HC_OK);
    assert(act(&s,HC_MENU_START).request==HC_MENU_START_MATCH);
    assert(!s.options.vehicles[0][HC_WARTHOG_XBOX]);
    assert(hc_menu_select_map(&s,10)==HC_NOT_READY);
    assert(hc_menu_clear_request(&s)==HC_OK);
    assert(hc_menu_select_map(&s,10)==HC_OK);
    assert(s.options.map==10 && s.vehicle_policy.map==10 && !hc_menu_vehicle_available(&s));
    assert(hc_menu_select_map(&s,HC_MAPS)==HC_INVALID_ARGUMENT);
}
static void gametype_variants_and_all_weapons(void) {
    HcMenuState s=init();
    HcMenuResult r;
    unsigned w;
    assert(s.game_variant==HC_MENU_GAME_SLAYER);
    assert(strcmp(hc_menu_game_label(HC_MENU_GAME_SLAYER),"SLAYER")==0);
    assert(strcmp(hc_menu_game_label(HC_MENU_GAME_CTF),"CTF")==0);
    assert(strcmp(hc_menu_game_label(HC_MENU_GAME_TEAM_SLAYER),"TEAM SLAYER")==0);
    assert(strcmp(hc_menu_game_label(HC_MENU_GAME_KOTH),"KOTH")==0);
    assert(strcmp(hc_menu_game_label(HC_MENU_GAME_ODDBALL),"ODDBALL")==0);
    assert(hc_menu_game_label(HC_MENU_GAME_COUNT)==NULL);
    assert(hc_menu_open(&s,HC_QUICK_BATTLE)==HC_OK);
    s.row[HC_QUICK_BATTLE]=1;
    r=act(&s,HC_MENU_RIGHT);
    assert(r.options_changed && s.game_variant==HC_MENU_GAME_CTF && s.options.mode==HC_GAME_CTF && s.options.score_limit==3);
    r=act(&s,HC_MENU_RIGHT);
    assert(r.options_changed && s.game_variant==HC_MENU_GAME_TEAM_SLAYER && s.options.mode==HC_GAME_SLAYER && s.options.score_limit==25);
    r=act(&s,HC_MENU_RIGHT);
    assert(r.options_changed && s.game_variant==HC_MENU_GAME_KOTH && s.options.mode==HC_GAME_SLAYER && s.options.score_limit==15);
    r=act(&s,HC_MENU_RIGHT);
    assert(r.options_changed && s.game_variant==HC_MENU_GAME_ODDBALL && s.options.mode==HC_GAME_SLAYER && s.options.score_limit==15);
    r=act(&s,HC_MENU_RIGHT);
    assert(r.options_changed && s.game_variant==HC_MENU_GAME_SLAYER && s.options.mode==HC_GAME_SLAYER && s.options.score_limit==15);
    r=act(&s,HC_MENU_LEFT);
    assert(r.options_changed && s.game_variant==HC_MENU_GAME_ODDBALL);
    assert(hc_menu_select_variant(&s,HC_MENU_GAME_KOTH)==HC_OK && s.game_variant==HC_MENU_GAME_KOTH && s.options.score_limit==15);
    assert(hc_menu_select_variant(&s,HC_MENU_GAME_COUNT)==HC_INVALID_ARGUMENT);
    assert(strcmp(hc_menu_weapon_label(-1),"NONE")==0);
    assert(strcmp(hc_menu_weapon_label(HC_PLASMA_RIFLE),"PLASMA RIFLE")==0);
    assert(strcmp(hc_menu_weapon_label(HC_NEEDLER),"NEEDLER")==0);
    assert(strcmp(hc_menu_weapon_label(HC_FUEL_ROD),"FUEL ROD GUN")==0);
    assert(strcmp(hc_menu_weapon_label(HC_FLAMETHROWER),"FLAMETHROWER")==0);
    assert(hc_menu_weapon_label(-2)==NULL && hc_menu_weapon_label(HC_WEAPONS)==NULL);
    for(w=0;w<HC_WEAPONS;++w) {
        assert(hc_menu_weapon_label((int8_t)w)!=NULL);
        s.options.gun1=(HcWeaponId)w;
        s.options.gun2=(int8_t)((w+1)%HC_WEAPONS);
        s.row[HC_QUICK_BATTLE]=11;
        r=act(&s,HC_MENU_CONFIRM);
        assert(r.request==HC_MENU_START_MATCH);
        assert(hc_menu_clear_request(&s)==HC_OK);
    }
}
static void objective_score_choices(void) {
    const HcMenuState initial = init();
    for (unsigned variant=0; variant<HC_MENU_GAME_COUNT; ++variant) {
        const int timed = variant == HC_MENU_GAME_KOTH || variant == HC_MENU_GAME_ODDBALL;
        HcSession session;
        HcSessionAction request;
        assert(hc_session_init(&session,initial.profiles,0)==HC_OK);
        HcMenuState *s=&session.menu;
        assert(hc_menu_open(s,HC_QUICK_BATTLE)==HC_OK);
        assert(hc_menu_select_variant(s,(HcMenuGameVariant)variant)==HC_OK);
        s->row[HC_QUICK_BATTLE]=4;
        for (unsigned i=0; i<6; ++i) act(s,HC_MENU_RIGHT);
        const unsigned limit = timed ? 120u : (variant == HC_MENU_GAME_CTF ? 15u : 50u);
        assert(s->options.score_limit==limit);
        HcMenuState invalid=*s;
        invalid.options.score_limit=timed ? 119 : 120;
        assert(hc_menu_select_variant(&invalid,HC_MENU_GAME_SLAYER)==HC_INTEGRITY);
        act(s,HC_MENU_LEFT);
        if (timed) assert(s->options.score_limit==50);
        act(s,HC_MENU_RIGHT);
        s->row[HC_QUICK_BATTLE]=11;
        assert(hc_session_action(&session,0,HC_MENU_CONFIRM,&request)==HC_OK);
        assert(request.command==HC_SESSION_LOAD && session.launch.game_variant==variant);
        assert(session.launch.options.score_limit==limit && session.launch.options.time_limit_seconds==600);
    }
}
int main(void) {
    objective_score_choices();
    navigation_and_all_rosters();weapon_cycle_and_solo_policy();profile_draft_and_keyboard();
    independent_controls_quality_and_failure_boundaries();vehicle_choices_follow_source_policy();
    gametype_variants_and_all_weapons();return 0;
}
