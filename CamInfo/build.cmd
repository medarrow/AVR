@echo off
rem Builds build\CamInfo.dll (32-bit, static CRT) with the VS 2022 x86 toolchain.
setlocal
call "D:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars32.bat" >nul || exit /b 1
cd /d "%~dp0"
if not exist build\obj mkdir build\obj
set CF=/nologo /c /O2 /MT /EHsc /W3 /std:c++17 /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /Ithird_party\minhook\include /Fobuild\obj\
cl %CF% src\caminfo.cpp || exit /b 1
cl %CF% /TC third_party\minhook\src\buffer.c third_party\minhook\src\hook.c third_party\minhook\src\trampoline.c third_party\minhook\src\hde\hde32.c || exit /b 1
link /nologo /DLL /OPT:REF /OPT:ICF /SAFESEH:NO /OUT:build\CamInfo.dll build\obj\*.obj || exit /b 1
echo built %~dp0build\CamInfo.dll
