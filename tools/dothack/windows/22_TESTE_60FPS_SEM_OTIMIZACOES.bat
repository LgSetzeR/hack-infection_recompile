@echo off
REM Igual ao 20, com as otimizacoes novas DESLIGADAS (timers em lote, scratchpad direto, envio mascarado sem espera).
REM Use so se o 20 voltar a dar tela preta depois do load: se aqui nao acontecer, uma delas e a causa.
REM Gera run_60fps_sem_otim.log.
cd /d "%~dp0"
if not exist "%~dp0captures" mkdir "%~dp0captures"
set EXE=
for /r "%~dp0build-gpu" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel da GPU nao encontrado. Rode 1C_COMPILAR_GPU.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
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
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_60fps_sem_otim.log" 2>&1
