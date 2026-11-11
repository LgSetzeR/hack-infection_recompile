@echo off
REM Diagnostico 2: conta as chamadas das funcoes de desenho do jogo (para achar o que falta em Mac Anu).
cd /d "%~dp0"
set EXE=
for /r "%~dp0build" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
for /r "%~dp0build-clang" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel nao encontrado. Rode 1_INSTALAR_E_COMPILAR.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_DOTHACK_CALLTRACE=1524d0,13f220,13eab0,13f860,1081d0,13e130,13e350,13e6c0,103eb0,103d90,148400,1412b0
set PS2X_GS_STATS=1
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run.log" 2>&1
