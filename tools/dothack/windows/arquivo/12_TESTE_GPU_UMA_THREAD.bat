@echo off
REM Teste: igual ao 9, mas com o VU1 em uma thread so. Veja se os personagens (Orca, Kite) ficam com as cores certas.
REM Roda a versao que desenha pela GPU (Vulkan). Compile antes com 1C_COMPILAR_GPU.bat.
cd /d "%~dp0"
set EXE=
for /r "%~dp0build-gpu" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel da GPU nao encontrado. Rode 1C_COMPILAR_GPU.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_VU1_STATS=1
set PS2X_RENDERER=vulkan
set PS2X_VU1_THREADS=0
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_gpu_1thread.log" 2>&1
