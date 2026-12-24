# Project Vestroia

**Recompilação estática de _Bakugan: Battle Brawlers_ (Xbox 360) para PC (Windows).**
*A static recompilation of Bakugan: Battle Brawlers (Xbox 360) to native Windows — English below.*

<a href="https://recomplauncher.com"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>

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

## Jogar pelo RecompLauncher
No [RecompLauncher](https://recomplauncher.com), instale o Project Vestroia e escolha a sua cópia (a ISO ou a pasta com o
`default.xex`). Ele compila o jogo no seu PC sem abrir janela (marque a opção das ferramentas de compilação; a primeira vez
leva de 15 a 40 minutos) e o Play abre o jogo direto. Ele também traz cada versão nova (o `recomplauncher.json` deste
repositório diz como; as versões ficam nas releases `vX.Y.Z`).

## Jogar (pelo launcher)
1. Baixe o `ProjectVestroia.exe` da release
   [launcher-latest](https://github.com/Higor046/project-vestroia/releases/tag/launcher-latest) e coloque numa
   pasta fixa (ex.: `C:\Jogos\ProjectVestroia`) — não abra direto do navegador.
2. **Instalar jogo** → escolha o disco e a sua ISO (tudo fica numa pasta só, no disco escolhido).
3. **Recompilar o jogo** → o launcher baixa este código-fonte (`source\`), instala as ferramentas de
   compilação na primeira vez (winget: VS Build Tools C++, LLVM, CMake, Ninja, Python, Git; ~8 GB) e gera o
   `Bakugan.exe` a partir da **sua** pasta `game\` (15–40 min na primeira vez).
4. **Jogar.** O launcher se atualiza sozinho e recompila o jogo quando chega versão nova. As conquistas do
   jogo aparecem na tela, no menu de pausa (Esc) e no launcher, em seis idiomas.
5. **Nuvem** (opcional, grátis) → entre com a sua conta Google para guardar saves e conquistas no **seu** Google
   Drive. O launcher busca o save mais novo antes de abrir o jogo e envia quando você fecha. Ele só vê os arquivos
   que ele mesmo criou no Drive.
6. **Português** → o jogo tem menus, textos e falas escritas em português do Brasil, no lugar do sueco na tela de
   idioma. As vozes continuam em inglês, e os seus arquivos do jogo não são alterados.
7. **Teclado e mouse** → o jogo inteiro funciona com eles, sozinhos ou com um controle: apontar e clicar nos menus, mirar
   com o mouse, guiar com WASD. Teclas, sensibilidade e teclado ou mouse em cada minigame ficam em Opções e no menu Esc.

## Compilar à mão
```
git clone --recursive <url do repositório> ProjectVestroia
cd ProjectVestroia
powershell -ExecutionPolicy Bypass -File tools\scripts\setup.ps1 -GameDir <pasta com default.xex> [-InstallPrereqs]
```
O `setup.ps1` aplica `patches\*.patch`, baixa o FFmpeg, compila os recompiladores, gera `ppc\` e
`shaders_pc\` a partir do seu `default.xex` e compila o `build\Bakugan.exe`. Detalhes: `docs/PIPELINE.md`.

## Estrutura
| Pasta | Conteúdo |
|---|---|
| `app/` | executável: inicialização, primeira execução (extração da ISO), relatório de crash |
| `runtime/` | kernel/XAM, memória do guest, áudio, renderizador D3D12 nativo |
| `config/` | configuração do XenonRecomp (endereços, switch tables) e tradução (`lang/`) — sem código do jogo |
| `patches/` | modificações locais do XenonRecomp e XenosRecomp |
| `tools/scripts/` | análise, testes automatizados, empacotamento, `check_repo.ps1` |
| `docs/` | pipeline e notas técnicas; `docs/player/` = textos para os jogadores |

Nunca versionar: `game/`, `ppc/`, `shaders_pc/`, `config/image.bin`, saves, builds. O
`tools/scripts/check_repo.ps1` verifica isso antes de cada push.

## Créditos
XenonRecomp / XenosRecomp (hedge-dev, MIT) · Xenia (BSD 3-Clause; referência e parte da lógica de
layout de texturas) · FFmpeg (LGPL v3) · DirectX Shader Compiler (Microsoft) · xxHash, {fmt} ·
Dear ImGui (MIT) · miniz (MIT) · SDL3 (zlib; controles Xbox, DualShock 4 e DualSense nativos) ·
AMD FidelityFX Super Resolution 1 (MIT; escala da imagem para a resolução da tela) · SMAA (MIT, Jorge Jimenez
et al.; anti-aliasing da cena 3D).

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
- Play: get `ProjectVestroia.exe` from the
  [launcher-latest](https://github.com/Higor046/project-vestroia/releases/tag/launcher-latest) release, put it in
  a permanent folder, **Install game** (pick the disk and your ISO), then **Build the game**: the launcher clones this source,
  installs the build tools once (winget) and compiles `Bakugan.exe` from your own game files.
- Or play from [RecompLauncher](https://recomplauncher.com): pick your copy (the disc image or the folder with
  `default.xex`), it builds the game with no window and Play starts it (`recomplauncher.json`, releases `vX.Y.Z`).
- Cloud (optional, free): sign in with Google in the launcher to keep saves and achievements in **your own** Google Drive.
- Build by hand: Windows 10 1803+, VS 2022+ MSVC x64, LLVM `clang-cl`, CMake, Ninja, Python 3.12, Git;
  `tools\scripts\setup.ps1 -GameDir <folder with default.xex> [-InstallPrereqs]` (see `docs/PIPELINE.md`).
- Status: playable and stable in menus, Battle Arena and early story mode; under testing.

License: the project's own code is [MIT](LICENSE). It does **not** cover the game, its files or anything
generated from them, nor the third-party libraries (each has its own license).

*Bakugan* is a trademark of its respective owners. Fan project, not affiliated with Activision, Spin Master
or Sega Toys.
