#ifndef AMDROID_VERSION_H
#define AMDROID_VERSION_H
/* The one place the version is written: About, uname and the boot screen read it.
 * Bump AMDROID_VERSION_BASE for a release; the build number auto-increments on build. */
#include "amdroid/buildver.h"
#define AMDROID_VERSION_BASE "0.1.11-sbb1"
#define AMDROID_VERSION AMDROID_VERSION_BASE "+b" AMDROID_BUILDVER
#endif
