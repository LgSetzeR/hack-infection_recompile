# .hack//INFECTION Recompile

Port nativo para Windows de **.hack//INFECTION (SLUS-20267, NTSC-U)**, feito por recompilação estática: o código do jogo
é traduzido para C++ e compilado para PC, sem emulador. Parte do fork de TheRealAfsan (devilkings-fork) do
[ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp). Licença GPL-3.0. O texto geral do recompilador está em
[README_PS2RECOMP.md](README_PS2RECOMP.md).

> Este repositório **não contém** arquivos do jogo, código gerado a partir deles, nem o roteiro em inglês. É preciso ter o
> seu próprio disco (ou a imagem ISO dele).
> As fotos e os vídeos da comparação são capturas de tela, só para mostrar o resultado.

## Original e remaster
O mesmo lugar do jogo, no perfil Original (à esquerda) e no remaster (à direita):

![A ponte de Mac Anu](docs/comparativo/macanu.jpg)
![Campo aberto](docs/comparativo/campo.jpg)
![Encontro com Orca](docs/comparativo/orca.jpg)

As 13 comparações com controle deslizante, os vídeos em 1080p a 60 quadros e a lista completa do que mudou estão no ramo
[gh-pages](https://github.com/LgSetzeR/hack-infection_recompile/tree/gh-pages) (abra o `index.html`).

## O que tem
- 60 quadros por segundo com a velocidade original (a lógica do jogo continua em 30 e o movimento é completado), ou os 30
  originais.
- Desenho por Vulkan (paraLLEl-GS), com resolução interna de até 4x, filtro anisotrópico e tela 16:9 real, com os menus
  no lugar certo.
- **Qualidade adaptável em 4x:** numa cena pesada demais para a placa (um portal se abrindo), as bordas ficam menos
  suavizadas por um instante, e a imagem volta ao normal sozinha.
- Legendas e menus em português do Brasil, com letras em alta definição.
- Texturas em alta definição, de uma pasta à parte (não incluída).
- Efeitos opcionais: sombras de contato, brilho, raios de sol, profundidade de campo e correção de cor.
- Launcher com perfis prontos (Original, Fiel+, Remaster e Ultra), instalação a partir da ISO e preparo dos shaders antes
  de jogar.
- Menu dentro do jogo (F1) com as mesmas opções do launcher.
- Saves gravados de forma segura (o arquivo antigo só sai quando o novo está completo), com cópias de segurança: as mais
  recentes e a última de cada dia, por 14 dias.
- Avisos claros quando o jogo fecha por erro ou quando a placa de vídeo não tem Vulkan. Nesse caso ele continua, desenhando
  pelo processador, mais devagar.

## Requisitos
- Windows 10 ou 11 de 64 bits, e uma placa de vídeo com Vulkan e driver atualizado.
- A ISO de .hack//INFECTION americana (SLUS-20267).
- Testado em uma RTX 3060 Ti com Ryzen 7 5800XT. Outras placas ainda não foram testadas.

## Jogar
Abra o `dothack_launcher.exe`, escolha a ISO para instalar, escolha um perfil e aperte LOG IN. Uma instalação nova começa
no perfil Fiel+. Se a instalação for interrompida, o launcher avisa e pede para instalar de novo.

| Tecla | No jogo |
| --- | --- |
| Setas ou W A S D | andar e mover o cursor |
| I J K L ou mouse | câmera |
| X ou Espaço, C ou Esc, Z, V | X, círculo, quadrado, triângulo |
| Q e E / Shift esquerdo e direito | L1 e R1 / L2 e R2 |
| Enter / Tab | Start / Select |
| F1 | menu de opções |
| F11 ou Alt+Enter | tela cheia |

As teclas podem ser trocadas no launcher, em CONTROLES. Controles de PC funcionam direto.

O registro da última partida fica em `logs/ultimo_jogo.log`, ao lado do launcher; os oito anteriores ficam na mesma pasta.

## Compilar
Pastas esperadas:

```
port/src                      este repositório, mais o código gerado (ps2xRuntime/src/runner)
port/iso                      arquivos do disco
port/third_party/pcsx2        fonte do PCSX2 v2.8.0 (pastas pcsx2 e common)
port/third_party/parallel-gs  paraLLEl-GS, no commit cc6184af7e0c03da603045ca371ffa5dae9b0655
port/third_party/webview2     SDK do WebView2 (1.0.2903.40)
```

Ferramentas: Git, CMake, Ninja, Visual Studio 2022 Build Tools (C++) e LLVM/Clang. Num prompt do Visual Studio de 64 bits:

```
cmake -S port/src -B port/build-gpu -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF ^
  -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl ^
  -DPS2X_ENABLE_RUNTIME_LOGS=OFF -DPS2X_ENABLE_AGRESSIVE_LOGS=OFF ^
  -DPS2X_PCSX2_SRC_DIR=port/third_party/pcsx2/pcsx2 -DPS2X_PGS_DIR=port/third_party/parallel-gs
cmake --build port/build-gpu --target ps2EntryRunner dothack_launcher
```

Use caminhos completos nos dois últimos `-D`. As mudanças feitas no paraLLEl-GS estão em
`ps2xRuntime/patches/parallel-gs-texture-upscale.patch` e são aplicadas na configuração, que para com um aviso se a versão
for outra.

### Gerar o código do jogo
1. Extraia `SLUS_202.67` e `DATA/*.PRG` do seu disco.
2. `python tools/dothack/mkovl.py SLUS_202.67 main.elf` e, para cada overlay (GCMN, DEMO, DESKTOP, TOPPAGE),
   `python tools/dothack/mkovl.py SLUS_202.67 ovl_<nome>.elf <nome>.prg <NOME>.PRG`.
3. `PS2X_NO_FALLBACK_SCAN=1 ps2_recomp tools/dothack/SLUS_202.67.toml` (principal), e o mesmo com `input` e `output`
   trocados para cada overlay.
4. `python tools/dothack/ovlpost.py out/<nome> <nome> 0x400800 <fim> ps2xRuntime/src/runner/modules/<nome>`.
5. O código principal vai em `ps2xRuntime/src/runner/`, e os headers em `ps2xRuntime/include/`.

### Textos e texturas
- `tools/dothack/text_extract.py` tira os textos do seu disco e `text_build.py` monta `legendas/pt-BR.tsv`, que guarda só
  códigos de identificação e o texto em português.
- `tools/dothack/ccs_textures.py`, `hd_upscale.py`, `hd_hud_atlas.py` e `hd_font_sheet.py` preparam as texturas em alta
  definição. As imagens derivam do jogo e não fazem parte do repositório.

## Limitações conhecidas
- As falas da epígrafe da abertura são imagens do jogo e continuam em inglês.
- Nomes de itens, técnicas e personagens ficam como no original.
- O port foi feito e testado apenas com a versão americana.

Variáveis de diagnóstico: `ps2xRuntime/DIAGNOSTICS.md`. O porquê de cada correção está nas mensagens de commit.
