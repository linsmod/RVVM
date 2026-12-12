@echo off
where python >nul 2>&1
if errorlevel 1 (
    echo StartService: python not found on PATH
    exit /b 1
)
python "%~dp0tools\start_service.py" %*
exit /b %ERRORLEVEL%
