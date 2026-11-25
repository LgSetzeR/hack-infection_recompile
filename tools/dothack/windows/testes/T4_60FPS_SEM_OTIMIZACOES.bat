@echo off
REM Igual ao T2, com as otimizacoes recentes desligadas (scratchpad direto, envio mascarado sem espera, timers em lote).
REM Serve so para comparar se algo der errado no T2. Log em logs\60fps_sem_otim.log.
cd /d "%~dp0.."
set EXE=
for /r "%CD%\build-gpu" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel nao encontrado. Rode 1_COMPILAR.bat primeiro. & pause & exit /b 1)
if not exist "%CD%\logs" mkdir "%CD%\logs"
if not exist "%CD%\captures" mkdir "%CD%\captures"
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_FPS_TRACE=1
set PS2X_VU1_STATS=1
set PS2X_PROFILE=1
set PS2X_PROFILE_LINES=25
set PS2X_HITCH_LOG=1
set PS2X_STATS_LOG=1
set PS2X_VU1_JR_LOG=1
set PS2X_RENDERER=vulkan
set PS2X_PGS_SCALE=4
set PS2X_WIDESCREEN=16:9
set PS2X_PGS_SHARP_TEXTURES=1
set PS2X_POSTFX_BLOOM=35
set PS2X_POSTFX_SUNRAYS=30
set PS2X_POSTFX_VIBRANCE=30
set PS2X_POSTFX_SSAO=50
set PS2X_DOTHACK_FPS=60
set PS2X_SCRATCH_FAST=0
set PS2X_EE_TIMER_BATCH=0
set PS2X_VU1_LANE_LOG=0
"%EXE%" "%CD%\iso\SLUS_202.67" > "%CD%\logs\60fps_sem_otim.log" 2>&1
