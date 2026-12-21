@echo off
rem Builds build\winmm.dll (MSVC x64). Run from any folder.
setlocal
cd /d "%~dp0"
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if not exist build mkdir build
if not exist build\obj mkdir build\obj
set OPUS=..\voice_hook\third_party\opus
set OPUS_INC=/I%OPUS%\include /I%OPUS%\celt /I%OPUS%\silk /I%OPUS%\silk\float /I%OPUS%\src
set OPUS_DEF=/DOPUS_BUILD /DUSE_ALLOCA /DHAVE_LRINTF /DHAVE_LRINT "/DFORCE_OPUS_VERSION=\"1.5.2\""

if not exist build\opus.lib (
  cl /nologo /c /O2 /MT /W0 /GS- %OPUS_INC% %OPUS_DEF% /Fobuild\obj\ ^
     %OPUS%\src\opus.c %OPUS%\src\opus_decoder.c %OPUS%\src\opus_multistream.c %OPUS%\src\opus_multistream_decoder.c ^
     %OPUS%\celt\*.c %OPUS%\silk\*.c %OPUS%\silk\float\*.c || exit /b 1
  del /q build\obj\opus_custom_demo.obj 2>nul
  lib /nologo /out:build\opus.lib build\obj\*.obj || exit /b 1
  del /q build\obj\*.obj
)

ml64 /nologo /c /Fobuild\winmm_stubs.obj src\winmm_stubs.asm || exit /b 1
cl /nologo /c /O2 /MT /W3 /std:c++17 /EHs-c- /GR- /utf-8 /I%OPUS%\include /Fobuild\ ^
   src\dllmain.cpp src\main.cpp src\mixer.cpp src\menu.cpp src\loading_hook.cpp src\tv_hook.cpp || exit /b 1
link /nologo /DLL /OUT:build\winmm.dll /DEF:src\winmm.def /MACHINE:X64 /OPT:REF /OPT:ICF ^
   build\dllmain.obj build\main.obj build\mixer.obj build\menu.obj build\loading_hook.obj build\tv_hook.obj build\winmm_stubs.obj build\opus.lib ^
   kernel32.lib user32.lib || exit /b 1
copy /y build\winmm.dll build\mgv_voice.asi >nul || exit /b 1
echo OK: build\winmm.dll + build\mgv_voice.asi
