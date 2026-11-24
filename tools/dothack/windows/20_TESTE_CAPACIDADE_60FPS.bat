@echo off
REM TESTE DE CAPACIDADE para os 60fps (NAO e o modo 60fps final).
REM Forca o jogo a pedir 1 vsync por quadro (60fps) tambem em The World. A logica de campo ainda anda um passo por
REM quadro, entao TUDO vai rodar 2x mais rapido (andar, inimigos, efeitos): e de proposito, so para medir se o port
REM consegue desenhar Mac Anu e as batalhas a 60. NAO SALVE o jogo nesse modo.
REM Jogue 3-5 minutos: Mac Anu, uma area de campo e uma batalha. Gera run_60fps.log e captures\perf_*.csv.
REM Compile antes com 1C_COMPILAR_GPU.bat.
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
set PS2X_RENDERER=vulkan
set PS2X_PGS_SCALE=4
set PS2X_WIDESCREEN=16:9
set PS2X_PGS_SHARP_TEXTURES=1
set PS2X_POSTFX_BLOOM=35
set PS2X_POSTFX_SUNRAYS=30
set PS2X_POSTFX_VIBRANCE=30
set PS2X_POSTFX_SSAO=50
set PS2X_DOTHACK_FPS=60
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_60fps.log" 2>&1
