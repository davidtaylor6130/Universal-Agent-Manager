@echo off
cd /d "%~dp0"
set "UAM_PYTHON="
call python -c "import sys; sys.exit(sys.version_info[0] != 3)" >nul 2>&1
if not errorlevel 1 set "UAM_PYTHON=python"
if defined UAM_PYTHON goto browser
call py -3 -c "import sys" >nul 2>&1
if not errorlevel 1 set "UAM_PYTHON=py -3"
if defined UAM_PYTHON goto browser
echo Python 3 is not installed, so the build menu opens here instead of in the browser.
echo To use the browser page, run: winget install --exact --id Python.Python.3.13
powershell -NoProfile -ExecutionPolicy Bypass -File build.ps1
pause
exit /b
:browser
call %UAM_PYTHON% tools\build-configurator\configurator.py
pause
