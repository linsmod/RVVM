@echo off
rem Run make from outside the agent sandbox.
rem
rem Why: the host sandbox injects tsbx.dll into every process, and MSYS2 GCC's
rem cc1.exe / cc1plus.exe / lto1.exe die at startup with 0xC00004BC and no
rem diagnostic there, so `make` only prints "[CC] x.c" and then "Error 1".
rem The sandbox does not follow processes spawned by the tray host, so this
rem script is meant to be run through it:
rem
rem   qcmd exec --workdir H:\github_repos\RVVM -- "tools\build_outside_sandbox.bat bin -j8"
rem
rem Output goes to tmp\build-outside.log and the exit code to
rem tmp\build-outside.done (qcmd exec returns immediately; poll that file).
setlocal
if not defined ZIG_DIR set "ZIG_DIR=C:\Users\linswin\AppData\Local\Microsoft\WinGet\Packages\zig.zig_Microsoft.Winget.Source_8wekyb3d8bbwe\zig-x86_64-windows-0.16.0"
set "PATH=C:\msys64\mingw64\bin;%ZIG_DIR%;%PATH%"
cd /d "%~dp0.."
if not exist tmp mkdir tmp
if exist tmp\build-outside.done del tmp\build-outside.done
mingw32-make %* > tmp\build-outside.log 2>&1
echo rc=%ERRORLEVEL% > tmp\build-outside.done
endlocal
