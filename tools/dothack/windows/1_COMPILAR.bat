@echo off
REM Compila o port (versao GPU/Vulkan). Feche o jogo antes. O resultado fica em build.log.
cd /d "%~dp0"
set PS2X_BUILD_GPU=1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0setup_build.ps1"
echo.
echo Pronto. Procure a linha GPU OK ou GPU FALHOU acima.
pause
