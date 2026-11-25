@echo off
REM Compila a versao que desenha pela GPU (Vulkan). Baixa o paraLLEl-GS na 1a vez. Nao mexe nas outras versoes.
cd /d "%~dp0"
set PS2X_BUILD_GPU=1
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0setup_build.ps1"
echo.
echo Pronto. Procure a linha GPU OK ou GPU FALHOU acima.
pause
