@echo off
REM Joga com todas as melhorias: resolucao 4x, widescreen 16:9, texturas nitidas, bloom, raios de luz, cores vivas, SSAO.
REM Os efeitos (0 a 100) podem ser mudados aqui ou no menu do jogo (F1). Log em logs\jogo.log.
cd /d "%~dp0"
set EXE=
for /r "%CD%\build-gpu" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel nao encontrado. Rode 1_COMPILAR.bat primeiro. & pause & exit /b 1)
if not exist "%CD%\logs" mkdir "%CD%\logs"
if not exist "%CD%\captures" mkdir "%CD%\captures"
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_RENDERER=vulkan
set PS2X_PGS_SCALE=4
set PS2X_WIDESCREEN=16:9
set PS2X_PGS_SHARP_TEXTURES=1
set PS2X_POSTFX_BLOOM=35
set PS2X_POSTFX_SUNRAYS=30
set PS2X_POSTFX_VIBRANCE=30
set PS2X_POSTFX_SSAO=50
"%EXE%" "%CD%\iso\SLUS_202.67" > "%CD%\logs\jogo.log" 2>&1
