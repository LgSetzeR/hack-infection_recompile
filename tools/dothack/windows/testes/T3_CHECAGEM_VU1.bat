@echo off
REM Checagem da VU1 em paralelo: cada resultado e comparado com a execucao em serie (fica mais lento, e normal).
REM Velocidade normal. Ande 2-3 minutos por Mac Anu. Log em logs\checagem.log.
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
set PS2X_VU1_PARALLEL_CHECK=1
"%EXE%" "%CD%\iso\SLUS_202.67" > "%CD%\logs\checagem.log" 2>&1
