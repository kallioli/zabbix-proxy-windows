/*
 * config.h for building OpenIPMI with MSVC. OpenIPMI's own comes out of
 * autoconf, which is not run here: build_openipmi.bat puts this directory
 * first on the include path and forces this file into every source (/FI),
 * since not all of them include config.h.
 */
#ifndef OPENIPMI_MSVC_CONFIG_H
#define OPENIPMI_MSVC_CONFIG_H

#define PACKAGE_VERSION "2.0.39"
#define OPENIPMI_VERSION "2.0.39"

#define HAVE_GETADDRINFO 1

/* gcc extensions the sources use freely */
#define __attribute__(x)

#include <malloc.h>
#define alloca _alloca

#define strcasecmp _stricmp
#define strncasecmp _strnicmp

#endif
