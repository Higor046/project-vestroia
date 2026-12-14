# Project Vestroia

**Recompilação estática de _Bakugan: Battle Brawlers_ (Xbox 360) para PC (Windows).**
*A static recompilation of Bakugan: Battle Brawlers (Xbox 360) to native Windows — English below.*

> ⚠️ Este repositório **não contém nenhum arquivo do jogo**, nem código ou shaders gerados a partir dele.
> Para usar, você precisa da **sua própria cópia** do jogo (ISO da versão americana). Tudo o que deriva
> do jogo é gerado localmente a partir da sua ISO.

## Como funciona
- O executável do Xbox 360 (`default.xex`) é traduzido de PowerPC para C++ pelo
  [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) (com patches em `patches/`) e compilado nativo.
- `runtime/` reimplementa o que o jogo pedia ao console: kernel e XAM (threads, arquivos, saves, controle),
  áudio XMA (via FFmpeg) e um **renderizador D3D12 nativo** que executa os comandos da GPU Xenos.
- Os shaders do jogo são traduzidos pelo [XenosRecomp](https://github.com/hedge-dev/XenosRecomp).

## Estado
Jogável e estável nos menus, Battle Arena e no início do modo história. Em teste. Ver `docs/PIPELINE.md`.

## Requisitos para compilar
- Windows 10 1803+ / 11 (64 bits), GPU com DirectX 12
- Visual Studio 2022+ (ou Build Tools) com MSVC x64, LLVM/Clang (`clang-cl`), CMake, Ninja, Python 3.12, Git
- Sua ISO de *Bakugan: Battle Brawlers* (Xbox 360, USA)

## Compilar
```
git clone --recursive <url do repositório> ProjectVestroia
cd ProjectVestroia
```
Depois siga `docs/PIPELINE.md` ("Passos"): extrair a ISO para `game\`, aplicar `patches\*.patch` em
`tools\XenonRecomp` / `tools\XenosRecomp`, recompilar (`ppc\`), traduzir os shaders (`shaders_pc\`) e
`build.cmd`. Um script de um comando só (`setup.ps1 -Iso <arquivo>`) está planejado.

## Estrutura
| Pasta | Conteúdo |
|---|---|
| `app/` | executável: inicialização, primeira execução (extração da ISO), relatório de crash |
| `runtime/` | kernel/XAM, memória do guest, áudio, renderizador D3D12 nativo |
| `config/` | configuração do XenonRecomp (endereços, switch tables) — sem código do jogo |
| `patches/` | modificações locais do XenonRecomp e XenosRecomp |
| `tools/scripts/` | análise, testes automatizados, empacotamento, `check_repo.ps1` |
| `docs/` | pipeline e notas técnicas; `docs/player/` = textos para os jogadores |

Nunca versionar: `game/`, `ppc/`, `shaders_pc/`, `config/image.bin`, saves, builds. O
`tools/scripts/check_repo.ps1` verifica isso antes de cada push.

## Créditos
XenonRecomp / XenosRecomp (hedge-dev, MIT) · Xenia (BSD 3-Clause; referência e parte da lógica de
layout de texturas) · FFmpeg (LGPL v3) · DirectX Shader Compiler (Microsoft) · xxHash, {fmt} ·
Dear ImGui (MIT) · miniz (MIT) · SDL3 (zlib; controles Xbox, DualShock 4 e DualSense nativos).

## Licença
O código deste projeto está sob a [licença MIT](LICENSE). Ela **não** cobre o jogo, seus arquivos nem nada
gerado a partir deles, nem as bibliotecas de terceiros (cada uma tem a sua licença, listada acima).

*Bakugan* é marca registrada de seus respectivos donos. Projeto de fãs, sem afiliação com Activision,
Spin Master ou Sega Toys.

---

## English
Project Vestroia is a static recompilation of *Bakugan: Battle Brawlers* (Xbox 360, USA) to native
Windows. **No game files, and nothing generated from them, are in this repository** — you need your own
copy of the game; recompiled code and shaders are generated locally from your ISO.

- PowerPC → C++ with [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) (+ `patches/`), shaders with
  [XenosRecomp](https://github.com/hedge-dev/XenosRecomp); `runtime/` provides the kernel/XAM, XMA audio
  (FFmpeg) and a native D3D12 renderer for the Xenos command stream.
- Build: Windows 10 1803+, VS 2022+ MSVC x64, LLVM `clang-cl`, CMake, Ninja, Python 3.12; then follow
  `docs/PIPELINE.md`. A one-command `setup.ps1 -Iso <file>` is planned.
- Status: playable and stable in menus, Battle Arena and early story mode; under testing.

License: the project's own code is [MIT](LICENSE). It does **not** cover the game, its files or anything
generated from them, nor the third-party libraries (each has its own license).

*Bakugan* is a trademark of its respective owners. Fan project, not affiliated with Activision, Spin Master
or Sega Toys.
