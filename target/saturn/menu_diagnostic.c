#include <jo/jo.h>
#include <string.h>
#include "hc/menu.h"
#include "pad_capture.h"

/* Logical/controller diagnostic only; source menu art and game/storage backends
   are not substituted by these platform-font labels. */
static HcRuntime runtime;
static HcMenuState menu;
static HcInputState players[HC_HUMANS];
static const HcInputContext contexts[HC_HUMANS]={HC_INPUT_MENU,HC_INPUT_MENU};
static const HcUseIntent intents[HC_HUMANS]={HC_INTENT_RELOAD,HC_INTENT_RELOAD};
static HcStatus fault;
static uint32_t observations,renders,event_counts[HC_HUMANS],requests,last_request,claims,gameplay_edges;
static HcScreen shown_screen=HC_ENDGAME;
volatile uint32_t menu_export[32];

static HcStatus neutral_boundary(void) {
    unsigned p;
    for(p=0;p<HC_HUMANS;++p) {
        HcInputRequest request;
        HcStatus status;
        memset(&request,0,sizeof(request));request.state=&players[p];request.profile=&menu.profiles[p].controls;
        status=hc_input_set_profile(&runtime,&request);
        if(status!=HC_OK) return status;
    }
    return HC_OK;
}
static HcStatus observation(const HcCapturedPads *frame) {
    unsigned p;
    HcStatus status=hc_input_capture_apply(&runtime,players,frame,contexts,intents);
    if(status!=HC_OK) return status;
    ++observations;
    for(p=0;p<HC_HUMANS;++p) {
        HcInputRequest request;
        HcActions actions,transitions[HC_INPUT_QUEUE];
        HcMenuEvent events[HC_INPUT_QUEUE];
        size_t count=0,menu_count=0,k;
        memset(&request,0,sizeof(request));request.state=&players[p];request.actions=&actions;
        request.tick=frame->sequence;request.transitions=transitions;request.transition_capacity=HC_INPUT_QUEUE;
        request.transition_count=&count;
        status=hc_input_consume_tick(&runtime,&request);if(status!=HC_OK) return status;
        if(actions.held || actions.pressed || actions.released) ++gameplay_edges;
        request.menu_events=(HcBuffer){events,sizeof(events),0};request.menu_event_count=&menu_count;
        status=hc_input_menu_events(&runtime,&request);if(status!=HC_OK) return status;
        event_counts[p]+=(uint32_t)menu_count;
        for(k=0;k<menu_count;++k) {
            HcMenuResult result;
            HcMenuAction action=events[k].action;
            if(menu.screen==HC_TITLE && p!=menu.owner && (action==HC_MENU_START || action==HC_MENU_CONFIRM)) {
                status=hc_menu_set_owner(&menu,(uint8_t)p);if(status!=HC_OK) return status;++claims;
            }
            if(p!=menu.owner) continue;
            status=hc_menu_action(&menu,(uint8_t)p,action,&result);if(status!=HC_OK) return status;
            if(result.request!=HC_MENU_NO_REQUEST) {
                last_request=result.request;++requests;
                /* No persistence/gameplay/calibration completion is fabricated.
                   Separate fixtures qualify input calibration and source sound. */
                status=hc_menu_clear_request(&menu);if(status!=HC_OK) return status;
            }
            if(result.screen_changed || result.controls_changed || result.request!=HC_MENU_NO_REQUEST) {
                status=neutral_boundary();if(status!=HC_OK) return status;
                break;
            }
        }
    }
    return HC_OK;
}
static void draw(void) {
    HcCapturedPads frame;
    HcCaptureStats stats={0};
    HcStatus producer=HC_OK,status=HC_NOT_READY;
    unsigned row,count;
    ++renders;
    while(fault==HC_OK && (status=hc_saturn_pad_capture_take(&frame))==HC_OK) fault=observation(&frame);
    if(fault==HC_OK && status!=HC_NOT_READY) fault=status;
    status=hc_saturn_pad_capture_status(&stats,&producer);
    if(status!=HC_OK) fault=status;
    count=hc_menu_row_count(menu.screen);
    if(shown_screen!=menu.screen) {jo_clear_screen();shown_screen=menu.screen;}
    jo_printf(1,1,"HCE+PC-SATURN MENU DIAGNOSTIC");
    jo_printf(1,2,"SCREEN %u OWNER P%u EDIT P%u",(unsigned)menu.screen,menu.owner+1,menu.player+1);
    jo_printf(1,3,"MAP %u HUMANS %u BOTS %u",menu.options.map+1,menu.options.roster.humans,menu.options.roster.bots);
    for(row=0;row<count;++row) jo_printf(2,(int)row+5,"%c %s",row==menu.row[menu.screen]?'>':' ',hc_menu_row_label(menu.screen,row));
    if(menu.screen==HC_TITLE) jo_printf(2,6,"A / START ON EITHER PAD");
    if(menu.screen==HC_NAME_KEYBOARD) jo_printf(2,6,"NAME %s KEY %u",menu.draft.name,menu.keyboard_key);
    jo_printf(1,20,"PROFILE COLORS %u/%u SENS %u/%u",menu.profiles[0].color,menu.profiles[1].color,
        menu.profiles[0].controls.sensitivity,menu.profiles[1].controls.sensitivity);
    jo_printf(1,21,"QUALITY %u NOTE %u REQ %u",hc_menu_quality(&menu.presentation),(unsigned)menu.note,last_request);
    jo_printf(1,22,"FAULT %u LOSS %u OBS %u",(unsigned)fault,(unsigned)stats.rejected_full,observations);
    jo_printf(1,24,"NO SOURCE MENU ART / NO GAME");
    jo_printf(1,25,"SAVE/LAUNCH REQUESTS ONLY");
    menu_export[0]=UINT32_C(0x48434d44);menu_export[1]=1;menu_export[2]=observations;
    menu_export[3]=menu.screen;menu_export[4]=menu.row[menu.screen];menu_export[5]=menu.owner;menu_export[6]=menu.player;
    menu_export[7]=menu.options.map;menu_export[8]=menu.options.roster.humans;menu_export[9]=menu.options.roster.bots;
    menu_export[10]=menu.options.gun1;menu_export[11]=(uint32_t)(menu.options.gun2+1);menu_export[12]=hc_menu_quality(&menu.presentation);
    menu_export[13]=last_request;menu_export[14]=requests;menu_export[15]=fault;menu_export[16]=(uint32_t)stats.rejected_full;menu_export[17]=producer;
    menu_export[18]=menu.profiles[0].color;menu_export[19]=menu.profiles[1].color;
    menu_export[20]=menu.profiles[0].controls.sensitivity;menu_export[21]=menu.profiles[1].controls.sensitivity;
    menu_export[22]=menu.profiles[0].controls.preset;menu_export[23]=menu.profiles[1].controls.preset;
    menu_export[24]=event_counts[0];menu_export[25]=event_counts[1];menu_export[26]=gameplay_edges;
    menu_export[27]=(uint32_t)stats.accepted;menu_export[28]=claims;menu_export[29]=menu.revision;menu_export[30]=sizeof(menu);menu_export[31]=renders;
}
void jo_main(void) {
    HcProfile profiles[HC_HUMANS];
    unsigned p;
    jo_core_init(JO_COLOR_Black);
    memset(profiles,0,sizeof(profiles));
    for(p=0;p<HC_HUMANS;++p) {
        memcpy(profiles[p].name,"PLAYER",7);profiles[p].color=2;
        fault=hc_input_make_profile(p==0?HC_PRESET_3D_MOVE:HC_PRESET_DIGITAL_CLASSIC,&profiles[p].controls);
        if(fault!=HC_OK) break;
        fault=hc_input_init(&players[p],(uint8_t)p,&profiles[p].controls);if(fault!=HC_OK) break;
    }
    if(fault==HC_OK) fault=hc_menu_defaults(&menu,profiles,0);
    if(fault==HC_OK) fault=hc_saturn_pad_capture_start();
    jo_core_add_callback(draw);jo_core_run();
}
