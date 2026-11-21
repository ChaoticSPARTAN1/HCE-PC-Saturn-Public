#include "hc/ui.h"
#include "hc/menu.h"
/* Exit: Match every current GBA screen/row/value/default/save/cancel and source-derived visual, with reviewed Saturn controls/profiles/split changes. Retain unsupported and unresolved rows visibly. */
HcStatus hc_ui_open(HcRuntime *runtime, const HcUiRequest *request) {
    if (!runtime || !request || !request->state) return HC_INVALID_ARGUMENT;
    if(request->player!=request->state->owner) return HC_NOT_READY;
    return hc_menu_open(request->state,request->screen);
}
HcStatus hc_ui_navigate(HcRuntime *runtime, const HcUiRequest *request) {
    if (!runtime || !request || !request->state || !request->result || !request->events) return HC_INVALID_ARGUMENT;
    if(request->event_count!=1) return HC_CAPACITY;
    return hc_menu_action(request->state,request->player,request->events[0],request->result);
}
HcStatus hc_ui_draw(HcRuntime *runtime, const HcUiRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_ui_edit_profile(HcRuntime *runtime, const HcUiRequest *request) {
    if (!runtime || !request || !request->state) return HC_INVALID_ARGUMENT;
    if(request->player!=request->state->owner) return HC_NOT_READY;
    return hc_menu_open(request->state,HC_PLAYER_PROFILE);
}
HcStatus hc_ui_save_profile(HcRuntime *runtime, const HcUiRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_ui_cancel(HcRuntime *runtime, const HcUiRequest *request) {
    HcMenuResult result;
    if (!runtime || !request || !request->state) return HC_INVALID_ARGUMENT;
    return hc_menu_action(request->state,request->player,HC_MENU_BACK,request->result?request->result:&result);
}
HcStatus hc_ui_load_overview(HcRuntime *runtime, const HcUiRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_ui_pause(HcRuntime *runtime, const HcUiRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_ui_scoreboard(HcRuntime *runtime, const HcUiRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
HcStatus hc_ui_capabilities(HcRuntime *runtime, const HcUiRequest *request) {
    if (!runtime || !request) return HC_INVALID_ARGUMENT;
    return HC_NOT_IMPLEMENTED;
}
