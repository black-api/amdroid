#ifndef AMDROID_SERVICES_H
#define AMDROID_SERVICES_H
/* The addresses of the online services this build talks to. They come from config/services.conf
 * (see config/services.example.conf); the Makefile writes them to services_gen.h. Nothing in the
 * source code names a particular server: a build without a config has no calling service and no
 * store, and says so. */
#include "amdroid/services_gen.h"
#ifndef SVC_AMTEL_SERVER
#define SVC_AMTEL_SERVER ""
#endif
#ifndef SVC_STORE_URL
#define SVC_STORE_URL ""
#endif
#ifndef SVC_STUN_SERVER
#define SVC_STUN_SERVER ""
#endif
#endif
