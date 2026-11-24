@echo off
setlocal EnableExtensions
if not exist "%~dp0plugins\FEAR.RenderDiagnostics.asi" (
    echo Extract this script beside FEAR.exe along with the plugins folder.
    pause
    exit /b 1
)
type nul > "%~dp0plugins\FEAR.RenderDiagnostics.request"
if errorlevel 1 (
    echo Could not write the capture request to the plugins folder.
    pause
    exit /b 1
)
exit /b 0
