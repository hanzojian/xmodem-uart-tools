@echo off
setlocal
"%SystemRoot%\System32\WindowsPowerShell\v1.0\powershell.exe" -NoLogo -NoProfile -ExecutionPolicy RemoteSigned -File "%~dp0run.ps1" -InteractiveSetup %*
set "rc=%ERRORLEVEL%"
if not "%rc%"=="0" (
    echo.
    echo Startup or setup failed. See the error above and README.md.
    pause
)
exit /b %rc%
