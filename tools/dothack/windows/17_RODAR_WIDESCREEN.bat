@echo off
REM Igual ao 9 (GPU), em widescreen 16:9 (a camera mostra mais dos lados). Videos e menus continuam 4:3.
cd /d "%~dp0"
set EXE=
for /r "%~dp0build-gpu" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel da GPU nao encontrado. Rode 1C_COMPILAR_GPU.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_VU1_STATS=1
set PS2X_RENDERER=vulkan
set PS2X_WIDESCREEN=16:9
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_gpu_wide.log" 2>&1
