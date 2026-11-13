@echo off
REM Igual ao 16 + FILTRO HD de texturas: menus, textos e 2D ampliados 4x com contornos arredondados (estilo xBR).
REM Para comparar, rode o 16 (sem filtro) e este. O filtro tambem fica no menu F1 (Video > Filtro HD de texturas),
REM mas so vale ao reiniciar o jogo. Compile antes com 1C_COMPILAR_GPU.bat (com o jogo fechado).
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
set PS2X_PGS_TEXTURE_UPSCALE=4
set PS2X_PGS_UPSCALE_DEBUG=1
set PS2X_POSTFX_BLOOM=35
set PS2X_POSTFX_SUNRAYS=30
set PS2X_POSTFX_VIBRANCE=30
set PS2X_POSTFX_SSAO=50
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_filtro_hd.log" 2>&1
