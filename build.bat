@echo off
setlocal
cd /d "%~dp0"

rem "build.bat setup prebuilt" only packs the ZeroZip.exe, build\ZeroZipShell.dll and build\ZeroZip.msix
rem already there (CI signs them first), without compiling anything.
if /i "%1"=="setup" if /i "%2"=="prebuilt" goto :setup

for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo MSVC build tools not found.
    exit /b 1
)
call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1 || exit /b 1

if not exist build mkdir build

rem Third-party code changes rarely, so it is compiled once and reused.
if not exist build\deps.lib (
    if not exist build\deps mkdir build\deps
    cl /nologo /c /O2 /MT /W0 /DZSTD_DISABLE_ASM /DZSTD_LEGACY_SUPPORT=0 /DZSTD_STRIP_ERROR_STRINGS=0 ^
       third_party\zstd\common\*.c third_party\zstd\decompress\*.c /Fobuild\deps\ || exit /b 1
    cl /nologo /c /O2 /MT /W0 /DMINIZ_NO_STDIO /DMINIZ_NO_TIME /DMINIZ_NO_ARCHIVE_APIS /DMINIZ_NO_DEFLATE_APIS ^
       third_party\miniz\miniz.c /Fobuild\deps\ || exit /b 1
    lib /nologo /out:build\deps.lib build\deps\*.obj || exit /b 1
    rmdir /s /q build\deps
)
rem UnRAR, built as its own UnRARDll project builds it, minus the DLL.
if not exist build\unrar.lib (
    if not exist build\unrar mkdir build\unrar
    pushd third_party\unrar
    cl /nologo /c /O2 /MT /W0 /EHsc /DRARDLL /DUNRAR /DSILENT /Fo..\..\build\unrar\ ^
       archive.cpp arcread.cpp blake2s.cpp cmddata.cpp consio.cpp crc.cpp crypt.cpp dll.cpp encname.cpp errhnd.cpp ^
       extinfo.cpp extract.cpp filcreat.cpp file.cpp filefn.cpp filestr.cpp find.cpp getbits.cpp global.cpp hash.cpp ^
       headers.cpp isnt.cpp largepage.cpp match.cpp motw.cpp options.cpp pathfn.cpp qopen.cpp rar.cpp rarvm.cpp ^
       rawread.cpp rdwrfn.cpp rijndael.cpp rs.cpp rs16.cpp scantree.cpp secpassword.cpp sha1.cpp sha256.cpp ^
       smallfn.cpp strfn.cpp strlist.cpp system.cpp threadpool.cpp timefn.cpp ui.cpp unicode.cpp unpack.cpp volume.cpp
    if errorlevel 1 (popd & exit /b 1)
    popd
    lib /nologo /out:build\unrar.lib build\unrar\*.obj || exit /b 1
    rmdir /s /q build\unrar
)

set CFLAGS=/nologo /utf-8 /std:c++17 /O2 /MT /W4 /EHsc /DUNICODE /D_UNICODE /DMINIZ_NO_STDIO /DMINIZ_NO_TIME /DMINIZ_NO_ARCHIVE_APIS /DMINIZ_NO_DEFLATE_APIS

if "%1"=="test" (
    cl %CFLAGS% /Fobuild\ src\engine.cpp src\zipcrypt.cpp tests\zztest.cpp build\deps.lib build\unrar.lib /Fe:build\zztest.exe ^
       /link /SUBSYSTEM:CONSOLE user32.lib advapi32.lib shell32.lib ole32.lib bcrypt.lib || exit /b 1
    echo Built build\zztest.exe
    exit /b 0
)

rem The Windows 11 right-click entry: a small DLL Explorer loads, and the package that registers
rem it. Both are installed next to ZeroZip.exe, by the installer.
cl %CFLAGS% /LD /Fobuild\ src\shell.cpp /Fe:build\ZeroZipShell.dll ^
   /link /DEF:src\shell.def /OPT:REF shell32.lib shlwapi.lib ole32.lib advapi32.lib || exit /b 1
if exist build\package rmdir /s /q build\package
mkdir build\package
copy /y assets\package\* build\package >nul || exit /b 1
rem The package version comes from ZEROZIP_PACKAGE_VERSION in src\resource.h, stamped into the copy.
powershell -NoProfile -ExecutionPolicy Bypass -File tools\stamp-manifest.ps1 -Header src\resource.h -Manifest build\package\AppxManifest.xml >nul || exit /b 1
"%WindowsSdkVerBinPath%x64\makeappx.exe" pack /d build\package /p build\ZeroZip.msix /nv /o >nul || exit /b 1

rc /nologo /fo build\zerozip.res src\zerozip.rc || exit /b 1
cl %CFLAGS% /Fobuild\ src\main.cpp src\gfx.cpp src\engine.cpp src\zipcrypt.cpp src\update.cpp build\zerozip.res build\deps.lib build\unrar.lib /Fe:ZeroZip.exe ^
   /link /SUBSYSTEM:WINDOWS /OPT:REF /OPT:ICF /DEPENDENTLOADFLAG:0x800 user32.lib ole32.lib shell32.lib shlwapi.lib dwmapi.lib advapi32.lib ^
   d2d1.lib dwrite.lib kernel32.lib bcrypt.lib || exit /b 1
echo Built ZeroZip.exe

if /i "%1"=="setup" goto :setup
exit /b 0

:setup
rem The installer: Inno Setup 6.7 or newer, build\ZeroZip-<version>-setup.exe. An ISCC environment
rem variable (CI sets it to the Inno Setup it checked) is used as it is; otherwise it is looked for.
if defined ISCC if not exist "%ISCC%" (
    echo ISCC is set to "%ISCC%", which is not there.
    exit /b 1
)
set "PF86=%ProgramFiles(x86)%"
for %%d in ("%LOCALAPPDATA%\Programs\Inno Setup 7" "%PF86%\Inno Setup 7" "%ProgramFiles%\Inno Setup 7" "%LOCALAPPDATA%\Programs\Inno Setup 6" "%PF86%\Inno Setup 6" "%ProgramFiles%\Inno Setup 6") do (
    if not defined ISCC if exist "%%~d\ISCC.exe" set "ISCC=%%~d\ISCC.exe"
)
if not defined ISCC for /f "delims=" %%i in ('where ISCC.exe 2^>nul') do if not defined ISCC set "ISCC=%%i"
if not defined ISCC (
    echo Inno Setup not found. Install Inno Setup 6.7 or newer ^(winget install JRSoftware.InnoSetup^), or put ISCC.exe on PATH.
    exit /b 1
)
"%ISCC%" installer\ZeroZip.iss || exit /b 1
