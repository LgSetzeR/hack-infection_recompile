@echo off
REM Diagnostico 3: em Mac Anu aperte F9 uma vez. Salva o estado do VU1 das proximas 400 execucoes em captures\vu1rec.
cd /d "%~dp0"
set EXE=
for /r "%~dp0build" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
for /r "%~dp0build-clang" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel nao encontrado. Rode 1_INSTALAR_E_COMPILAR.bat primeiro. & pause & exit /b 1)
if not exist "%~dp0captures\vu1rec" mkdir "%~dp0captures\vu1rec"
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_GS_STATS=1
set PS2X_VU1_THREADS=0
set PS2X_VU1_RECORD=captures/vu1rec
set PS2X_VU1_RECORD_ON_F9=400
set PS2X_VIF1_F9=4000
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run.log" 2>&1
