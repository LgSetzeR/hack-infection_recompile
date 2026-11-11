@echo off
REM Diagnostico: igual ao 2, com mais informacoes no run.log. Aperte F9 no ponto com problema (salva tela, RAM e desenhos em captures\).
cd /d "%~dp0"
set EXE=
for /r "%~dp0build" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
for /r "%~dp0build-clang" %%f in (ps2EntryRunner.exe) do if exist "%%f" set EXE=%%f
if not defined EXE (echo Executavel nao encontrado. Rode 1_INSTALAR_E_COMPILAR.bat primeiro. & pause & exit /b 1)
set PS2X_FPS_TRACE=1
set PS2X_KEYS_ARROWS_CAMERA=1
set PS2X_IOP_IOMAN_TRACE=1
set PS2X_DOTHACK_OBJTRACE=1
set PS2X_GS_STATS=1
"%EXE%" "%~dp0iso\SLUS_202.67" > "%~dp0run.log" 2>&1
