#ifndef AMDROID_GUI_H
#define AMDROID_GUI_H
#include "amdroid/types.h"
/* Runs the GUI until it is left. Returns the VT to switch to:
   2 = text shell, 1..9 = that VT, 3 = sign out (show the login screen). */
int gui_run(void);

/* The login screen: lists the accounts, signs one in with no password. 0 when signed in. */
int gui_login(void);
/* The start-up Wi-Fi step, before the login: names the Wi-Fi chip found and its driver, lists the networks around, joins the one picked and
 * remembers it (see wifi_setup_wanted() in wifi.h for when it is due). 1 = joined a network, 0 = "not now". */
int gui_wifi_setup(void);

/* A system service (telephony, for one) changed what should be on the screen. */
void gui_damage_all(void);
#endif
