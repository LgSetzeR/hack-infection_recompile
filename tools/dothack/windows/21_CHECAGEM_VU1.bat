@echo off
REM CHECAGEM da VU1 em paralelo: cada resultado e comparado com a execucao em serie (fica mais lento, e normal).
REM Liga o envio mascarado sem espera (PS2X_VU1_LANE_LOG=1, desligado no jogo normal). Velocidade normal (30fps). Ande 2-3 minutos por Mac Anu e, se der, entre numa batalha.
REM Gera run_checagem.log. Compile antes com 1C_COMPILAR_GPU.bat.
cd /d "%~dp0"
if not exist "%~dp0captures" mkdir "%~dp0captures"
set EXE=
for /r "%~dp0build-gpu" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel da GPU nao encontrado. Rode 1C_COMPILAR_GPU.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_VU1_STATS=1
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
set PS2X_VU1_PARALLEL_CHECK=1
set PS2X_VU1_LANE_LOG=1
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_checagem.log" 2>&1
