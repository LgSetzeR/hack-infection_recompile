@echo off
REM Clique duas vezes. Instala as ferramentas (so na 1a vez) e compila o port do .hack//INFECTION.
cd /d "%~dp0"
powershell -NoProfile -ExecutionPolicy Bypass -File "%~dp0setup_build.ps1"
echo.
echo Pronto. Pode fechar esta janela (o log fica em build.log nesta pasta).
pause
