@echo off
rem Starts the PGR4 port in the headset (the active OpenXR runtime; SteamVR running). Logs go to out\play.log.
rem PGR4_VR_EYE=5120x5120 sets the eye size (default: what the headset recommends).
cd /d "%~dp0"
if not exist out mkdir out
set PGR4_TITLE_UPDATE_DIR=out\tu2
set PGR4_VR=1
build\rel\pgr4.exe game > out\play.log 2>&1
