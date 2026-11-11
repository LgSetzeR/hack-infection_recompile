@echo off
REM Teste: o menu de titulo ainda nao aparece; este atalho escolhe "New Game" sozinho apos alguns segundos no menu.
cd /d "%~dp0"
set EXE=
for /r "%~dp0build" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
for /r "%~dp0build-clang" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel nao encontrado. Rode 1_INSTALAR_E_COMPILAR.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_DOTHACK_AUTONEWGAME=300
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run.log" 2>&1
