@echo off
REM Compila tambem com o Clang (codigo mais rapido). Demora bastante na 1a vez. Depois disso o 1_INSTALAR_E_COMPILAR.bat mantem os dois atualizados.
cd /d "%~dp0"
set PS2X_BUILD_CLANG=1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0setup_build.ps1"
echo.
echo Pronto. Pode fechar esta janela (o log fica em build.log nesta pasta).
pause
