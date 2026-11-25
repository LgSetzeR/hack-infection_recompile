@echo off
REM Diagnostico dos personagens: jogue ate Mac Anu e aperte F9 UMA vez em cada situacao:
REM  1) de frente para o Orca  2) olhando para onde deveria estar o Chaos Gate  3) no campo, olhando o chao ao longe.
REM Depois feche o jogo. O Claude le o run_f9.log e as fotos em captures.
cd /d "%~dp0"
set EXE=
for /r "%~dp0build" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
for /r "%~dp0build-clang" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel nao encontrado. Rode 1_INSTALAR_E_COMPILAR.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_VU1_STATS=1
set PS2X_GS_STATS=1
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run_f9.log" 2>&1
