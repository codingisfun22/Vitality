@echo off
rem Makes the Microsoft Store screenshots: Vitality opens its best pages and saves 1920x1080 pictures
rem to "Vitality Store Screenshots" on your Desktop, then closes. Your settings are not changed.
cd /d "%~dp0"
if not exist "Vitality.exe" ( echo Put Vitality.exe in this folder first. & pause & exit /b 1 )
echo Making screenshots... keep your hands off the mouse for about 20 seconds.
start "" "%~dp0Vitality.exe" --storeshots
