@echo off
rem Serve a tree and give it a public https address, with nothing to sign up for.
rem
rem   serve-public.bat                        D:\wowee-world, no token
rem   serve-public.bat D:\wowee-world         same tree, spelled out
rem   serve-public.bat D:\wowee-world SECRET  with a bearer token
rem
rem cloudflared has to be on PATH, or dropped beside this file. It prints one
rem https://<random>.trycloudflare.com address - that is the bridge, and it is
rem what WOWEE_DATA_URL takes. The address changes every time this runs.
rem
rem With a token, clients also need WOWEE_DATA_TOKEN, or token= in remote.cfg.

setlocal
set ROOT=%~1
if "%ROOT%"=="" set ROOT=D:\wowee-world
set TOKEN=%~2

if not exist "%ROOT%\manifest.json" (
    echo No manifest.json in "%ROOT%".
    exit /b 1
)

set CF=cloudflared
if exist "%~dp0cloudflared.exe" set CF="%~dp0cloudflared.exe"

if "%TOKEN%"=="" (
    start "wowee bridge" cmd /c python "%~dp0bridge_server.py" --root "%ROOT%" --port 8787
) else (
    start "wowee bridge" cmd /c python "%~dp0bridge_server.py" --root "%ROOT%" --port 8787 --token "%TOKEN%"
)
timeout /t 5 /nobreak >nul
%CF% tunnel --url http://127.0.0.1:8787 --no-autoupdate
