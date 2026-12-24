/* The list of apps. To add one: write apps/<name>.c with an app_t, declare it here
 * and add it to the table. The order here is the order of the keys 1, 2, 3, ...
 * (key 0 opens the Terminal). */
#include "amdroid/ui.h"

extern const app_t app_phone;
extern const app_t app_files;
extern const app_t app_tasks;
extern const app_t app_settings;
extern const app_t app_about;
extern const app_t app_calc;
extern const app_t app_clock;
extern const app_t app_notes;
extern const app_t app_network;
extern const app_t app_browser;
extern const app_t app_mvp;
extern const app_t app_store;
extern const app_t app_term;
extern const app_t app_music;
extern const app_t app_builder;
extern app_t app_win[UI_NWIN];

const app_t *const ui_apps[UI_MAX_APPS + 1] = {
    &app_phone,
    &app_files,
    &app_tasks,
    &app_store,
    &app_settings,
    &app_about,
    &app_calc,
    &app_clock,
    &app_notes,
    &app_network,
    &app_browser,
    &app_mvp,
    &app_term,
    &app_music,
    &app_builder,
    [UI_FIRST_WIN]     = &app_win[0],      /* windows for installed apps (appwin.c) */
    [UI_FIRST_WIN + 1] = &app_win[1],
    [UI_FIRST_WIN + 2] = &app_win[2],
    [UI_FIRST_WIN + 3] = &app_win[3],
    [UI_MAX_APPS]      = NULL,
};
