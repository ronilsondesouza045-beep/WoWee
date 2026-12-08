@echo off
rem Serve an extracted tree to thin clients on this machine and on the LAN.
rem
rem   serve.bat                 uses D:\wowee-world
rem   serve.bat E:\wowee-data   uses another tree
rem   serve.bat D:\wowee-world SECRET
rem
rem The second argument is the bearer token. Without one the whole tree is open
rem to anyone who can reach the port, which is fine on a trusted LAN and is not
rem fine the moment a tunnel is in front of it.

setlocal
set ROOT=%~1
if "%ROOT%"=="" set ROOT=D:\wowee-world
set TOKEN=%~2

if not exist "%ROOT%\manifest.json" (
    echo No manifest.json in "%ROOT%".
    echo Point this at the tree tools\stream\extract_mpq.py produced.
    exit /b 1
)

if "%TOKEN%"=="" (
    python "%~dp0bridge_server.py" --root "%ROOT%" --port 8787
) else (
    python "%~dp0bridge_server.py" --root "%ROOT%" --port 8787 --token "%TOKEN%"
)
