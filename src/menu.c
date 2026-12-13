#include "hc/menu.h"
#include <string.h>

#define MENU_SIGNATURE UINT32_C(0x48434d31)
static const char keyboard[]="ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-. ";
static const uint8_t scores[5]={5,10,15,25,50};
static const uint8_t ctf_scores[5]={1,3,5,10,15};
/* The original timed King and Oddball presets use two minutes. Keep the
   shorter playtest choices in seconds, as used by the HUD and match rules. */
static const uint8_t timed_scores[]={5,10,15,25,50,2*60};

static unsigned score_choices(const HcMenuState *s, const uint8_t **limits) {
    if (s->options.mode == HC_GAME_CTF) {
        *limits = ctf_scores;
        return sizeof(ctf_scores) / sizeof(ctf_scores[0]);
    }
    if (s->game_variant == HC_MENU_GAME_KOTH || s->game_variant == HC_MENU_GAME_ODDBALL) {
        *limits = timed_scores;
        return sizeof(timed_scores) / sizeof(timed_scores[0]);
    }
    *limits = scores;
    return sizeof(scores) / sizeof(scores[0]);
}

static const HcMenuPresentation qualities[6]={
    {4,2,0,0,0},{4,2,0,1,0},{4,2,1,1,1},
    {2,1,1,2,1},{1,1,1,2,2},{0,0,1,2,2}
};
static const char *const main_rows[]={"CAMPAIGN","MULTIPLAYER","SETTINGS","GAME DEMOS","CREDITS"};
static const char *const multiplayer_rows[]={"COOPERATIVE PLAY","SPLIT SCREEN","SYSTEM LINK PLAY","EDIT GAMETYPES"};
static const char *const quick_rows[]={"MAP","GAME","BOTS","SKILL","SCORE","GUN 1","GUN 2","VEHICLES","SUICIDE","LADDERS","PISTOL","START GAME","LOCAL HUMANS"};
static const char *const settings_rows[]={"QUALITY","PLAYER PROFILE","CONTROLS","PERFORMANCE","SANDBOX","EDIT PLAYER","CREDITS"};
static const char *const profile_rows[]={"NAME","COLOR","SAVE"};
static const char *const control_rows[]={"BUTTON LAYOUT","MOTION AIM","SENSOR","SENSITIVITY","INVERT LOOK","AIM ASSIST","AIM SLOWDOWN","AUTO VERTICAL","RUMBLE","CALIBRATE","BUTTON GUIDE","SATURN PRESET"};
static const char *const performance_rows[]={"QUALITY","VEHICLES","WORLD VIEW","SURFACE DETAIL","IMPACT FX","DECALS"};
static const char *const vehicle_rows[]={"SIDE","VEHICLE SET","RESPAWN TIME"};
static const char *const custom_rows[]={"SIDE","VEHICLE SET","WARTHOG","GHOST","SCORPION",
    "ROCKET WARTHOG","BANSHEE","GUN TURRET","WRAITH","RESPAWN TIME"};
static const HcVehicleId custom_types[]={HC_WARTHOG_XBOX,HC_GHOST_XBOX,HC_SCORPION,
    HC_ROCKET_WARTHOG,HC_BANSHEE,HC_GUN_TURRET,HC_WRAITH};
static const char *const vehicle_sets[]={"DEFAULT","NONE","WARTHOGS","GHOSTS","SCORPIONS",
    "ROCKET HOGS","BANSHEES","GUN TURRETS","CUSTOM"};
static const uint16_t vehicle_respawn[]={0,30,60,90,120,180,300};
static const char *const vehicle_respawn_labels[]={"NEVER","30 SECONDS","60 SECONDS",
    "90 SECONDS","2 MINUTES","3 MINUTES","5 MINUTES"};
static const char *const game_variant_labels[HC_MENU_GAME_COUNT]={
    "SLAYER","CTF","TEAM SLAYER","KOTH","ODDBALL"
};
static const char *const weapon_labels[HC_WEAPONS]={
    "PISTOL","ASSAULT RIFLE","SNIPER RIFLE","ROCKET LAUNCHER","NEEDLER",
    "PLASMA RIFLE","SHOTGUN","PLASMA PISTOL","FUEL ROD GUN","FLAMETHROWER"
};
enum { MENU_VEHICLE_LIMIT=32 };

const char *hc_menu_game_label(HcMenuGameVariant variant) {
    return (unsigned)variant<HC_MENU_GAME_COUNT?game_variant_labels[variant]:NULL;
}
const char *hc_menu_weapon_label(int8_t weapon) {
    if(weapon==-1) return "NONE";
    return (weapon>=0 && (unsigned)weapon<HC_WEAPONS)?weapon_labels[weapon]:NULL;
}

const char *hc_menu_vehicle_set_label(HcVehicleSet set) {
    return (unsigned)set<HC_VEHICLE_SET_COUNT?vehicle_sets[set]:NULL;
}
const char *hc_menu_vehicle_respawn_label(uint16_t seconds) {
    unsigned i;
    for(i=0;i<sizeof(vehicle_respawn)/sizeof(vehicle_respawn[0]);++i)
        if(vehicle_respawn[i]==seconds) return vehicle_respawn_labels[i];
    return NULL;
}

unsigned hc_menu_row_count(HcScreen screen) {
    switch(screen) {
    case HC_MAIN:return sizeof(main_rows)/sizeof(main_rows[0]);
    case HC_MULTIPLAYER:return sizeof(multiplayer_rows)/sizeof(multiplayer_rows[0]);
    case HC_QUICK_BATTLE:return 13;case HC_SETTINGS:return sizeof(settings_rows)/sizeof(settings_rows[0]);
    case HC_PLAYER_PROFILE:return 3;case HC_CONTROLS:return 12;case HC_PERFORMANCE:return 6;
    case HC_VEHICLE_OPTIONS:return 3;case HC_CUSTOM_VEHICLES:return 10;
    case HC_SANDBOX:return 1;default:return 0;
    }
}
const char *hc_menu_row_label(HcScreen screen,unsigned row) {
    if(row>=hc_menu_row_count(screen)) return NULL;
    switch(screen) {
    case HC_MAIN:return main_rows[row];case HC_MULTIPLAYER:return multiplayer_rows[row];
    case HC_QUICK_BATTLE:return quick_rows[row];
    case HC_SETTINGS:return settings_rows[row];case HC_PLAYER_PROFILE:return profile_rows[row];
    case HC_CONTROLS:return control_rows[row];case HC_PERFORMANCE:return performance_rows[row];
    case HC_VEHICLE_OPTIONS:return vehicle_rows[row];case HC_CUSTOM_VEHICLES:return custom_rows[row];
    case HC_SANDBOX:return "RADIAL WEAPON CYCLE";default:return NULL;
    }
}
unsigned hc_menu_quality(const HcMenuPresentation *p) {
    unsigned i;
    if(!p) return 6;
    for(i=0;i<6;++i) if(p->vehicle_detail==qualities[i].vehicle_detail &&
       p->reference_view_scale==qualities[i].reference_view_scale && p->surface_detail==qualities[i].surface_detail &&
       p->effects==qualities[i].effects && p->decals==qualities[i].decals) return i;
    return 6;
}
static int name_valid(const char *name) {
    unsigned i;
    for(i=0;i<=HC_PROFILE_NAME;++i) {
        if(!name[i]) return i!=0;
        if(i==HC_PROFILE_NAME || !strchr(keyboard,name[i])) return 0;
    }
    return 0;
}
static HcStatus valid(const HcMenuState *s) {
    unsigned i;
    HcRosterLayout layout;
    if(!s || s->signature!=MENU_SIGNATURE || (unsigned)s->screen>=HC_MENU_SCREEN_COUNT ||
       (s->credits_return!=HC_MAIN && s->credits_return!=HC_SETTINGS) ||
       s->owner>=HC_HUMANS || s->player>=HC_HUMANS || (unsigned)s->pending>HC_MENU_CALIBRATE_PAD ||
       s->keyboard_key>=HC_MENU_KEYS || s->options.roster.kind!=HC_GAMEPLAY ||
       hc_roster_layout(s->options.roster,&layout)!=HC_OK || s->options.map>=HC_MAPS ||
       (unsigned)s->options.mode>HC_GAME_CTF || s->game_variant>=HC_MENU_GAME_COUNT ||
       s->options.difficulty>=4 || (unsigned)s->options.gun1>=HC_WEAPONS ||
       s->options.gun2<-1 || s->options.gun2>=HC_WEAPONS || s->options.gun2==(int)s->options.gun1 ||
       s->options.time_limit_seconds!=600 ||
       !hc_menu_vehicle_respawn_label(s->options.respawn_seconds) || s->vehicle_side>1 ||
       s->options.vehicle_set[0]>=HC_VEHICLE_SET_COUNT || s->options.vehicle_set[1]>=HC_VEHICLE_SET_COUNT ||
       s->vehicle_policy.map!=s->options.map || s->vehicle_policy.qualified>1 || s->vehicle_policy.custom_qualified>1 ||
       s->options.suicide>1 || s->options.ladders>1 || s->options.pistol_mode>1 || s->options.radial_weapon_cycle>1 ||
       s->presentation.vehicle_detail>4 || s->presentation.reference_view_scale>2 ||
       s->presentation.surface_detail>1 || s->presentation.effects>2 || s->presentation.decals>2) return HC_INTEGRITY;
    const uint8_t *limits;
    const unsigned count = score_choices(s, &limits);
    for(i=0;i<count && limits[i]!=s->options.score_limit;++i) {}
    if(i==count) return HC_INTEGRITY;
    for(i=0;i<HC_MENU_SCREEN_COUNT;++i) if(hc_menu_row_count((HcScreen)i) && s->row[i]>=hc_menu_row_count((HcScreen)i)) return HC_INTEGRITY;
    for(i=0;i<HC_HUMANS;++i) if(!name_valid(s->profiles[i].name) || s->profiles[i].color>=HC_MENU_COLORS ||
        s->control_options[i].aim_slowdown>1 || s->control_options[i].auto_vertical>1 ||
        s->profiles[i].controls.sensitivity<1 || s->profiles[i].controls.sensitivity>10 ||
        s->profiles[i].controls.aim_assist>HC_ASSIST_MAX || s->profiles[i].controls.invert_look>1 ||
        (unsigned)s->profiles[i].controls.preset>HC_PRESET_DIGITAL_CLASSIC) return HC_INTEGRITY;
    return HC_OK;
}
HcStatus hc_menu_defaults(HcMenuState *out,const HcProfile profiles[HC_HUMANS],uint8_t owner) {
    HcMenuState s;
    HcInputState check;
    unsigned i;
    if(!out || !profiles || owner>=HC_HUMANS) return HC_INVALID_ARGUMENT;
    memset(&s,0,sizeof(s));s.signature=MENU_SIGNATURE;s.owner=owner;s.player=owner;
    for(i=0;i<HC_HUMANS;++i) {
        if(!name_valid(profiles[i].name) || profiles[i].color>=HC_MENU_COLORS ||
           hc_input_init(&check,(uint8_t)i,&profiles[i].controls)!=HC_OK) return HC_INVALID_ARGUMENT;
        s.profiles[i]=profiles[i];s.control_options[i].aim_slowdown=1;s.control_options[i].auto_vertical=1;
    }
    s.screen=HC_TITLE;s.controls_return=HC_SETTINGS;s.credits_return=HC_MAIN;s.row[HC_QUICK_BATTLE]=11;
    s.options.roster.humans=1;s.options.roster.bots=3;s.options.roster.kind=HC_GAMEPLAY;
    s.options.difficulty=1;s.options.score_limit=15;s.options.gun1=HC_ASSAULT_RIFLE;s.options.gun2=HC_PISTOL;
    s.options.suicide=1;s.presentation=qualities[2];s.draft=s.profiles[owner];
    s.options.time_limit_seconds=600;
    *out=s;return HC_OK;
}
static int screen_supported(HcScreen screen) {
    return screen==HC_TITLE || screen==HC_MAIN || screen==HC_MULTIPLAYER || screen==HC_QUICK_BATTLE || screen==HC_SETTINGS ||
        screen==HC_PLAYER_PROFILE || screen==HC_CONTROLS || screen==HC_PERFORMANCE || screen==HC_SANDBOX ||
        screen==HC_SYSTEM_LINK || screen==HC_CREDITS || screen==HC_NAME_KEYBOARD || screen==HC_BUTTON_GUIDE ||
        screen==HC_VEHICLE_OPTIONS || screen==HC_CUSTOM_VEHICLES;
}
HcStatus hc_menu_open(HcMenuState *s,HcScreen screen) {
    HcStatus status;
    if(!s) return HC_INVALID_ARGUMENT;
    status=valid(s);if(status!=HC_OK) return status;
    if(!screen_supported(screen)) return HC_NOT_IMPLEMENTED;
    if(s->pending!=HC_MENU_NO_REQUEST) return HC_NOT_READY;
    if(s->revision==UINT32_MAX) return HC_CAPACITY;
    if(screen==HC_PLAYER_PROFILE) s->draft=s->profiles[s->player];
    if(screen==HC_CREDITS && s->screen!=HC_CREDITS)
        s->credits_return=s->screen==HC_SETTINGS?HC_SETTINGS:HC_MAIN;
    if(screen==HC_VEHICLE_OPTIONS || screen==HC_CUSTOM_VEHICLES) {
        screen=s->options.vehicle_set[s->vehicle_side]==HC_VEHICLE_SET_CUSTOM?
            HC_CUSTOM_VEHICLES:HC_VEHICLE_OPTIONS;
    }
    s->screen=screen;s->note=HC_MENU_NOTE_NONE;++s->revision;return HC_OK;
}
HcStatus hc_menu_set_owner(HcMenuState *s,uint8_t owner) {
    HcStatus status;
    if(!s || owner>=HC_HUMANS) return HC_INVALID_ARGUMENT;
    status=valid(s);if(status!=HC_OK) return status;
    if(s->screen!=HC_TITLE || s->pending!=HC_MENU_NO_REQUEST) return HC_NOT_READY;
    if(s->revision==UINT32_MAX) return HC_CAPACITY;
    s->owner=owner;s->player=owner;s->draft=s->profiles[owner];++s->revision;return HC_OK;
}
static unsigned cycle(unsigned value,int delta,unsigned count) {
    return delta<0?(value+count-1)%count:(value+1)%count;
}
HcStatus hc_menu_set_vehicle_policy(HcMenuState *s,const HcMenuVehiclePolicy *policy) {
    HcStatus status;
    unsigned side,type;
    if(!s || !policy) return HC_INVALID_ARGUMENT;
    status=valid(s);if(status!=HC_OK) return status;
    if(policy->map!=s->options.map || policy->qualified>1 ||
       policy->custom_qualified>policy->qualified) return HC_INVALID_ARGUMENT;
    for(side=0;side<2;++side) for(type=0;type<HC_VEHICLE_COUNT;++type) {
        if((!policy->qualified && (policy->allowed[side][type] || policy->defaults[side][type])) ||
           (!policy->custom_qualified && policy->custom_sites[side][type])) return HC_INVALID_ARGUMENT;
    }
    if(!memcmp(&s->vehicle_policy,policy,sizeof(*policy))) return HC_OK;
    if(s->pending!=HC_MENU_NO_REQUEST) return HC_NOT_READY;
    if(s->revision==UINT32_MAX) return HC_CAPACITY;
    s->vehicle_policy=*policy;++s->revision;return HC_OK;
}
int hc_menu_vehicle_available(const HcMenuState *s) {
    unsigned side,type;
    if(!s || !s->vehicle_policy.qualified) return 0;
    for(side=0;side<2;++side) for(type=0;type<HC_VEHICLE_COUNT;++type) {
        if(s->vehicle_policy.allowed[side][type] || s->vehicle_policy.defaults[side][type] ||
           s->vehicle_policy.custom_sites[side][type]) return 1;
    }
    return 0;
}
static unsigned custom_type(const HcMenuState *s,unsigned row) {
    unsigned type=custom_types[row-2];
    if(hc_maps[s->options.map].edition==HC_PC && (type==HC_WARTHOG_XBOX || type==HC_GHOST_XBOX))
        ++type;
    return type;
}
unsigned hc_menu_vehicle_custom_capacity(const HcMenuState *s,unsigned row) {
    unsigned capacity;
    if(!s || s->vehicle_side>1 || s->options.map>=HC_MAPS || !s->vehicle_policy.custom_qualified ||
       row<2 || row>=2+sizeof(custom_types)/sizeof(custom_types[0])) return 0;
    capacity=s->vehicle_policy.custom_sites[s->vehicle_side][custom_type(s,row)];
    return capacity>MENU_VEHICLE_LIMIT?MENU_VEHICLE_LIMIT:capacity;
}
unsigned hc_menu_vehicle_custom_count(const HcMenuState *s,unsigned row) {
    unsigned capacity=hc_menu_vehicle_custom_capacity(s,row), requested;
    if(!capacity) return 0;
    requested=s->vehicle_custom[s->vehicle_side][custom_types[row-2]];
    return requested<capacity?requested:capacity;
}
static HcMenuNote resolve_vehicles(const HcMenuState *s,uint8_t counts[2][HC_VEHICLE_COUNT]) {
    static const HcVehicleSet type_sets[HC_VEHICLE_COUNT]={
        HC_VEHICLE_SET_WARTHOGS,HC_VEHICLE_SET_WARTHOGS,HC_VEHICLE_SET_ROCKET_HOGS,
        HC_VEHICLE_SET_GHOSTS,HC_VEHICLE_SET_GHOSTS,HC_VEHICLE_SET_SCORPIONS,
        HC_VEHICLE_SET_BANSHEES,HC_VEHICLE_SET_TURRETS
    };
    const HcMenuVehiclePolicy *p=&s->vehicle_policy;
    unsigned total=0,side,type,count,requested,group;
    memset(counts,0,2*HC_VEHICLE_COUNT);
    if(p->qualified && !hc_menu_vehicle_available(s)) return HC_MENU_NOTE_NONE;
    for(side=0;side<2;++side) {
        HcVehicleSet set=(HcVehicleSet)s->options.vehicle_set[side];
        if((!p->qualified && set!=HC_VEHICLE_SET_DEFAULT && set!=HC_VEHICLE_SET_NONE) ||
           (set==HC_VEHICLE_SET_CUSTOM && !p->custom_qualified)) return HC_MENU_NOTE_SOURCE_PENDING;
        for(type=0;type<HC_VEHICLE_COUNT;++type) {
            count=0;
            if(set==HC_VEHICLE_SET_DEFAULT) count=p->defaults[side][type];
            else if(set==HC_VEHICLE_SET_CUSTOM) {
                group=type==HC_WARTHOG_PC?HC_WARTHOG_XBOX:type==HC_GHOST_PC?HC_GHOST_XBOX:type;
                requested=s->vehicle_custom[side][group];
                count=requested<p->custom_sites[side][type]?requested:p->custom_sites[side][type];
            } else if(set==type_sets[type]) count=p->allowed[side][type];
            total+=count;counts[side][type]=(uint8_t)count;
        }
    }
    return total>MENU_VEHICLE_LIMIT?HC_MENU_NOTE_VEHICLE_CAPACITY:HC_MENU_NOTE_NONE;
}
static void request_match(HcMenuState *s) {
    uint8_t counts[2][HC_VEHICLE_COUNT];
    s->note=resolve_vehicles(s,counts);
    if(s->note!=HC_MENU_NOTE_NONE) return;
    memcpy(s->options.vehicles,counts,sizeof(counts));
    s->pending=HC_MENU_START_MATCH;
}
static void change_vehicles(HcMenuState *s,unsigned row,int delta) {
    unsigned i,capacity,type;
    int count;
    uint8_t counts[2][HC_VEHICLE_COUNT];
    uint8_t *set=&s->options.vehicle_set[s->vehicle_side];
    if(!hc_menu_vehicle_available(s)) {
        s->note=s->vehicle_policy.qualified?HC_MENU_NOTE_UNAVAILABLE:HC_MENU_NOTE_SOURCE_PENDING;
        return;
    }
    if(!row) s->vehicle_side^=1;
    else if(row==1) *set=(uint8_t)cycle(*set,delta,HC_VEHICLE_SET_COUNT);
    else if(row==hc_menu_row_count(s->screen)-1) {
        for(i=0;vehicle_respawn[i]!=s->options.respawn_seconds;++i) {}
        s->options.respawn_seconds=vehicle_respawn[cycle(i,delta,sizeof(vehicle_respawn)/sizeof(vehicle_respawn[0]))];
    } else {
        capacity=hc_menu_vehicle_custom_capacity(s,row);
        count=(int)hc_menu_vehicle_custom_count(s,row)+delta;
        if(!capacity) s->note=HC_MENU_NOTE_SOURCE_PENDING;
        else if(count>=0 && (unsigned)count<=capacity) {
            uint8_t previous;
            type=custom_types[row-2];previous=s->vehicle_custom[s->vehicle_side][type];
            s->vehicle_custom[s->vehicle_side][type]=(uint8_t)count;
            if(resolve_vehicles(s,counts)==HC_MENU_NOTE_VEHICLE_CAPACITY && delta>0) {
                s->vehicle_custom[s->vehicle_side][type]=previous;s->note=HC_MENU_NOTE_VEHICLE_CAPACITY;
            }
        }
    }
    s->screen=s->options.vehicle_set[s->vehicle_side]==HC_VEHICLE_SET_CUSTOM?
        HC_CUSTOM_VEHICLES:HC_VEHICLE_OPTIONS;
    s->row[s->screen]=(uint8_t)row;
}
static void quality_step(HcMenuState *s,int delta) {
    unsigned index=hc_menu_quality(&s->presentation);
    index=index==6?(delta<0?5:0):cycle(index,delta,6);
    s->presentation=qualities[index];
}
static void keyboard_action(HcMenuState *s,HcMenuAction action) {
    size_t length=0;
    while(length<HC_PROFILE_NAME && s->draft.name[length]) ++length;
    if(action==HC_MENU_LEFT) s->keyboard_key=(uint8_t)cycle(s->keyboard_key,-1,HC_MENU_KEYS);
    if(action==HC_MENU_RIGHT) s->keyboard_key=(uint8_t)cycle(s->keyboard_key,1,HC_MENU_KEYS);
    if(action==HC_MENU_UP) s->keyboard_key=(uint8_t)((s->keyboard_key+HC_MENU_KEYS-10)%HC_MENU_KEYS);
    if(action==HC_MENU_DOWN) s->keyboard_key=(uint8_t)((s->keyboard_key+10)%HC_MENU_KEYS);
    if(action==HC_MENU_BACK || (action==HC_MENU_CONFIRM && s->keyboard_key==39)) {
        if(length) s->draft.name[length-1]=0;
    } else if(action==HC_MENU_START || (action==HC_MENU_CONFIRM && s->keyboard_key==40)) {
        if(length) s->screen=HC_PLAYER_PROFILE;
    } else if(action==HC_MENU_CONFIRM && s->keyboard_key<39 && length<HC_PROFILE_NAME) {
        s->draft.name[length]=keyboard[s->keyboard_key];s->draft.name[length+1]=0;
    }
}
static void select_map(HcMenuState *s, uint8_t map) {
    s->options.map = map;
    memset(&s->vehicle_policy,0,sizeof(s->vehicle_policy));
    s->vehicle_policy.map = map;
    memset(s->options.vehicles,0,sizeof(s->options.vehicles));
}

HcStatus hc_menu_select_map(HcMenuState *s, uint8_t map) {
    if (!s || map >= HC_MAPS) return HC_INVALID_ARGUMENT;
    HcStatus status = valid(s);
    if (status != HC_OK) return status;
    if (s->pending != HC_MENU_NO_REQUEST) return HC_NOT_READY;
    if (s->options.map == map) return HC_OK;
    if (s->revision == UINT32_MAX) return HC_CAPACITY;
    select_map(s,map);
    ++s->revision;
    return HC_OK;
}

static void apply_variant(HcMenuState *s, HcMenuGameVariant variant) {
    s->game_variant = (uint8_t)variant;
    s->options.mode = variant == HC_MENU_GAME_CTF ? HC_GAME_CTF : HC_GAME_SLAYER;
    s->options.score_limit = variant == HC_MENU_GAME_CTF ? 3 :
                             variant == HC_MENU_GAME_TEAM_SLAYER ? 25 : 15;
}

HcStatus hc_menu_select_variant(HcMenuState *s, HcMenuGameVariant variant) {
    if (!s || (unsigned)variant >= HC_MENU_GAME_COUNT) return HC_INVALID_ARGUMENT;
    HcStatus status = valid(s);
    if (status != HC_OK) return status;
    if (s->pending != HC_MENU_NO_REQUEST) return HC_NOT_READY;
    if (s->game_variant == (uint8_t)variant &&
        s->options.mode == (variant == HC_MENU_GAME_CTF ? HC_GAME_CTF : HC_GAME_SLAYER))
        return HC_OK;
    if (s->revision == UINT32_MAX) return HC_CAPACITY;
    apply_variant(s, variant);
    ++s->revision;
    return HC_OK;
}

static void change_quick(HcMenuState *s,unsigned row,int delta) {
    unsigned i;
    int weapon;
    switch(row) {
    case 0:
        select_map(s,(uint8_t)cycle(s->options.map,delta,HC_MAPS));
        break;
    case 1: {
        unsigned current = (s->options.mode == HC_GAME_CTF && s->game_variant != HC_MENU_GAME_CTF) ?
            HC_MENU_GAME_CTF : s->game_variant;
        apply_variant(s, (HcMenuGameVariant)cycle(current, delta, HC_MENU_GAME_COUNT));
        break;
    }
    case 2:
        if((delta<0 && s->options.roster.bots) || (delta>0 && s->options.roster.bots<HC_ACTORS-s->options.roster.humans)) {
            s->options.roster.bots=(uint8_t)(s->options.roster.bots+delta);
        }
        break;
    case 3:if((delta<0 && s->options.difficulty) || (delta>0 && s->options.difficulty<3)) s->options.difficulty=(uint8_t)(s->options.difficulty+delta);break;
    case 4:{
        const uint8_t *limits;
        const unsigned count = score_choices(s, &limits);
        for(i=0;i<count && limits[i]!=s->options.score_limit;++i) {}
        if((delta<0 && i) || (delta>0 && i+1<count)) s->options.score_limit=limits[(int)i+delta];
        break;
    }
    case 5:weapon=s->options.gun1;do weapon=(int)cycle((unsigned)weapon,delta,HC_WEAPONS);while(weapon==s->options.gun2);s->options.gun1=(HcWeaponId)weapon;break;
    case 6:weapon=s->options.gun2<0?HC_WEAPONS:s->options.gun2;do weapon=(int)cycle((unsigned)weapon,delta,HC_WEAPONS+1);while(weapon==(int)s->options.gun1);s->options.gun2=weapon==HC_WEAPONS?-1:(int8_t)weapon;break;
    case 8:s->options.suicide^=1;break;case 9:s->options.ladders^=1;break;case 10:s->options.pistol_mode^=1;break;
    case 12:s->options.roster.humans=s->options.roster.humans==1?2:1;
        if(s->options.roster.bots>HC_ACTORS-s->options.roster.humans) s->options.roster.bots=HC_ACTORS-s->options.roster.humans;
        break;
    default:break;
    }
}
static void change_controls(HcMenuState *s,unsigned row,int delta,HcMenuResult *result) {
    HcInputProfile *p=&s->profiles[s->player].controls;
    HcInputProfile preset;
    switch(row) {
    case 3:if((delta<0 && p->sensitivity>1) || (delta>0 && p->sensitivity<10)) p->sensitivity=(uint8_t)(p->sensitivity+delta);break;
    case 4:p->invert_look^=1;break;
    case 5:if((delta<0 && p->aim_assist) || (delta>0 && p->aim_assist<HC_ASSIST_MAX)) p->aim_assist=(uint8_t)(p->aim_assist+delta);break;
    case 6:s->control_options[s->player].aim_slowdown^=1;break;
    case 7:s->control_options[s->player].auto_vertical^=1;break;
    case 9:s->pending=HC_MENU_CALIBRATE_PAD;return;
    case 10:s->screen=HC_BUTTON_GUIDE;return;
    case 11:
        (void)hc_input_make_profile((HcPreset)cycle(p->preset,delta,3),&preset);
        p->preset=preset.preset;p->primary=preset.primary;p->digital_fallback=preset.digital_fallback;break;
    default:s->note=HC_MENU_NOTE_UNAVAILABLE;return;
    }
    result->controls_changed=1;
}
HcStatus hc_menu_action(HcMenuState *state,uint8_t owner,HcMenuAction action,HcMenuResult *out) {
    HcMenuState s;
    HcMenuResult result={0};
    HcStatus status;
    unsigned row,count;
    int delta=action==HC_MENU_LEFT?-1:1;
    if(!state || !out || (unsigned)action>HC_MENU_START || owner>=HC_HUMANS) return HC_INVALID_ARGUMENT;
    if((uintptr_t)state>UINTPTR_MAX-sizeof(*state) || (uintptr_t)out>UINTPTR_MAX-sizeof(*out) ||
       ((uintptr_t)state<(uintptr_t)out+sizeof(*out) && (uintptr_t)out<(uintptr_t)state+sizeof(*state))) return HC_INVALID_ARGUMENT;
    status=valid(state);if(status!=HC_OK) return status;
    if(owner!=state->owner || state->pending!=HC_MENU_NO_REQUEST) return HC_NOT_READY;
    if(state->revision==UINT32_MAX) return HC_CAPACITY;
    if(!screen_supported(state->screen)) return HC_NOT_IMPLEMENTED;
    s=*state;s.note=HC_MENU_NOTE_NONE;row=s.row[s.screen];count=hc_menu_row_count(s.screen);
    if(s.screen==HC_NAME_KEYBOARD) keyboard_action(&s,action);
    else if(action==HC_MENU_UP || action==HC_MENU_DOWN) {
        if(count) {
            row=cycle(row,action==HC_MENU_UP?-1:1,count);
            s.row[s.screen]=(uint8_t)row;
        }
    } else if(action==HC_MENU_BACK) {
        switch(s.screen) {
        case HC_MAIN:s.screen=HC_TITLE;break;
        case HC_QUICK_BATTLE:s.screen=HC_MULTIPLAYER;break;
        case HC_MULTIPLAYER:case HC_SETTINGS:case HC_SYSTEM_LINK:s.screen=HC_MAIN;break;
        case HC_CREDITS:s.screen=s.credits_return;break;
        case HC_PLAYER_PROFILE:s.draft=s.profiles[s.player];s.screen=HC_SETTINGS;break;
        case HC_VEHICLE_OPTIONS:case HC_CUSTOM_VEHICLES:s.screen=HC_QUICK_BATTLE;break;
        case HC_CONTROLS:s.screen=s.controls_return;break;case HC_BUTTON_GUIDE:s.screen=HC_CONTROLS;break;
        case HC_PERFORMANCE:case HC_SANDBOX:s.screen=HC_SETTINGS;break;default:break;
        }
    } else if(s.screen==HC_TITLE) {
        if(action==HC_MENU_CONFIRM || action==HC_MENU_START) s.screen=HC_MAIN;
    } else if(s.screen==HC_MAIN && (action==HC_MENU_CONFIRM || action==HC_MENU_START)) {
        switch(row) {
        case 1:s.screen=HC_MULTIPLAYER;s.row[HC_MULTIPLAYER]=0;break;
        case 2:s.screen=HC_SETTINGS;break;
        case 4:s.credits_return=HC_MAIN;s.screen=HC_CREDITS;break;
        default:s.note=HC_MENU_NOTE_UNAVAILABLE;break;
        }
    } else if(s.screen==HC_MULTIPLAYER && (action==HC_MENU_CONFIRM || action==HC_MENU_START)) {
        if(row==1) s.screen=HC_QUICK_BATTLE;
        else s.note=HC_MENU_NOTE_UNAVAILABLE;
    } else if(s.screen==HC_QUICK_BATTLE) {
        if(action==HC_MENU_START || (action==HC_MENU_CONFIRM && row==11)) request_match(&s);
        else if(action==HC_MENU_CONFIRM && row==7) {
            s.vehicle_side=0;
            s.screen=s.options.vehicle_set[0]==HC_VEHICLE_SET_CUSTOM?HC_CUSTOM_VEHICLES:HC_VEHICLE_OPTIONS;
            s.row[s.screen]=0;
        } else if(action==HC_MENU_LEFT || action==HC_MENU_RIGHT) change_quick(&s,row,delta);
    } else if(s.screen==HC_VEHICLE_OPTIONS || s.screen==HC_CUSTOM_VEHICLES) {
        if(action==HC_MENU_START || action==HC_MENU_CONFIRM) s.screen=HC_QUICK_BATTLE;
        else if(action==HC_MENU_LEFT || action==HC_MENU_RIGHT) change_vehicles(&s,row,delta);
    } else if(s.screen==HC_SETTINGS) {
        if(action==HC_MENU_LEFT || action==HC_MENU_RIGHT) {
            if(!row) quality_step(&s,delta);
            if(row==5) s.player^=1;
        } else if(action==HC_MENU_CONFIRM || action==HC_MENU_START) {
            switch(row) {
            case 0:case 3:s.screen=HC_PERFORMANCE;break;
            case 1:s.draft=s.profiles[s.player];s.screen=HC_PLAYER_PROFILE;break;
            case 2:s.controls_return=HC_SETTINGS;s.screen=HC_CONTROLS;break;
            case 4:s.screen=HC_SANDBOX;break;
            case 5:s.player^=1;break;
            case 6:s.credits_return=HC_SETTINGS;s.screen=HC_CREDITS;break;
            }
        }
    } else if(s.screen==HC_PLAYER_PROFILE) {
        if(row==1 && (action==HC_MENU_LEFT || action==HC_MENU_RIGHT)) s.draft.color=(uint8_t)cycle(s.draft.color,delta,HC_MENU_COLORS);
        if(action==HC_MENU_CONFIRM && row==0) {s.screen=HC_NAME_KEYBOARD;s.keyboard_key=0;}
        if(action==HC_MENU_CONFIRM && row==2) {s.pending=HC_MENU_SAVE_PROFILE;s.note=HC_MENU_NOTE_SAVE_PENDING;}
    } else if(s.screen==HC_CONTROLS) {
        if(action==HC_MENU_LEFT || action==HC_MENU_RIGHT || action==HC_MENU_CONFIRM) change_controls(&s,row,delta,&result);
    } else if(s.screen==HC_PERFORMANCE) {
        if(action==HC_MENU_START) s.screen=HC_SETTINGS;
        if(action==HC_MENU_LEFT || action==HC_MENU_RIGHT || action==HC_MENU_CONFIRM) {
            switch(row) {
            case 0:quality_step(&s,delta);break;case 1:s.presentation.vehicle_detail=(uint8_t)cycle(s.presentation.vehicle_detail,delta,5);break;
            case 2:s.presentation.reference_view_scale=(uint8_t)cycle(s.presentation.reference_view_scale,delta,3);break;
            case 3:s.presentation.surface_detail^=1;break;case 4:s.presentation.effects=(uint8_t)cycle(s.presentation.effects,delta,3);break;
            case 5:s.presentation.decals=(uint8_t)cycle(s.presentation.decals,delta,3);break;default:break;
            }
        }
    } else if(s.screen==HC_SANDBOX) {
        if(action==HC_MENU_START) s.screen=HC_SETTINGS;
        if(action==HC_MENU_LEFT || action==HC_MENU_RIGHT || action==HC_MENU_CONFIRM)
            s.options.radial_weapon_cycle^=1;
    } else if(s.screen==HC_CREDITS && (action==HC_MENU_CONFIRM || action==HC_MENU_START)) {
        s.screen=s.credits_return;
    } else if((s.screen==HC_SYSTEM_LINK || s.screen==HC_BUTTON_GUIDE) &&
              (action==HC_MENU_CONFIRM || action==HC_MENU_START)) s.screen=s.screen==HC_BUTTON_GUIDE?HC_CONTROLS:HC_MAIN;
    ++s.revision;
    result.request=s.pending;result.player=s.player;result.screen_changed=s.screen!=state->screen;
    result.row_changed=!result.screen_changed && (s.row[s.screen]!=state->row[s.screen] ||
        (s.screen==HC_NAME_KEYBOARD && s.keyboard_key!=state->keyboard_key));
    result.options_changed=memcmp(&s.options,&state->options,sizeof(s.options))!=0 ||
        s.game_variant!=state->game_variant ||
        memcmp(&s.presentation,&state->presentation,sizeof(s.presentation))!=0 ||
        memcmp(s.vehicle_custom,state->vehicle_custom,sizeof(s.vehicle_custom))!=0;
    *state=s;*out=result;return HC_OK;
}
HcStatus hc_menu_ack_profile_save(HcMenuState *s,HcStatus saved) {
    HcStatus status;
    if(!s) return HC_INVALID_ARGUMENT;
    status=valid(s);if(status!=HC_OK) return status;
    if(s->pending!=HC_MENU_SAVE_PROFILE) return HC_NOT_READY;
    if(saved!=HC_OK) return saved;
    if(!name_valid(s->draft.name) || s->draft.color>=HC_MENU_COLORS) return HC_INTEGRITY;
    if(s->revision==UINT32_MAX) return HC_CAPACITY;
    s->profiles[s->player]=s->draft;s->pending=HC_MENU_NO_REQUEST;s->note=HC_MENU_NOTE_NONE;s->screen=HC_SETTINGS;++s->revision;
    return HC_OK;
}
HcStatus hc_menu_clear_request(HcMenuState *s) {
    HcStatus status;
    if(!s) return HC_INVALID_ARGUMENT;
    status=valid(s);if(status!=HC_OK) return status;
    if(s->revision==UINT32_MAX) return HC_CAPACITY;
    s->pending=HC_MENU_NO_REQUEST;s->note=HC_MENU_NOTE_NONE;++s->revision;return HC_OK;
}
