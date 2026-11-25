@echo off
REM Roda pela GPU gravando uma foto da tela a cada ~2 segundos e o som tocado, em captures\gpu_frames e captures\,
REM para o Claude poder ver e ouvir o que aparece no seu PC. Jogue normalmente por alguns minutos e feche.
REM Roda a versao que desenha pela GPU (Vulkan). Compile antes com 1C_COMPILAR_GPU.bat.
cd /d "%~dp0"
set EXE=
for /r "%~dp0build-gpu" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel da GPU nao encontrado. Rode 1C_COMPILAR_GPU.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_VU1_STATS=1
set PS2X_RENDERER=vulkan
if exist "%~dp0captures\gpu_frames" rmdir /s /q "%~dp0captures\gpu_frames"
mkdir "%~dp0captures\gpu_frames"
set PS2X_FRAME_DUMP_DIR=%~dp0captures\gpu_frames
set PS2X_FRAME_DUMP_FROM=300
set PS2X_FRAME_DUMP_INTERVAL=120
set PS2X_FRAME_DUMP_MAX=500
set PS2X_AUDIO_DUMP=%~dp0captures\audio_played.raw
set PS2X_SPU2_DMA_TRACE=1
set PS2X_SPU2_DMA_DUMP=%~dp0captures\audio_stream.raw
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_gpu_captura.log" 2>&1
