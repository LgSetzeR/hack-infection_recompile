@echo off
REM Organiza a pasta uma vez: tudo o que era de testes antigos vai para "arquivo" (nada e apagado).
cd /d "%~dp0"
echo Organizando a pasta...
if not exist "arquivo" mkdir "arquivo"
if not exist "arquivo\bats_antigos" mkdir "arquivo\bats_antigos"
if not exist "arquivo\logs_antigos" mkdir "arquivo\logs_antigos"
if not exist "arquivo\extras" mkdir "arquivo\extras"
if not exist "logs" mkdir "logs"
if exist "1_INSTALAR_E_COMPILAR.bat" move /y "1_INSTALAR_E_COMPILAR.bat" "arquivo\bats_antigos\" >nul
if exist "1B_COMPILAR_CLANG.bat" move /y "1B_COMPILAR_CLANG.bat" "arquivo\bats_antigos\" >nul
if exist "1C_COMPILAR_GPU.bat" move /y "1C_COMPILAR_GPU.bat" "arquivo\bats_antigos\" >nul
if exist "2_RODAR_DOTHACK.bat" move /y "2_RODAR_DOTHACK.bat" "arquivo\bats_antigos\" >nul
if exist "3_RODAR_PULANDO_MENU.bat" move /y "3_RODAR_PULANDO_MENU.bat" "arquivo\bats_antigos\" >nul
if exist "4_DIAGNOSTICO.bat" move /y "4_DIAGNOSTICO.bat" "arquivo\bats_antigos\" >nul
if exist "5_DIAGNOSTICO_DESENHO.bat" move /y "5_DIAGNOSTICO_DESENHO.bat" "arquivo\bats_antigos\" >nul
if exist "6_TESTE_SEM_RECORTE.bat" move /y "6_TESTE_SEM_RECORTE.bat" "arquivo\bats_antigos\" >nul
if exist "7_DIAGNOSTICO_VU1.bat" move /y "7_DIAGNOSTICO_VU1.bat" "arquivo\bats_antigos\" >nul
if exist "8_DIAGNOSTICO_VELOCIDADE.bat" move /y "8_DIAGNOSTICO_VELOCIDADE.bat" "arquivo\bats_antigos\" >nul
if exist "9_RODAR_GPU_VULKAN.bat" move /y "9_RODAR_GPU_VULKAN.bat" "arquivo\bats_antigos\" >nul
if exist "9B_RODAR_GPU_VULKAN_2X.bat" move /y "9B_RODAR_GPU_VULKAN_2X.bat" "arquivo\bats_antigos\" >nul
if exist "10_CAPTURA_GPU.bat" move /y "10_CAPTURA_GPU.bat" "arquivo\bats_antigos\" >nul
if exist "11_DIAGNOSTICO_PERSONAGENS_F9.bat" move /y "11_DIAGNOSTICO_PERSONAGENS_F9.bat" "arquivo\bats_antigos\" >nul
if exist "12_TESTE_GPU_UMA_THREAD.bat" move /y "12_TESTE_GPU_UMA_THREAD.bat" "arquivo\bats_antigos\" >nul
if exist "13A_TESTE_ANIM_TUDO_ANTIGO.bat" move /y "13A_TESTE_ANIM_TUDO_ANTIGO.bat" "arquivo\bats_antigos\" >nul
if exist "13B_TESTE_ANIM_ROTACAO_ANTIGA.bat" move /y "13B_TESTE_ANIM_ROTACAO_ANTIGA.bat" "arquivo\bats_antigos\" >nul
if exist "13C_TESTE_ANIM_VETORES_ANTIGOS.bat" move /y "13C_TESTE_ANIM_VETORES_ANTIGOS.bat" "arquivo\bats_antigos\" >nul
if exist "14_CAPTURA_VU1_GPU.bat" move /y "14_CAPTURA_VU1_GPU.bat" "arquivo\bats_antigos\" >nul
if exist "15_CAPTURA_AUDIO.bat" move /y "15_CAPTURA_AUDIO.bat" "arquivo\bats_antigos\" >nul
if exist "16_RODAR_GRAFICOS_MELHORADOS.bat" move /y "16_RODAR_GRAFICOS_MELHORADOS.bat" "arquivo\bats_antigos\" >nul
if exist "17_RODAR_WIDESCREEN.bat" move /y "17_RODAR_WIDESCREEN.bat" "arquivo\bats_antigos\" >nul
if exist "18_PERFIL_DESEMPENHO.bat" move /y "18_PERFIL_DESEMPENHO.bat" "arquivo\bats_antigos\" >nul
if exist "19_TESTE_FILTRO_HD.bat" move /y "19_TESTE_FILTRO_HD.bat" "arquivo\bats_antigos\" >nul
if exist "20_TESTE_CAPACIDADE_60FPS.bat" move /y "20_TESTE_CAPACIDADE_60FPS.bat" "arquivo\bats_antigos\" >nul
if exist "21_CHECAGEM_VU1.bat" move /y "21_CHECAGEM_VU1.bat" "arquivo\bats_antigos\" >nul
if exist "22_TESTE_60FPS_SEM_OTIMIZACOES.bat" move /y "22_TESTE_60FPS_SEM_OTIMIZACOES.bat" "arquivo\bats_antigos\" >nul
move /y "*.log" "arquivo\logs_antigos\" >nul 2>&1
for %%f in (hack_src.tgz pcsx2.tgz real_spu2.tgz screenshot000.png) do if exist "%%f" move /y "%%f" "arquivo\extras\" >nul
if exist "captures" if not exist "arquivo\captures_antigas" move "captures" "arquivo\captures_antigas" >nul
if not exist "captures" mkdir "captures"
if exist "build" if not exist "arquivo\build_cpu_antigo" move "build" "arquivo\build_cpu_antigo" >nul
if exist "build-clang" if not exist "arquivo\build_clang_antigo" move "build-clang" "arquivo\build_clang_antigo" >nul
echo.
echo Pronto. Use 1_COMPILAR.bat e 2_JOGAR.bat; os testes ficam na pasta "testes" e os logs em "logs".
echo O que era antigo esta em "arquivo" (pode apagar essa pasta quando quiser).
pause
(goto) 2>nul & del "%~f0"
