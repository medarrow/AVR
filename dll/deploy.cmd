@echo off
rem Copies build\avr.dll next to WoW.exe and makes sure dlls.txt loads it (and no longer CamInfo.dll, its old name).
rem   deploy.cmd [gamedir]   (default F:\Games\RavenCraft). WoW must be closed to replace a loaded DLL.
setlocal
set GAME=%~1
if "%GAME%"=="" set GAME=F:\Games\RavenCraft
copy /y "%~dp0build\avr.dll" "%GAME%\avr.dll" || exit /b 1
findstr /x /i /c:"CamInfo.dll" "%GAME%\dlls.txt" >nul && powershell -NoProfile -Command "$f='%GAME%\dlls.txt'; (Get-Content $f) | Where-Object { $_ -ne 'CamInfo.dll' } | Set-Content -Encoding ascii $f"
findstr /x /i /c:"avr.dll" "%GAME%\dlls.txt" >nul || echo avr.dll>>"%GAME%\dlls.txt"
echo deployed avr.dll to %GAME%
