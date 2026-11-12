@echo off
REM Captura do VU1 (o processador que monta os modelos 3D) para o Claude: aperte F9 uma vez quando aparecer o defeito
REM (ex.: a boca da menina na cutscene) e outra vez de frente para um personagem com a luz estourada. Depois feche o jogo.
REM Roda a versao que desenha pela GPU (Vulkan). Compile antes com 1C_COMPILAR_GPU.bat.
cd /d "%~dp0"
set EXE=
for /r "%~dp0build-gpu" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel da GPU nao encontrado. Rode 1C_COMPILAR_GPU.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_VU1_STATS=1
set PS2X_RENDERER=vulkan
if exist "%~dp0captures\vu1rec" rmdir /s /q "%~dp0captures\vu1rec"
mkdir "%~dp0captures\vu1rec"
set PS2X_VU1_THREADS=0
set PS2X_VU1_RECORD=captures/vu1rec
set PS2X_VU1_RECORD_ON_F9=500
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_vu1_gpu.log" 2>&1
