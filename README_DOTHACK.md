# .hack//Infection_Recompile

Recompilação estática de **.hack//INFECTION (SLUS-20267, NTSC-U)** para PC, sobre o fork do PS2Recomp de
TheRealAfsan (devilkings-fork, GPL-3.0), que por sua vez deriva de ran-j/PS2Recomp.

> Uso pessoal. Este repositório **não contém** arquivos do jogo nem código gerado a partir deles. Você precisa do seu
> próprio disco/ISO.

## Estado
- Boot, som pelo IOP real, overlays MWo3 (GCMN/DEMO/DESKTOP/TOPPAGE), logos e abertura em vídeo (PSS).
- Menu de título desenhado e controlável (New Game / Data Load / Option); New Game entra no jogo e desenha a cena 3D.
- Em andamento: jogabilidade além da abertura, desempenho.

## Windows
`tools/dothack/windows/` tem os scripts usados no PC: `1_INSTALAR_E_COMPILAR.bat` (instala Git/CMake/Ninja/VS Build
Tools/LLVM e baixa o SDK do WebView2 na primeira vez, depois compila `ps2EntryRunner`) e `2_RODAR_DOTHACK.bat`.
Estrutura esperada: `port\src` (este repositório + código gerado), `port\third_party\pcsx2` (fonte do PCSX2 v2.8.0:
`pcsx2`, `common`), `port\iso` (arquivos do disco).

## Como gerar o código
1. Extraia `SLUS_202.67` e `DATA/*.PRG` do seu disco.
2. `python3 tools/dothack/mkovl.py SLUS_202.67 main.elf` e, para cada overlay,
   `python3 tools/dothack/mkovl.py SLUS_202.67 ovl_<nome>.elf <nome>.prg <NOME>.PRG`.
3. `PS2X_NO_FALLBACK_SCAN=1 ps2_recomp tools/dothack/SLUS_202.67.toml` (main) e o mesmo com `input`/`output`
   trocados para cada overlay.
4. `python3 tools/dothack/ovlpost.py out/<nome> <nome> 0x400800 <fim> ps2xRuntime/src/runner/modules/<nome>`.
5. Código principal em `ps2xRuntime/src/runner/`, headers em `ps2xRuntime/include/`; compile `ps2EntryRunner`.

Detalhes técnicos de cada correção estão nas mensagens de commit.
