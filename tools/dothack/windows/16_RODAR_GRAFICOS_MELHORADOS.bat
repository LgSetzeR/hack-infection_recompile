@echo off
REM GPU (Vulkan) com todas as melhorias graficas: resolucao interna 4x (superamostrada), widescreen 16:9,
REM texturas nitidas, brilho (bloom), raios de luz, cores vivas e oclusao de ambiente (SSAO).
REM Os efeitos (0 a 100) podem ser mudados aqui ou no menu do jogo (F1). Compile antes com 1C_COMPILAR_GPU.bat.
cd /d "%~dp0"
set EXE=
for /r "%~dp0build-gpu" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel da GPU nao encontrado. Rode 1C_COMPILAR_GPU.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_VU1_STATS=1
set PS2X_RENDERER=vulkan
set PS2X_PGS_SCALE=4
set PS2X_WIDESCREEN=16:9
set PS2X_PGS_SHARP_TEXTURES=1
set PS2X_POSTFX_BLOOM=35
set PS2X_POSTFX_SUNRAYS=30
set PS2X_POSTFX_VIBRANCE=30
set PS2X_POSTFX_SSAO=50
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_gpu_melhorado.log" 2>&1
