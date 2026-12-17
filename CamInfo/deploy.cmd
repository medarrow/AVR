@echo off
rem Copies build\CamInfo.dll next to WoW.exe and makes sure dlls.txt loads it.
rem   deploy.cmd [gamedir]   (default F:\Games\RavenCraft). WoW must be closed to replace a loaded DLL.
setlocal
set GAME=%~1
if "%GAME%"=="" set GAME=F:\Games\RavenCraft
copy /y "%~dp0build\CamInfo.dll" "%GAME%\CamInfo.dll" || exit /b 1
findstr /x /c:"CamInfo.dll" "%GAME%\dlls.txt" >nul || echo CamInfo.dll>>"%GAME%\dlls.txt"
echo deployed CamInfo.dll to %GAME%
