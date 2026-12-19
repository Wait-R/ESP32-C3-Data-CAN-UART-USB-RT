@echo off
setlocal
set "PYTHONUTF8=1"
set "PYTHONNOUSERSITE=1"
set "PYTHONPATH="
if exist "%~dp0.venv\Scripts\python.exe" goto isolated
py.exe -3 -c "import sys;sys.exit(sys.version_info < (3,10))" >nul 2>&1
if not errorlevel 1 goto launcher
python.exe -c "import sys;sys.exit(sys.version_info < (3,10))" >nul 2>&1
if errorlevel 1 goto missing
python.exe -B "%~dp0station.py" %*
goto finished
:launcher
py.exe -3 -B "%~dp0station.py" %*
goto finished
:isolated
"%~dp0.venv\Scripts\python.exe" -B "%~dp0station.py" %*
goto finished
:missing
echo Install Python 3.11+ with pip and add python.exe to PATH. See bench\WINDOWS.md.
exit /b 2
:finished
set "result=%errorlevel%"
if "%~1"=="" pause
exit /b %result%
