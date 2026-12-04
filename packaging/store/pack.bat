@echo off
setlocal
cd /d "%~dp0"
echo.
echo  ===== Vitality - Microsoft Store package =====
echo.
if not exist "Vitality.exe" (
  echo  Put Vitality.exe ^(your Release build, renamed^) in this folder first, then run this again.
  echo.
  pause & exit /b 1
)
echo  Copy these from Partner Center ^> your app ^> Product identity:
echo.
set /p NAME=  Package/Identity/Name        :
set /p PUB=  Package/Identity/Publisher   :
set /p PUBNAME=  Package/Properties/PublisherDisplayName :
set VER=1.3.2.0
set /p VER=  Version (Enter = 1.3.2.0)    :
echo.
for /f "delims=" %%i in ('dir /b /s /o-n "%ProgramFiles(x86)%\Windows Kits\10\bin\*makeappx.exe" 2^>nul ^| findstr /i "\\x64\\"') do if not defined MAKEAPPX set "MAKEAPPX=%%i"
if not defined MAKEAPPX (
  echo  makeappx.exe not found. In the Visual Studio Installer, add "Windows 11 SDK" ^(Individual components^), then run this again.
  pause & exit /b 1
)
if exist build rmdir /s /q build
mkdir build\Assets
copy /y Vitality.exe build\ >nul
copy /y Assets\*.png build\Assets\ >nul
powershell -NoProfile -Command "$m = Get-Content -Raw 'AppxManifest.template.xml'; $m = $m.Replace('__NAME__', $env:NAME).Replace('__PUBLISHER__', $env:PUB).Replace('__PUBNAME__', $env:PUBNAME).Replace('__VERSION__', $env:VER); Set-Content -Encoding UTF8 'build\AppxManifest.xml' $m"
"%MAKEAPPX%" pack /d build /p Vitality.msix /o
if errorlevel 1 ( echo. & echo  Packing failed - see the message above. & pause & exit /b 1 )
echo.
echo  Done: Vitality.msix is ready. Upload it in Partner Center ^> Packages.
echo.
pause
