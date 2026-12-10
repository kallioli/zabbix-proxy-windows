@echo off
rem Build OpenIPMI (static, MSVC x64) for the Windows proxy: the OpenIPMI.lib the
rem proxy's IPMI checks link.
rem
rem vcpkg has no OpenIPMI port and OpenIPMI itself only knows Windows through
rem MinGW, so the library is built here straight from its sources, without its
rem autoconf build system. Run from a shell where vcvars64 has already set up
rem the MSVC environment.
rem
rem   build_openipmi.bat <version> <install-dir> <vcpkg-dir>
rem
rem Only what the proxy needs is built: lib\ and utils\, into one library. The
rem POSIX event loop (unix\) is left out; the proxy brings its own OS handler
rem (src\libs\zbxwin\ipmi_os_hnd_win.c). OpenSSL from vcpkg provides the RMCP+
rem (IPMI 2.0) authentication and encryption.
rem
rem Set OPENIPMI_ZIP to an archive already on disk to skip the download.
rem
rem The install tree left under <install-dir> holds include\OpenIPMI\ and
rem lib\OpenIPMI.lib. Whatever links it must define OPENIPMI_STATIC before
rem including the headers, and link libcrypto, ws2_32 and bcrypt.

setlocal enabledelayedexpansion

set "VER=%~1"
rem made absolute: the build changes directory below
set "OUTDIR=%~f2"
set "VCPKG=%~f3"
set "HERE=%~dp0"

if "%VER%"=="" ( echo usage: build_openipmi.bat ^<version^> ^<install-dir^> ^<vcpkg-dir^> & exit /b 2 )
if "%~2"=="" ( echo usage: build_openipmi.bat ^<version^> ^<install-dir^> ^<vcpkg-dir^> & exit /b 2 )
if "%~3"=="" ( echo usage: build_openipmi.bat ^<version^> ^<install-dir^> ^<vcpkg-dir^> & exit /b 2 )

set "COMPAT=%HERE%openipmi\compat"
set "PATCH=%HERE%openipmi\openipmi-msvc.patch"

if not exist "%VCPKG%\include\openssl\ssl.h" (
    echo ERROR: OpenSSL headers not found under "%VCPKG%\include\openssl"
    exit /b 1
)
if not exist "%PATCH%" (
    echo ERROR: "%PATCH%" not found
    exit /b 1
)

if defined OPENIPMI_ZIP (
    echo === using the archive named by OPENIPMI_ZIP ===
    copy /y "%OPENIPMI_ZIP%" openipmi.zip >nul || exit /b 1
) else (
    echo === downloading OpenIPMI %VER% ===
    curl -L --fail -o openipmi.zip ^
        https://github.com/cminyard/openipmi/archive/refs/tags/v%VER%.zip || exit /b 1
)

echo === extracting ===
if exist openipmi-%VER% rmdir /s /q openipmi-%VER%
rem Only the three directories that are built: the rest of the archive holds
rem symbolic links (swig\perl), which tar cannot create without privilege.
tar -xf openipmi.zip openipmi-%VER%/lib openipmi-%VER%/utils openipmi-%VER%/include || exit /b 1
if not exist openipmi-%VER%\lib\ipmi_lan.c (
    echo ERROR: openipmi-%VER%\lib\ipmi_lan.c missing - download was not the source archive
    exit /b 1
)

cd openipmi-%VER% || exit /b 1
set "SRC=%CD%"

rem The patch teaches the Windows branches of two headers about MSVC: no
rem statement expressions, and a static library that imports and exports
rem nothing. git apply would resolve paths against an enclosing repository if
rem it found one (the CI checkout), so it is told not to look above this tree.
rem --ignore-whitespace lets a CRLF checkout of the patch apply to LF sources.
echo === patching for MSVC ===
for %%d in ("%SRC%\..") do set "GIT_CEILING_DIRECTORIES=%%~fd"
git apply --ignore-whitespace "%PATCH%" || exit /b 1
findstr /c:"OPENIPMI_STATIC" include\OpenIPMI\dllvisibility.h >nul || (
    echo ERROR: the MSVC patch did not reach include\OpenIPMI\dllvisibility.h
    exit /b 1
)

rem autoconf would generate this header; only the version is substituted.
echo === generating ipmiif.h ===
for /f "tokens=1-3 delims=." %%a in ("%VER%") do (
    set "V_MAJOR=%%a"
    set "V_MINOR=%%b"
    set "V_RELEASE=%%c"
)
powershell -NoProfile -Command "$c = Get-Content 'include\OpenIPMI\ipmiif.h.in' -Raw; $c = $c -replace '@OPENIPMI_VERSION_MAJOR@','%V_MAJOR%' -replace '@OPENIPMI_VERSION_MINOR@','%V_MINOR%' -replace '@OPENIPMI_VERSION_RELEASE@','%V_RELEASE%' -replace '@OPENIPMI_VERSION_EXTRA@','\"\"'; Set-Content 'include\OpenIPMI\ipmiif.h' $c -NoNewline" || exit /b 1

rem /MT matches the static C runtime the proxy links. config.h is forced into
rem every source because not all of them include it. IPMI_CHECK_LOCKS is what
rem OpenIPMI's own makefiles build with. lib\ and utils\ each have an md5.c, so
rem their objects go to separate directories.
set CFLAGS=/nologo /c /MT /O2 /W3 /std:c11 ^
    /DOPENIPMI_STATIC /DHAVE_CONFIG_H /DHAVE_OPENSSL /DIPMI_CHECK_LOCKS ^
    /D_CRT_SECURE_NO_WARNINGS /D_CRT_NONSTDC_NO_WARNINGS /D_WINSOCK_DEPRECATED_NO_WARNINGS ^
    /FI"%COMPAT%\config.h" /I"%COMPAT%" /I"%SRC%\include" /I"%VCPKG%\include"

if exist obj rmdir /s /q obj
mkdir obj\lib obj\utils || exit /b 1

echo === compiling utils ===
cl %CFLAGS% /Foobj\utils\ utils\*.c || exit /b 1
rem test programs, each with a main() of its own
del /q obj\utils\test_*.obj

echo === compiling lib ===
cl %CFLAGS% /Foobj\lib\ lib\*.c || exit /b 1

echo === archiving ===
if not exist "%OUTDIR%\lib" mkdir "%OUTDIR%\lib"
lib /nologo /OUT:"%OUTDIR%\lib\OpenIPMI.lib" obj\lib\*.obj obj\utils\*.obj || exit /b 1

echo === installing headers ===
if not exist "%OUTDIR%\include\OpenIPMI" mkdir "%OUTDIR%\include\OpenIPMI"
copy /y include\OpenIPMI\*.h "%OUTDIR%\include\OpenIPMI\" >nul || exit /b 1

if not exist "%OUTDIR%\lib\OpenIPMI.lib" (
    echo ERROR: OpenIPMI.lib did not land in the lib directory
    exit /b 1
)
if not exist "%OUTDIR%\include\OpenIPMI\ipmiif.h" (
    echo ERROR: ipmiif.h did not land in the include directory
    exit /b 1
)

echo === installed ===
dir /b "%OUTDIR%\lib"

endlocal
