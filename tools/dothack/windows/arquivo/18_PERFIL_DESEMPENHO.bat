@echo off
REM Mede o desempenho e grava o som que sai do PC, para achar onde o jogo perde tempo.
REM Mesmo visual do 16. Jogue 3-5 minutos passando pelas cenas pesadas (Mac Anu, batalhas, troca de area).
REM Gera: run_perfil.log, captures\audio_host.raw e captures\spu_som.raw. Compile antes com 1C_COMPILAR_GPU.bat.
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
set PS2X_AUDIO_DUMP=%~dp0captures\audio_host.raw
set PS2X_SPU2_DUMP=%~dp0captures\spu_som.raw
set PS2X_RENDERER=vulkan
set PS2X_PGS_SCALE=4
set PS2X_WIDESCREEN=16:9
set PS2X_PGS_SHARP_TEXTURES=1
set PS2X_POSTFX_BLOOM=35
set PS2X_POSTFX_SUNRAYS=30
set PS2X_POSTFX_VIBRANCE=30
set PS2X_POSTFX_SSAO=50
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_perfil.log" 2>&1
