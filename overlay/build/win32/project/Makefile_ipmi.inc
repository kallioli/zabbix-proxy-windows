# IPMI support through OpenIPMI. vcpkg has no OpenIPMI port, so the library is
# built from source (build_openipmi.bat) and its install tree is pointed to
# here with IPMIINCDIR and IPMILIBDIR. Leave both unset and the proxy builds
# without IPMI, exactly as before: nothing of zbxipmi is compiled, and IPMI
# items are reported as unsupported.
#
# The library is static: OPENIPMI_STATIC keeps its headers from declaring
# everything as imported from a DLL. Its RMCP+ code needs the OpenSSL that
# Makefile_tls.inc already links; bcrypt.lib and ws2_32.lib are in LIBS too.
#
# OpenIPMI's own event loop is POSIX only. The proxy brings the OS handler
# OpenIPMI runs on instead: src\libs\zbxwin\ipmi_os_hnd_win.c.

!	IF "$(IPMIINCDIR)" != "" || "$(IPMILIBDIR)" != ""

!		IF "$(IPMIINCDIR)" == ""
!			ERROR Please specify directory containing OpenIPMI header files (e. g. IPMIINCDIR="\somepath\include").
!		ENDIF

!		IF "$(IPMILIBDIR)" == ""
!			ERROR Please specify directory containing OpenIPMI libraries (e. g. IPMILIBDIR="\somepath\lib").
!		ENDIF

!		IF !EXISTS("$(IPMIINCDIR)\OpenIPMI\ipmiif.h")
!			ERROR IPMIINCDIR "$(IPMIINCDIR)" cannot find "$(IPMIINCDIR)\OpenIPMI\ipmiif.h"
!		ENDIF

!		IF !EXISTS("$(IPMILIBDIR)\OpenIPMI.lib")
!			ERROR IPMILIBDIR "$(IPMILIBDIR)" cannot find "$(IPMILIBDIR)\OpenIPMI.lib"
!		ENDIF

CFLAGS =	$(CFLAGS) /DHAVE_OPENIPMI /DOPENIPMI_STATIC
INCS =	$(INCS) /I "$(IPMIINCDIR)"
LIBS =	$(LIBS) "$(IPMILIBDIR)\OpenIPMI.lib"

OBJS =	$(OBJS) \
	..\..\..\src\libs\zbxipmi\checks_ipmi.o \
	..\..\..\src\libs\zbxipmi\ipmi.o \
	..\..\..\src\libs\zbxipmi\ipmi_manager.o \
	..\..\..\src\libs\zbxipmi\ipmi_poller.o \
	..\..\..\src\libs\zbxipmi\ipmi_protocol.o \
	..\..\..\src\libs\zbxwin\ipmi_os_hnd_win.o

!	ENDIF
