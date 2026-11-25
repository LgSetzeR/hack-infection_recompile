@echo off
REM Igual ao 9 (GPU), mas grava o som exatamente como o chip de som do jogo gerou (captures\spu_som.raw)
REM e o log de leituras do disco. Jogue ate uma cena com falas onde o som fica esquisito e feche o jogo.
cd /d "%~dp0"
set EXE=
for /r "%~dp0build-gpu" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel da GPU nao encontrado. Rode 1C_COMPILAR_GPU.bat primeiro. & pause & exit /b 1)
if not exist "%~dp0captures" mkdir "%~dp0captures"
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_VU1_STATS=1
set PS2X_RENDERER=vulkan
set PS2X_SPU2_DUMP=%~dp0captures\spu_som.raw
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0captures\run_audio.log" 2>&1
