@echo off
rem Builds build\avr.dll (32-bit, static CRT) with the VS 2022 x86 toolchain.
setlocal
call "D:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist build\obj mkdir build\obj
if not exist build\gen mkdir build\gen
set FXC="C:\Program Files (x86)\Windows Kits\10\bin\10.0.22621.0\x86\fxc.exe"
%FXC% /nologo /T vs_3_0 /E main /O3 /Vn g_fullscreen_vs /Fh build\gen\fullscreen_vs.h shaders\fullscreen_vs.hlsl >nul || exit /b 1
%FXC% /nologo /T ps_3_0 /E main /O3 /Vn g_decal_ps /Fh build\gen\decal_ps.h shaders\decal_ps.hlsl || exit /b 1
set CF=/nologo /c /O2 /MT /EHsc /W3 /std:c++17 /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /Ithird_party\minhook\include /Ibuild\gen /Fobuild\obj\
cl %CF% src\*.cpp || exit /b 1
cl %CF% /TC third_party\minhook\src\buffer.c third_party\minhook\src\hook.c third_party\minhook\src\trampoline.c third_party\minhook\src\hde\hde32.c || exit /b 1
link /nologo /DLL /OPT:REF /OPT:ICF /SAFESEH:NO /OUT:build\avr.dll build\obj\*.obj user32.lib || exit /b 1
echo built %~dp0build\avr.dll
