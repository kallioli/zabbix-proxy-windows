!	IF "$(CURLINCDIR)" != ""
!		IF EXISTS("$(CURLINCDIR)\curl\curl.h")
CFLAGS =	$(CFLAGS) /DCURL_STATICLIB
INCS =	$(INCS) /I "$(CURLINCDIR)"
!		ELSE
!			ERROR CURLINCDIR "$(CURLINCDIR)" cannot find "$(CURLINCDIR)\curl\curl.h"
!		ENDIF
!	ELSE
!		ERROR Please specify directory containing libcurl header files (e. g. CURLINCDIR="\somepath\include").
!	ENDIF

!	IF "$(CURLLIBDIR)" != ""
!		IF EXISTS("$(CURLLIBDIR)\libcurl.lib")
LIBS = $(LIBS) "$(CURLLIBDIR)\libcurl.lib"
!		ELSEIF EXISTS("$(CURLLIBDIR)\libcurl-d.lib")
LIBS = $(LIBS) "$(CURLLIBDIR)\libcurl-d.lib"
!		ELSE
!			ERROR CURLLIBDIR "$(CURLLIBDIR)" cannot find neither "$(CURLLIBDIR)\libcurl.lib" nor "$(CURLLIBDIR)\libcurl-d.lib"
!		ENDIF
!	ELSE
!		ERROR Please specify directory containing libcurl libraries (e. g. CURLLIBDIR="\somepath\lib").
!	ENDIF

# Statically linked libcurl needs this for its IDN support.
LIBS = $(LIBS) normaliz.lib

!	IF "$(ZLIBLIBDIR)" != ""
# zlib 1.3.1 names its static library zs.lib on Windows, so that it does not
# collide with the import library of zlib1.dll; later vcpkg ports install it as
# libzs.lib. Older builds used zlib.lib or zlibstatic.lib.
!		IF EXISTS("$(ZLIBLIBDIR)\libzs.lib")
LIBS = $(LIBS) "$(ZLIBLIBDIR)\libzs.lib"
!		ELSEIF EXISTS("$(ZLIBLIBDIR)\zs.lib")
LIBS = $(LIBS) "$(ZLIBLIBDIR)\zs.lib"
!		ELSEIF EXISTS("$(ZLIBLIBDIR)\zlib.lib")
LIBS = $(LIBS) "$(ZLIBLIBDIR)\zlib.lib"
!		ELSEIF EXISTS("$(ZLIBLIBDIR)\zlibstatic.lib")
LIBS = $(LIBS) "$(ZLIBLIBDIR)\zlibstatic.lib"
!		ELSEIF EXISTS("$(ZLIBLIBDIR)\zsd.lib")
LIBS = $(LIBS) "$(ZLIBLIBDIR)\zsd.lib"
!		ELSEIF EXISTS("$(ZLIBLIBDIR)\zlibd.lib")
LIBS = $(LIBS) "$(ZLIBLIBDIR)\zlibd.lib"
!		ELSE
!			ERROR ZLIBLIBDIR "$(ZLIBLIBDIR)" cannot find "$(ZLIBLIBDIR)\libzs.lib", "$(ZLIBLIBDIR)\zs.lib", "$(ZLIBLIBDIR)\zlib.lib" nor "$(ZLIBLIBDIR)\zlibstatic.lib"
!		ENDIF
!	ELSE
!		ERROR Please specify directory containing zlib libraries (e. g. ZLIBLIBDIR="\somepath\lib").
!	ENDIF

!	IF "$(ZLIBINCDIR)" != ""
!		IF EXISTS("$(ZLIBINCDIR)\zlib.h")
INCS =	$(INCS) /I "$(ZLIBINCDIR)"
!		ELSE
!			ERROR ZLIBINCDIR "$(ZLIBINCDIR)" cannot find "$(ZLIBINCDIR)\zlib.h"
!		ENDIF
!	ELSE
!		ERROR Please specify directory containing zlib header files (e. g. ZLIBINCDIR="\somepath\include").
!	ENDIF
