# Pipeline de recompilação — Bakugan: Battle Brawlers (X360)

Como regenerar o código C++ em `ppc/` a partir do jogo. Os arquivos do jogo (`game/`) e o
código gerado (`ppc/`) **não** devem ser versionados nem distribuídos.

## Pré-requisitos
- Git, LLVM/Clang (`C:\Program Files\LLVM`), CMake, Ninja, Python 3.12 (winget)
- Visual Studio 18 com MSVC (para headers/libs do Windows)
- venv com capstone: `tools\venv` (`python -m venv tools\venv; tools\venv\Scripts\pip install capstone`)

## Passos
**Tudo num comando:** `tools\scripts\setup.ps1 [-GameDir <pasta com default.xex>] [-Deploy <pasta>] [-InstallPrereqs] [-Force]`
(ferramentas via winget, submódulos + `patches\*.patch`, FFmpeg n8.1 do BtbN, XenonRecomp/XenosRecomp/xexdump,
`ppc\`, `shaders_pc\`, `build.cmd Bakugan`; `ppc\` e `shaders_pc\` têm `.vestroia_stamp` e só são refeitos
quando toml/switch tables/patch/xex ou o commit do recompilador mudam; ver "Atualização incremental do jogo"). O launcher usa isso no botão "Recompilar o jogo" (`launcher/rebuild.cpp`:
clona o repositório em `<launcher>\source`, `-GameDir <launcher>\game -Deploy <launcher>`). `build.cmd`/`configure.cmd`
acham o Visual Studio pelo `vswhere` (`tools\scripts\vsenv.cmd`). Passos à mão, para referência:

1. **Extrair a ISO** → `game\`
   `tools\extract-xiso\artifacts\extract-xiso.exe -x "<iso>" -d E:\BAKUGAN` e renomear a pasta para `game`.
2. **Imagem descriptografada** (usada pelos scripts):
   `tools\xexdump\build\xexdump.exe game\default.xex config\image.bin`
3. **Switch tables** — o XenonAnalyse original não encontra nenhuma (o compilador deste jogo
   intercala instruções / insere nops); usar o analisador próprio que emula a sequência:
   `tools\venv\Scripts\python.exe -I tools\scripts\switch_tables.py config\image.bin config\switch_tables.toml <secao base tamanho>...`
   (seções de código: ver saída do xexdump; `.text` = 82120000 7CD314 + as `.embsec_*`)
4. **Helpers do compilador / setjmp** (já preenchidos em `config\bakugan.toml`):
   `find_helpers.py`, `find_setjmp.py`
5. **Funções fora do .pdata com switch** → bloco `functions = [...]` do toml:
   `fix_switch_functions.py config\image.bin config\switch_tables.toml`
6. **Recompilar**: `tools\XenonRecomp\build\XenonRecomp\XenonRecomp.exe config\bakugan.toml tools\XenonRecomp\XenonUtils\ppc_context.h`
   Esperado no log: nenhuma "Unrecognized instruction", nenhum "Switch case ... outside function".
7. **Compilar**: `build.cmd BakuganPPC`

## Patches locais no XenonRecomp (branch `bakugan` em tools\XenonRecomp)
- +54 instruções que o upstream não implementa (SIMD 16-bit `vslh/vsrah/vsubshs/...`,
  loads/stores com update `lhzu/stfsu/lbzux/...`, `bdzf/bdnzt/cror/crorc`, `eqv/addc/addme/subfze`,
  packs `vpkswss/vpkshss/vpkswus128/vpkuhus128`, `vcfpuxws128`, `vsel128`, `lvehx`, `dcbst`).
- `vpkd3d128`: tipo FLOAT16_2 e pack=3 no FLOAT16_4.
- `vcmpgtuh.` passa a atualizar CR6; `bdnzf` usa o bit de CR correto (não assume `eq`).
- `divw/divwu/divd/divdu`: divisão por zero (e INT_MIN/-1) retorna 0 em vez de gerar exceção no x86.
- **Funclets SEH** (`__finally`/filtros `__except` do MSVC): leem o `r12` (frame do pai) e os
  não-voláteis do pai sem salvá-los. Com `non_volatile_as_local`/`non_argument_as_local` esses
  registradores são locais C++ e não atravessam a chamada. `DetectFunclets()` marca funções cujo
  prólogo lê `r12` antes de escrevê-lo; o chamador copia `r12`/`r14-r31` para o `ctx` e o funclet os
  recarrega. `ppc_context.h` (XenonUtils) passou a declarar sempre `r12` e `r14-r31`.
  Sintoma que levou à correção: `__finally` que libera uma critical section não a liberava → deadlock.

## Runtime (Marco 2) — `runtime/`, `app/`
Executável: `build.cmd Bakugan` → `build\Bakugan.exe` (rodar a partir de `E:\BAKUGAN`; log em `bakugan.log`).
Opções: `--trace` (log detalhado de imports/PM4), `--dump-after N` (pilhas de todas as threads após N s),
`--game <dir>`, `--user <dir>` (saves/cache; padrão `userdata\`), `--console` (abre um console com a saída).
Desde 2026-11-13 o exe é de subsistema **GUI** (sem janela de console no duplo clique; aberto de um terminal,
a saída vai para ele) e cada execução grava `logs\bakugan_<data>_<hora>.log` (30 mais recentes;
`bakugan.log` = hard link para o atual).

- `memory.cpp`: 4 GB do guest em endereço fixo (host 0x100000000). Abaixo de 0xA0000000 memória comum;
  a memória física (512 MB) é UMA seção mapeada 3x (0xA0000000/0xC0000000/0xE0000000) via placeholders.
  **Nunca entregamos endereços 0xE0000000**: no hardware essa janela tem deslocamento físico +0x1000 que o
  D3D do jogo aplica; acesso direto do código recompilado não permite reproduzi-lo.
- `loader.cpp`: carrega o XEX (XenonUtils), tabela de funções, 15 variáveis do kernel, LDR entry, TLS.
- `kernel/`: objetos despacháveis com estado no `DISPATCHER_HEADER` do guest (eventos, semáforos, mutantes,
  threads), handles, threads (KPCR/KTHREAD/pilha no guest), arquivos (`game:`/`d:`/`\Device\Cdrom0` →
  `game\`, demais → `userdata\`), memória, XAM (XInput do PC, saves, UIs), áudio (callback 256 amostras).
- `kernel/video.cpp`: processador de comandos PM4 "headless" (sem desenho): consome o ring buffer,
  segue indirect buffers, executa escritas de fence/scratch, interrupções e vblank 60 Hz.
- `kernel/stubs.gen.cpp`: GERADO a cada build (`gen_stubs.py`) para imports ainda não implementados —
  registram `STUB nome(...)` no log uma vez e retornam 0.

## Estado (Marco 2 concluído)
Boot completo sem crash até a **tela de título** (~90 s): D3D inicializa, carregamento via APCs, motor
XAudio2 na cadência do hardware (187,5 quadros/s), todos os vídeos de abertura (client, NOW, PA, Nelvana,
opening) e carregamento da música de título (`media\sound\b_title.past`). Sem imagem (Marco 3).

Correções de comportamento de GPU/kernel que destravaram a abertura:
- Escritas de registrador via PM4 são espelhadas na janela MMIO (o D3D lê os scratch registers).
- O handler de interrupção roda com o número de CPU do pacote `INTERRUPT` no KPCR.
- `D1MODE_VBLANK_VLINE_STATUS` (reg 0x1951) = 1 a cada vblank (senão o D3D ignora o vblank).
- Dispatcher com filas FIFO e entrega do sinal na hora (semântica do kernel real).
- `runtime/hooks/movie_player.cpp`: o callback de liberação de textura dos vídeos (`sub_82497C18`) é
  executado na hora do `InsertCallback`, porque no modo de tiling do D3D ele só seria enviado à GPU no
  fim do frame, que o player nunca alcança enquanto espera textura livre. **Rever no Marco 3.**

Ferramentas de diagnóstico: `--dump-after N` (pilhas + objetos esperados por thread),
`BAKUGAN_TRACE_SYNC_AFTER=<s>` (todo set/wait com chamador), `BAKUGAN_WATCH_CS=<addr>` (enter/leave de
uma critical section), avisos automáticos de critical section presa >2 s.

## Marco 3 (GPU) — GPU do Xenia integrada, jogo renderiza (tela "Language Settings" OK)
**Estado atual (integração Xenia):**
- `xenia_gpu/` compila base + memory + mmio_handler + ui + ui/d3d12 + gpu + gpu/d3d12 do Xenia
  (tools/xenia-canary, + submódulos FidelityFX-FSR/CAS). Patches locais no Xenia:
  `base/mapped_memory_win.cc` (constexpr HANDLE), `base/filesystem_win.cc` (GetModuleFileNameW em vez
  de `_get_wpgmptr`, que dá fail-fast sem `wmain`).
- Shims em `runtime/xenia_shims` (kernel_state/xthread/user_module/processor/emulator/apu/hid/version.h).
- Cola em `runtime/xenia_glue` (lib BakuganXeGlue): `memory_xe.cpp` (memória do runtime = `xe::Memory`;
  GuestHeap → heaps do Xenia; só páginas alocadas ficam commitadas), `graphics_system_xe.cc`
  (substitui graphics_system.cc: sem trap de MMIO, vblank e interrupções pelo runtime),
  `gpu_xe.cpp` (thread de UI com `Win32WindowedAppContext` — precisa de `Initialize()` —, janela,
  D3D12GraphicsSystem, XHostThread = RunHostGuestThread), `console_xe.cpp`.
- `kernel/video.cpp`: thread faz polling do CP_RB_WPTR (janela MMIO é memória comum) e chama
  `CommandProcessor::UpdateWritePointer`; antes de cada interrupção os registradores alterados pela
  GPU são espelhados na janela MMIO; `VdSwap` escreve o pacote do Xenia (fetch constant com endereço
  físico + PM4_XE_SWAP).
- Log da GPU: `build\bakugan_gpu.log`. `main.cpp` agora loga pilha em abort/terminate; depurador:
  `cdbX64` (WinDbg via winget).
- **Vídeo de abertura corrompido (verde/magenta) — causa:** `non_volatile_as_local = true` no
  bakugan.toml. O IDCT do decodificador CRI (`sub_825C0F50`, assembly VMX escrito à mão) usa as
  máscaras de `vperm` da transposição em `v69`/`v72`, carregadas pelo chamador e mantidas em
  registradores VMX128 não voláteis; como variáveis locais elas valiam 0 e cada linha do bloco 8×8
  virava um valor só. Diagnóstico: dump do plano Y da textura (`hooks/movie_debug.cpp`,
  BAKUGAN_MOVIE_DEBUG=1; `tools/scripts/raw_to_png.py`) e contagem de chamadas das funções VMX
  (`hooks/vmx_profile.cpp`, BAKUGAN_VMX_PROFILE=1). Correção: `non_volatile_as_local = false`.
- **Tela de idioma/textos deslocados e piscadas brancas — causa:** com `non_volatile_as_local=false`
  os helpers `__savevmx_*`/`__restvmx_*` passam a ser chamados, mas recebem o ponteiro da área de
  salvamento em `r12`, que `non_argument_as_local=true` tornava local (= 0): todas as funções salvavam
  /restauravam vetores no mesmo endereço fixo (~0xFFFFFC00, memória física). Correção:
  `non_argument_as_local = false`. Regra: com código VMX escrito à mão, manter ambas desligadas.
- **Tela de título presa no "carregando" — causa:** corrida de *lost wakeup* no leitor assíncrono do
  jogo (`sub_82134720`, objeto em `*(0x829E795C)`): quem enfileira grava `[77]=1` e só dá `SetEvent`
  se `[79]==0`; o worker confere `[77]`, depois faz `[79]=0; ResetEvent; Wait(INFINITE)`. A
  SoundThread (laço com `Sleep(0)`) repostava o pedido do 2º bloco da música do título exatamente
  nessa janela → worker dormia para sempre e a música/título nunca terminavam de carregar.
  Correção: `hooks/io_worker.cpp` troca o INFINITE dessa espera por 2 ms. (Tentativa descartada:
  `Sleep(0)` = 1 ms encurtava os vídeos.) Diagnóstico: `hooks/sound_debug.cpp`
  (BAKUGAN_SOUND_DEBUG=1: estados 0..10 do stream; 6=tocando, 7=leitura pedida, 8=bloco pronto).
- `XamUserGetSigninInfo`, `XamUserReadProfileSettings`, `XamUserWriteProfileSettings` implementadas
  (configurações do título persistidas em `userdata/profile_settings.bin`); antes eram stubs e o
  menu principal caía num ponteiro nulo.
- Teste sem controle: `BAKUGAN_INPUT_SCRIPT="29:1000,29.3:0,118:0010,..."` (segundos:botões hex;
  A=1000, START=0010) simula um controle no usuário 0 quando não há controle real.
- Contagem de draws/resolves por quadro no log da GPU (patch local em
  `xenia/gpu/d3d12/d3d12_command_processor.cc`, linha "Bakugan GPU stats").
- Estado: abertura, idioma, logos, direitos, vídeos, título, menu e batalha 3D renderizam.
- **Chuvisco no cenário/cartas — causa real:** o jogo faz *alpha test* com comparações exatas; no
  PC (NVIDIA) o alfa sai um fio diferente e os pixels passam/falham ao acaso. O próprio Xenia tem o
  mesmo defeito (confirmado pelo usuário; xenia-canary/game-compatibility#320 indica a correção).
  Correção: `use_fuzzy_alpha_epsilon = true` (padrão no runtime; `BAKUGAN_EXACT_ALPHA=1` desliga),
  em `xenia_glue/gpu_xe.cpp`. Lixo colorido nas texturas ao carregar a primeira batalha: ligado
  `readback_resolve = "fast"` (padrão compilado era "none"; `BAKUGAN_READBACK=fast|full|none`) —
  não resolveu: o defeito real são **quadros de transição** (entrada da batalha e antes do
  "P1'S TURN", 1–2 s cada) que mostram a cena anterior embaralhada em faixas — o jogo exibe uma
  "foto" da tela (resolve → textura) com arranjo de pixels errado. `full` não muda (e é lento).
  Pendente investigar (formato/tiling do resolve vs. fetch dessa textura).
  Salvamento: corrigidos argumentos de `XamContentSetThumbnail` (overlapped = r7),
  `XamContentCreateEx` (overlapped = 1º slot da pilha) e `XamShowMessageBoxUI` (result = r10);
  antes o jogo dizia "não será possível salvar". Também usamos ROV (`render_target_path_d3d12 = "rov"`, como o Xenia
  Manager do usuário). Definido em `xenia_glue/gpu_xe.cpp`; `BAKUGAN_RT_PATH=rtv|rov` troca. Como isso foi
  isolado: as texturas na memória estavam corretas (`BAKUGAN_DUMP_PHYS_AT=<s>` despeja a memória
  física em userdata/phys.bin; `tools/scripts/xenos_texture.py` decodifica tiling Xenos + DXT1/5;
  o log da GPU lista cada textura criada, linha "Bakugan texture"); forçar só o mip 0
  (`BAKUGAN_FORCE_BASE_MIP=1`) não mudava nada.
- Leituras de arquivo para memória física agora vão pela visão física sem proteção e avisam a GPU
  (`HostWritePointer`/`HostWriteDone`, como `XFile::ReadInternal` do Xenia).
- Tentativa descartada: `ctr/xer/cr_as_local = false` deixou o jogo travado (1 quadro em 200 s).
- Pendências: avisos `BaseHeap::Release failed because address is not a region start` (frees parciais
  em mm.cpp); ~22 s de abertura antes do 1º VdSwap (vídeo) a verificar visualmente; input.

### Histórico
**Decisão de arquitetura:** emular a GPU Xenos no nível dos pacotes PM4 (como o Xenia), não
interceptar o D3D estático do jogo. Motivo: o processador de comandos já vê todo o tráfego, e a carga
medida é pequena (4–26 draws/frame, 14 shaders únicos até a tela de título).
Feito:
- `runtime/gpu/presenter.cpp`: janela Win32 + D3D12 (swapchain flip, 3 buffers); apresenta a cada
  `XE_SWAP` (por enquanto uma cor pulsante de placeholder).
- Captura de shaders: `IM_LOAD`/`IM_LOAD_IMMEDIATE` → `userdata\shaders\{vs,ps}_<hash>.bin`
  (microcódigo big-endian). Estatísticas de draws a cada 300 frames no log.
Tradução de shaders (`tools/XenosRecomp`, patches locais):
- Os shaders do jogo estão em contêineres D3D (assinatura `0x102A11xx`) sem compressão: `media\shaders\*.par`
  (~1.860) e 68 no `.rdata` do executável. `build\shader_input` = image.bin + .par.
- Patches: tradução protegida (shader que falha é registrado e pulado em vez de derrubar a ferramenta;
  `XENOS_DUMP_HLSL=<dir>` salva o HLSL); interpoladores **Fog0** e **Depth0** adicionados.
- Mais patches: texturas 1D (via descritor 2D, `SampleLevel`), interpolador Position0, 64 GPRs,
  amostragem LOD 0 em vertex shaders (`XENOS_VERTEX_SHADER` + macro `XE_SAMPLE`), entradas de vértice
  usadas mas não declaradas são adicionadas à assinatura, índice de array de constantes limitado ao
  tamanho real (DXC rejeitava acesso fora do array). HLSL de falhas vai para `<dump>/failed`.
- Correções de crash (bugs do XenosRecomp que liam `map::end()` com o `assert` desligado — crashes
  aleatórios só na execução paralela): export para o registrador 63 (point size/edge flag/kill vertex)
  vai para o local `oPointSize`; export para interpolador não declarado vai para `oUnused`; `vfetch` em
  endereço sem elemento de vértice declarado vira `0.0` com comentário `/* vfetch @N not declared */`.
  Toda entrada de vértice recebe `vk::location` (usos fora da tabela, ex. PSIZE, ganham 16–31) — exigido
  pelo SPIR-V. Build com símbolos: `tools\XenosRecomp\build_dbg.cmd` (imprime pilha simbolizada no crash);
  Release: `build_rel.cmd`. Isolar um shader: `tools\scripts\extract_container_by_hash.py`.
- **Resultado final: 1926 de 1926 (100%)**, estável em execuções repetidas — material_fp 1259,
  material_vp 568, post 22, customshader 9, executável 68 (os contêineres do `.rdata` são reais:
  shaders internos da engine, com caminho de fonte embutido).
- Limitação conhecida: 51 shaders **do executável** (nenhum dos .par) leem vértices por índice calculado
  (fetch constant 31, estilo memexport/partículas/processamento de imagem) e exportam para memória;
  esses `vfetch` saem como 0 e os exports vão para `oUnused`. Tratá-los exige leitura de buffer bruto a
  partir dos fetch constants + memexport — fica para o renderizador (o tradutor do Xenia já cobre).
- Saída em `shaders_pc\`: `hlsl\*.hlsl` (um por shader, nome = hash XXH3 do contêiner),
  `shader_cache.cpp` (DXIL + SPIR-V comprimidos, 13,0 MB), `shader_common.h`, logs.
  Regenerar: `XENOS_DUMP_HLSL=shaders_pc\hlsl XenosRecomp build\shader_input shaders_pc\shader_cache.cpp shader_common.h`.
- **Achado importante:** os shaders realmente usados até a tela de título (vídeos, clear/resolve do
  D3D) são **microcódigo cru** sem contêiner; os vertex shaders além disso têm os `vfetch` reescritos
  pelo D3D ao vincular a declaração de vértices. Para o renderizador PM4 é preciso um modo de tradução
  **sem metadados**: constantes como arrays float4 completos (regs 0x4000+), interpoladores por
  registrador, vfetch a partir dos fetch constants (regs 0x4800+). Reaproveitar o núcleo de instruções do
  XenosRecomp; referência de semântica: tradutor de shaders do Xenia.

**Decisão revisada (Marco 3):** em vez de escrever um emulador de GPU Xenos do zero, incorporar o
módulo de GPU do Xenia (licença BSD; `src/xenia/gpu` + backend `d3d12` + tradutor de shaders DXBC +
partes necessárias de `base`/`ui`). Ele consome exatamente o que o runtime já fornece: ring buffer PM4
(`VdInitializeRingBuffer`/WPTR), registradores (MMIO 0x7FC80000), memória física espelhada
(0xA0000000/0xC0000000/0xE0000000), callback de interrupção e `VdSwap`. Trabalho: adaptar as
interfaces `Memory`, `KernelState`/interrupções e `Presenter` à janela D3D12 atual; remover o
`CommandProcessorLoop` próprio. O XenosRecomp fica como alternativa/otimização para shaders de material.
Atenção ao revisar `runtime/hooks/movie_player.cpp` (callbacks de GPU passam a ser executados de verdade).

Próximos passos:
1. Trazer o código de GPU do Xenia (versão estável), compilar como biblioteca com clang-cl e ligar ao
   runtime; primeiro alvo: vídeos de abertura e tela de título.
2. Estado de render a partir dos registradores (RB_SURFACE_INFO/COLOR_INFO, viewport, blend, depth),
   fetch constants de vértice/textura, `DRAW_INDX`/`DRAW_INDX_2`.
3. Texturas (destile + formatos) e *resolve* EDRAM→memória; apresentar o front buffer do `VdSwap`.
4. Primeiro alvo visual: os vídeos de abertura (quad texturizado YUV) e a tela de título.

## Áudio (adiantado do Marco 4)
- `runtime/audio/host_audio.cpp`: saída WASAPI (48 kHz estéreo). O mixer do jogo (callback do XAudio)
  é **ritmado pela fila da placa de som** (~50 ms), downmix 5.1→estéreo normalizado + limitador suave
  (o mix do jogo passa de 1,0; o corte seco soava "estourado").
- `runtime/kernel/xma.cpp`: decodificador XMA real com FFmpeg (`tools/ffmpeg`, LGPL, DLLs copiadas no
  build). Registradores XMA em `0x7FEA0000 + reg*4` são **little-endian** (o jogo usa lwbrx/stwbrx):
  `0x600` endereço da tabela de 320 contextos, `0x650+` Kick, `0x690+` Lock, `0x6A0+` Clear. Uma
  decodificação por kick; anel de saída enche até `escrita == leitura` e então `output_buffer_valid = 0`.
  No fim da entrada enfileirada: drain do FFmpeg + silêncio até 512 amostras/frame (contagem do hardware).
- ~~Música do título parava no 1º bloco~~ — resolvido pela correção do `io_worker` (lê o arquivo inteiro e volta ao início).
- **Kicks do XMA perdidos (2026-11-13):** os registradores kick/lock/clear (0x650/0x690/0x6A0) são
  "escrever 1 para setar" no hardware, mas aqui são memória comum lida a cada 500 µs. `sub_823FF9C0` dá
  kick em vários contextos **em laço no mesmo registrador** → só o último de cada grupo de 32 recebia o
  kick; os outros fluxos (músicas das arenas/história, falas) paravam esperando kick para sempre.
  Correção: midasm hooks (`config/bakugan.toml`) em todos os `stwbrx` do HAL de XMA (0x823FF45C/474/48C,
  0x823FF6CC, 0x823FF864, 0x823FFAAC, 0x8240039C, 0x824004EC) → `XmaRegisterStoreHook` (audio.cpp)
  acumula os bits numa máscara pendente por registrador. Contador `kicks=` no log com `--trace`.
  Verificado: músicas da história e da batalha (`b_bn_toy.past`) tocam em laço contínuo, falas da batalha
  carregam em sequência; usuário confirmou de ouvido (2026-11-13).
- **Lock de contexto XMA respeitado (2026-11-13):** o jogo escreve o registrador de lock (0x690+) antes de
  alterar um contexto; ignorávamos isso e o decodificador podia regravar o contexto ao mesmo tempo (perdendo
  um "input buffer valid" do jogo → fala que nunca termina). Agora o hook do lock espera a passada em
  andamento (`s_xmaMutex`) e descarta kicks enfileirados antes do lock. Na época era a
  suspeita para o "Now Loading" infinito; a causa real era outra (ver "Travamento no Now Loading").

## Pendências conhecidas
- GPU: sem desenho (Marco 3); 4 KB physical allocations usam a janela 0xA0000000 (ver acima).
- 93 desvios condicionais para o meio de outras funções (`// ERROR <addr>` no código gerado):
  são funclets de SEH (`__try/__except`) voltando para a função-mãe. Só executam se uma
  exceção estruturada for lançada; tratar no runtime se aparecerem.
- Tabelas de salto inline no `.text` são decodificadas como instruções (código morto, inofensivo).

### Sessão 2026-11-11 — transições da batalha / shaders / RT path
- Shaders: o Xenia já traduz o microcódigo **do próprio jogo** (lido da memória, vindo da ROM) em tempo real; os shaders do XenosRecomp não são usados. `BAKUGAN_DUMP_SHADERS=<dir>` grava todos (ucode original + tradução) — 218 na rodada até a batalha.
- Padrão agora `render_target_path_d3d12=rtv` (ROV era mais lento e o chuvisco era do alpha test exato, já resolvido pelo fuzzy epsilon). `BAKUGAN_RT_PATH=rov` volta.
- Frames embaralhados nas transições da batalha: faixas de 16 px deslocadas = dados da EDRAM lidos com outro pitch/MSAA. O jogo usa aliasing de EDRAM de propósito (desenha cena a 560px 4xMSAA e resolve a 1120px 2xMSAA; shadow map 800px 4x → resolve 1600px 1x) em todo frame, e isso funciona; a "foto" de 1280x720 (resolve para 0x0A......, pitch 1280, 1x) às vezes pega lixo. Com RTV a 1ª transição saiu limpa em 2 de 2 rodadas; a 2ª (antes de "P1'S TURN") ainda embaralhou 1 vez. Log "Bakugan resolve" (draw_util.cc, deduplicado, com config do último draw) ajuda a investigar.
- **Decisão (2026-11-11): renderizador nativo sem Xenia** (o embaralhado das transições também aparece
  no Xenia original — limitação do emulador). Abordagem: hooks no D3D estático do jogo. Mapeamento em
  andamento em `docs\D3D_MAP.md` (ferramentas, layout do device, ~30 funções identificadas). O Xenia
  continua como padrão até o nativo alcançar paridade.

### 2026-11-11 — abertura 30 s → 3,4 s
- Causa: `D3D12RenderTargetCache::Initialize` (Xenia) compila ~67 pipelines de compute/gráficos de forma
  síncrona na thread de comandos; o driver NVIDIA levava ~29 s **a cada abertura** e o D3D do jogo ficava
  no laço de detecção de GPU travada (`sub_8265A180`, timeout 5 s) dentro da criação do device.
- Correção: cache persistente `ID3D12PipelineLibrary` em `build\cache\d3d12_pipelines.bin`
  (`CachedCreateCompute/GraphicsPipelineState` em `ui/d3d12/d3d12_util.cc`, usado também pelos pipelines
  de desenho de `pipeline_cache.cc` → menos engasgos quando aparecem efeitos novos). Driver novo invalida
  o arquivo e ele é recriado. `BAKUGAN_NO_PIPELINE_CACHE=1` desliga.
- Isso expôs uma corrida: o D3D reinicializa o ring buffer com a GPU ociosa e o Xenia mantinha o
  ponteiro de escrita antigo (executava o ring recém-zerado e perdia o fence do scratch register → trava
  em ~1 de 4 aberturas). Agora `InitializeRingBuffer` zera o write pointer (Xenia e nativo) e o
  repassador de WPTR (`video.cpp`) recomeça do zero (`s_ringGeneration`).
- O log do jogo agora é gravado pelo menos 1x/s (sobrevive a matar o processo).
- **Atenção:** os tempos do `BAKUGAN_INPUT_SCRIPT` usados nos testes de batalha foram calibrados com a
  abertura antiga (~27 s mais lenta) e precisam ser recalibrados.

## Para ficar estável (checklist, 2026-11-12)
Meta: jogar história + versus em todas as arenas, sem Xenia, com áudio/input/saves, sem travar.

- [x] **1. 3D da batalha no nativo** — 2026-11-13: as 6 arenas do Battle Arena (Aquos, Subterra, Ventus,
      Darkus, Pyrus, Haos) comparadas com o Xenia → corretas, incluindo aros dourados/cristais (anotação antiga
      de "materiais reflexivos" já resolvida pelas correções de cor). Corrigidos hoje: reflexo da água (param
      gen, ver `docs\D3D_MAP.md`) e **mipmaps** (todos os níveis + cauda empacotada, layout do Xenia
      `GetGuestTextureLayout`; custo de textura ~1,7 → ~3,3 ms/quadro pelo hash dos mips). Verificado por log
      (`[native] first ...`): história até a 1ª batalha + batalhas Aquos/Haos **não usam** textura 3D,
      stencil nem MRT (implementar só se o log acusar). Listras horizontais em quadros de transição: aparecem
      **também no Xenia** (Darkus) → efeito do jogo ou limitação comum, não do nativo.
      Teste: `arena.ps1` (roteiro Battle Arena: START 45/48/52+4, A 57+4, ↓ 64+4, A 66/70+4, ←×n / ↓ na
      seleção de campo; r1..r4 = 1ª linha, r5/r6 = 2ª) + prints via `PrintWindow`.
- [x] **2. Telas fora da batalha no nativo** — 2026-11-13: título (logo, brilho, "PRESS Ⓐ TO CONTINUE"),
      "Language Settings" (todos os itens), logos de abertura e menus idênticos ao Xenia (prints lado a lado).
      As "listras" nas transições de batalha são um efeito do jogo (faixas de luz verticais/horizontais de
      larguras irregulares revelando a arena, capturado a 4 prints/s; o Xenia mostra o mesmo).
- [x] **3. Áudio** — **falas (vozes) e músicas de fundo das arenas não funcionam** (relato do usuário
      2026-11-12). Provável causa corrigida em 2026-11-13 (kicks do XMA perdidos, ver seção Áudio) —
      confirmado de ouvido pelo usuário no modo história (2026-11-13); reabrir se aparecerem picotes; música do título só toca o 1º bloco (~7 s, streaming de 128 KB, sinal de "buffer
      terminado" do XAudio2); picotes no modo nativo. Investigar juntos: provavelmente o mesmo mecanismo
      de streaming/fim de buffer.
- [ ] **4. Modo história completo** — 2026-11-13: do início até a 1ª batalha (arena Toy) no renderizador
      nativo, com música e falas. "Now Loading" infinito: corrigido em 2026-12-16;
      a cena dura ~26 s (o loading espera a fala acabar; BACK pula). Teste:
      `BAKUGAN_INPUT_SCRIPT` = START 45/48/52 s, A 57 s (save), A 64 s (STORY), A a cada 3 s;
      `BAKUGAN_PLAYER_NAME=Teste`, `BAKUGAN_PROMPT_AUTO=500` → batalha ~238 s. Backup do save em `userdata_backup\`.
- [ ] **5. Saves** — 2026-11-13, nativo: **criar** (sem save → "Saving game..." → slot EMPTY → novo
      jogador "Teste" → slot "Last Saved 13/11/2026"), **recarregar** após reiniciar (slot aparece igual),
      **gravar ao fim da partida** (Battle Arena → RESULTS → `savegame.txt` regravado, 5 bytes de estatística)
      e **save original** (perfil do usuário, 12/11/2026, 00:00:25) restaurado e carregando. Script
      `tools\scripts\save.ps1 backup|restore|clear|list` (sempre faz backup do atual em `userdata_backup\`
      antes de sobrescrever; `restore` sem nome = save base 2026-11-13). Falta: **continuar** progresso da
      história de um ponto de save (junto com o item 4) e conferir que estatísticas acumulam entre partidas.
- [x] **6. Robustez** — encerramentos "silenciosos" (1× no vídeo da Nelvana; 1× aos 189 s numa batalha
      Practice na Pyrus; 1× aos 304 s no "Now Loading"): **nenhum evento de falha no Windows** (WER grava
      eventos/dumps em `%LOCALAPPDATA%\CrashDumps` quando o processo quebra) → provável fechamento da janela
      pelo usuário, o único caminho de saída que não logava. Agora `WM_CLOSE` loga "Window closed" (nativo:
      `bakugan.log`; Xenia: `buildakugan_gpu.log`). Teste de 9,5 min (Practice na Pyrus, A a cada 3 s, nativo):
      sem fechamento nem erro. 2026-11-13: o roteiro aceita gatilhos/analógicos
      (`<t>:<botões>/<LT>/<RT>/<LX>/<LY>/<RX>/<RY>`, ex. `90:0/0/255` segura RT) → **partida real na Pyrus por
      8 min** (`battle.ps1 -Real`: ↓, A, A, RT 1,5 s a cada 7 s): lançamentos, turnos da CPU, cartas de portal,
      Power Battle, várias rodadas; 0 erros, sem evento de falha, áudio sem underruns. Teste de **15 min**
      (o menu caiu em outro modo, arena Aquos): partida inteira → tela RESULTS (CPU 1 vitória) → Select
      Character → nova partida na Pyrus, 0 erros. Pendências só se surgirem sintomas: 93 `// ERROR` (funclets SEH) se
      surgirem exceções; revisar imports ainda em stub no log.
- [x] **7. Nativo como padrão e remoção do Xenia** — 2026-11-26: **Xenia inativo por padrão** (opção CMake
      `BAKUGAN_WITH_XENIA`, OFF). A build normal (`build.cmd` → `build\`) não compila `xenia_gpu`/`BakuganXeGlue`
      e usa **memória própria** (`runtime/memory_native.cpp`: reserva de 4 GB com placeholders, seção de 512 MB
      mapeada em A0/C0/E0 e os 16 MB iniciais em 7F000000; heaps first-fit; sem write-watch, o nativo usa
      hash). `xe_glue.h` vira stubs sem Xenia; `BAKUGAN_RENDERER=xenia` é ignorado com aviso. Exe 29,6 MB,
      ~100 MB a menos de memória em uso; batalha 200 s e história até o tutorial sem erros/underruns.
      **Reativar o Xenia:** `build_xenia.cmd` (pasta separada `build_xenia\`, `-DBAKUGAN_WITH_XENIA=ON`) e
      abrir com `build\run_xenia.cmd`; nos testes `-Renderer xenia` usa esse executável. `UNICODE/_UNICODE`
      agora definidos no alvo Bakugan (vinham do xenia_gpu).
      Histórico do item: — 2026-11-13: **nativo é o padrão** (abrir `Bakugan.exe`
      sem variáveis → "native renderer ready"); `BAKUGAN_RENDERER=xenia` / `build\run_xenia.cmd` ainda abre
      com a GPU do Xenia para comparação. Falta: **remover o Xenia** (módulo `BakuganXeGlue`,
      `runtime\xenia_glue\`, desvios `xegpu::` em `kernel\video.cpp`) só depois da partida completa de teste
      (história, versus, todas as arenas) — até lá ele serve de referência visual.
- [ ] **8. Travadas / música parando** (relato do usuário 2026-11-13) — 2026-11-14: diagnóstico
      `[gpu] slow frame` (presenter: gravação / Present / espera da GPU / page faults / RAM livre, quadros
      > 150 ms) mostrou travadas de **1,3–2 s a cada 600 quadros (~21 s)**: a limpeza do cache de buffers de
      vértice (`s_persistent`) destruía centenas de buffers commitados de uma vez na thread da GPU. Agora a
      limpeza roda a cada 60 quadros e os recursos são liberados numa thread auxiliar (≈2 ms). Conversões de
      vértice de dados dinâmicos iam para um buffer commitado novo por quadro (~1 ms cada, até 1500/30
      quadros) → agora usam o anel de upload do quadro: batalha de **~17 → ~10 ms/quadro** de gravação.
      XMA: avisos `[xma] ... input arrived N ms after the decoder ran dry` / `no decode request for N ms
      mid-stream` para achar cortes de música (nenhum no teste de 200 s). Pendente: confirmação do usuário;
      micro-silêncio de 384 amostras + `avcodec_flush_buffers` a cada bloco de 128 KB da música (Drain).
      2026-11-26 — **áudio acompanha o FPS** (`runtime/audio/host_audio.cpp`, `Stretcher`): `VdSwap` marca
      cada quadro (`HostAudioVideoFrame`); FPS medido em 0,5 s; abaixo de 28,5 fps a velocidade vira
      `fps/30` (mín. 0,75, varia no máx. 0,5/s) e o áudio é esticado sem mudar o tom (WSOLA: janela Hann
      1024, hop 512, busca ±256 quadros). Como o mixer do jogo se guia pela fila do host, ele passa a
      produzir áudio na velocidade da imagem. Travadas (> 250 ms sem quadro) não esticam. Entrada/saída sem
      emenda (OLA de Hann a 50% reconstrói a entrada). `BAKUGAN_AUDIO_FOLLOW_VIDEO=0` desliga; log trace
      `Host audio sync: video N fps, speed X` a cada 2 s. Teste: `BAKUGAN_TEST_FRAME_DELAY_MS=45` (segura
      cada quadro) → 21,5 fps, velocidade 0,75, vídeo de abertura acompanha; 30 fps → 1,0; 0 underruns.
      Pendente: avaliação de ouvido pelo usuário.
      2026-11-26 — **emendas da música sem corte** (`xma.cpp`): no fim de um buffer de streaming cheio
      (64 pacotes = leitura de 128 KB) o decodificador **não é mais esvaziado/resetado**; a contagem de
      amostras segue desde o início do stream. A diferença constante do FFmpeg (atraso do codificador +
      quadros retidos = 4672 amostras, estéreo 44,1/48 kHz) é paga como silêncio **antes** do 1º pacote do
      stream (`s_streamPrime`, reaprendido se medir diferente). Antes: 384 amostras de silêncio + reset a
      cada ~5 s (estalo). Teste de batalha: 27 emendas, todas "padded 0"; buffers menores (efeitos, falas)
      continuam com Drain + preenchimento como antes.
      2026-12-14 — **travada ao entrar na batalha**: no 1º segundo da batalha ~25 shaders "raw" eram
      traduzidos/compilados (DXC, ~280 ms) e ~90 pipelines criados no driver (~580 ms), a cada execução.
      Agora há cache em disco: DXIL dos shaders raw em `build\cache\raw_dxil_v<N>_<hash shader_common.h>\`
      (`raw_shaders.cpp`, `kDiskCacheVersion` — aumentar ao mudar o tradutor) e pipelines numa
      `ID3D12PipelineLibrary` (`build\cache\pipelines.bin`, nome = hash de DXIL + layout + estados; salvo a cada
      300 quadros quando há novos; recriado se o driver/GPU mudar). Batalha Pyrus, 2ª execução: 91 pipelines
      do cache, 0 shaders compilados; pior quadro na entrada 1498 → 428 ms. O resto (~0,4 s) é o envio inicial
      de texturas/geometria da arena (conversão de ~275 mil vértices), uma vez por batalha.
      2026-12-14 — **CPU do renderizador** (`renderer.cpp`):
      (a) upload de textura sem conversão copia faixas de 16 bytes contíguas do Tiled2D + swap da linha
      inteira (`CopyRowFast<BPB>`): vídeo do título 12,9 → 0,3 ms/quadro de texturas. `BAKUGAN_TEX_VERIFY=1`
      compara com o caminho por bloco (título + arena: 0 diferenças em 1500 uploads).
      (b) **nunca ler a memória de upload** (heap UPLOAD = write-combined, leitura ~50x mais lenta): swap
      in-place lá dentro custava 1–1,6 s ao carregar menu/Select Character; agora linha/bloco é montado num
      buffer em cache e escrito uma vez (`CopySwapped`); conversões de vértice leem cópia do guest.
      (c) buffers persistentes pequenos (≤ 1 MB) saem de **slabs** de 8 MB com listas livres por tamanho
      (potência de 2), em vez de 1 recurso commitado cada (~0,8 ms; menus/arena criavam 300–1500 de uma vez
      → travadas de 0,3–1,3 s). Blocos liberados voltam a uso só no quadro seguinte (após a espera da GPU).
      Resultado: menus sem quadro lento; entrada da arena 428+317 → 229–308 ms; batalha ~20–30 → ~10 ms/
      quadro de gravação; 3 slabs (24 MB) numa batalha de 200 s. As travadas também desalinhavam o
      roteiro de teste (`bakugan-test.ps1`, que agora tem `-ShotFrom`).
- [x] **9. Gráficos relatados em 2026-11-13** (ícones de atributo, cartas pretas/erradas na loja e na batalha,
      mapa da cidade, Leonidas, Bakugan preto na apresentação) — causa: resolve guardado por endereço
      continuava sendo usado depois que a CPU carregava outra textura na mesma memória; agora o hash da
      memória é guardado no resolve e conferido (`renderer.cpp`, "overwritten by the CPU"). 2026-11-26:
      conferido em prints (loading com carta + "Available Attributes", tabuleiro do tutorial, mapa da Town,
      Bakugan Store com os 6 atributos) e **confirmado pelo usuário**. Sondagens com o save do usuário:
      STORY → A×4 → Town (~90 s); → (93 s) + A (95 s) → Bakugan Store.

## Distribuição para jogadores (2026-12-14)
Decisão do usuário: os problemas do modo história (itens 4/5) serão relatados por quem for jogar a recomp.
- **Pacote**: `tools\scripts\package.ps1 [-Version x] [-Build]` → `dist\BakuganRecomp_<versão>\` + `.zip`
  (~70 MB): exe + **pdb** (pilha de crash com nomes), DLLs (FFmpeg LGPL, DXC), `shaders_pc\` (hlsl +
  `shader_common.h`), `LEIA-ME.txt`/`README.txt` (fonte em `docs\player\`), `THIRD-PARTY-NOTICES.txt`
  (montado das licenças em `tools\`), `VERSION.txt` (data + SHA-256 do exe). O script recusa empacotar
  arquivos do jogo/saves/caches. Guardar o zip de cada versão distribuída (o pdb casa com o exe).
- **Primeira execução** (`app\first_run.cpp`): procura `game\` (diretório atual, ao lado do exe, um nível
  acima); sem jogo → mensagem + seletor da ISO do jogador → extração XDVDFS própria (partições XISO/XGD1/
  XGD2/XGD3; nomes validados contra path traversal) para `game.partial` → `game` (3,2 GB em ~53 s; mesmos
  8075 arquivos/hashes do extract-xiso). Teste: `Bakugan.exe --extract-iso <iso> <pasta>`.
- **Versão**: SHA-256 do `default.xex` no log; diferente da USA esperada → aviso com opção de sair.
- **Erros legíveis** (PT se idioma ou região do Windows for português; senão inglês): sem D3D12, memória
  (Windows < 1803), xex inválido, pacote incompleto (`dxcompiler.dll`/`shaders_pc`).
- **Crash**: além do log com pilha, minidump `logs\<log>.dmp` e janela dizendo quais arquivos enviar
  (também em abort/terminate). Teste: `BAKUGAN_TEST_CRASH=<s>`.
- **Teclas**: Alt+Enter/F11 tela cheia sem bordas (salvo em `settings.ini` ao lado do exe); **F12** grava
  `==== PLAYER MARK #n` no log (o jogador marca o momento do problema).
- Log: no layout de desenvolvimento (diretório atual com `game\`) continua `bakugan.log` no diretório atual
  (ferramentas de teste); no pacote, ao lado do exe. `userdata\` = ao lado da pasta `game\`.
- Pendências: FFmpeg mínimo (só o decodificador XMA; hoje 90 MB de DLLs), teclado (roadmap item 3),
  proporção em monitores não 16:9 (hoje estica).

## Project Vestroia — launcher e repositório (2026-12-14)
Plano completo em `C:\Users\<usuário>\.claude\plans\scalable-foraging-thompson.md` (fases 1–5).
- **Repositório** privado `Higor046/project-vestroia` (só código-fonte). `.gitignore` deixa de fora tudo
  que vem do jogo ou é gerado (`game\`, `ppc\`, `shaders_pc\`, `config\image.bin`, stubs/trace gerados).
  **Antes de cada push**: `tools\scripts\check_repo.ps1`. XenonRecomp/XenosRecomp são submódulos nos
  commits upstream + `patches\*.patch` (regerar com `git -C tools\XenonRecomp diff --binary --output=...`).
  Submódulos também: `third_party\imgui` (v1.93.1), `third_party\miniz` (3.1.2).
- **`VestroiaCommon`** (`common\`): idioma (`settings.ini [general] language` 0 auto/1 PT/2 EN),
  `FindGameRoot`, SHA-256, extrator XDVDFS com progresso (`ExtractIso`/`InstallFromIso`), `Settings` ⇄
  `settings.ini`, `BuildReport` (zip miniz na Área de Trabalho: descrição, 2 logs mais novos + `.dmp`,
  `VERSION.txt`, `settings.ini`, opcional `userdata\content`). Usada pelo jogo (`app\first_run.cpp`) e pelo
  launcher.
- **Launcher `ProjectVestroia.exe`** (`launcher\main.cpp`, D3D11 + ImGui; logo/ícone em `assets\`):
  Início (status/JOGAR), Instalar (ISO → `game`), Opções, Relatar problema, pastas de saves/logs.
  CLI: `--extract-iso <iso> <dir>`, `--report <out.txt> <descrição> [--saves]`, `--page <home|install|options|report>`
  (capturas de tela). Teste: instalação numa pasta nova = 8075 arquivos, 0 hashes diferentes.
- **Visual (2026-12-15)**: menu lateral escuro com ícones (fonte Segoe Fluent Icons / Segoe MDL2 Assets do
  próprio Windows, mesclada nas fontes do ImGui; sem ela, só texto) e o logo num painel branco; cada página
  com faixa vermelha em gradiente no topo (`PageHeader`) e conteúdo em cartões brancos (`BeginCard`/`EndCard`,
  faixa colorida à esquerda: vermelho = ação, âmbar = atualização/recompilação, verde = sucesso). Início:
  cartão "Estado" (arquivos do jogo, jogo compilado, controle), "Atalhos no jogo" com teclas desenhadas e
  rodapé fixo com JOGAR + "Pronto para jogar". Opções em abas (Vídeo / Áudio e controles / Launcher e
  atualizações). Mensagens viram um cartão no topo da página, com botão de fechar. Navegação por controle
  igual (itens do menu são `InvisibleButton`).
- `Bakugan.exe` aberto direto sem `game\` → oferece abrir o launcher (fallback com caixas de mensagem se
  o launcher não estiver junto). Janela: "Project Vestroia - Bakugan: Battle Brawlers".
- Pacote: `dist\ProjectVestroia_<versão>\` (launcher + jogo).

## Controles de PlayStation e ícones dos botões (2026-12-14)
Pedido do usuário: controles de PS4/PS5 nativos + ícones do PlayStation no launcher e no jogo.
- **Entrada** (`common\gamepad.cpp`, `vestroia::pad`): SDL 3.4.22 estático (submódulo `third_party\SDL`,
  só joystick/gamepad) numa thread própria a ~250 Hz → estado no layout XInput. DualShock 4 / DualSense
  por USB e Bluetooth (HIDAPI do SDL), Xbox, Switch, genéricos. `settings.ini [input] merge_pads=1`
  (padrão): todos os controles = jogador 1 → sem comando duplo quando DS4Windows/Steam expõem o controle
  de PlayStation também como Xbox virtual. Touchpad = Back. LED do DS4/DualSense em vermelho Vestroia.
  O log ganha `controllers (n): ...` quando conecta/desconecta.
- **Jogo** (`runtime\kernel\xam.cpp`): `XamInputGetState/GetCapabilities/SetState` usam `vestroia::pad`
  (vibração via `SDL_RumbleGamepad`, reenviada a cada 1 s); `XamInputGetKeystrokeEx` agora é sintetizado
  do estado (down/up/repeat 400/100 ms; analógicos em 8 direções como o XInput). O pad do script de
  teste continua tendo prioridade. Name prompt (`text_prompt.cpp`) também usa o estado mesclado.
- **Launcher**: o backend Win32 do ImGui é compilado com `IMGUI_IMPL_WIN32_DISABLE_GAMEPAD`; o launcher
  alimenta o ImGui com `vestroia::pad` (só com a janela em foco). ○/B volta ao Início, START/OPTIONS joga.
  Barra de dicas e ícones desenhados por `common\pad_glyphs.h` (sem imagens).
- **Ícones no jogo** (`runtime\gpu\button_icons.cpp`): com ícones PlayStation (`[input] icons` = 2, ou
  0 = automático com controle de PlayStation em uso) o renderer decodifica as texturas da tabela
  `Table()` no upload (k_8_8_8_8 ou DXT, nível 0 → RGBA8 sem mips) e repinta cada botão de Xbox no estilo
  da imagem de referência do usuário: ✕ ○ □ △ = disco escuro + anel e símbolo coloridos; L1/R1 (pílula),
  L2/R2 (gatilho), L/R e L3/R3 (analógico, com seta = apertar) em azul-acinzentado claro com letra escura;
  SHARE/OPTIONS = legenda + pílula; D-pad com os braços acesos; o controle de Xbox 360 vira um DualShock 4
  desenhado. Supersampling 4x4, texto via GDI. Nada do jogo vai para o repositório: só hash + retângulos.
  O estilo entra na chave do cache (`ModeSalt`). `round` = só o disco é trocado (botão sobre outra arte).
  Texturas (hash do conteúdo):
  - `EC07092E426584F3` 256x256 k_8_8_8_8 (swizzle 0x60A, R/B trocados): atlas de botões (A B X Y,
    BACK/START, D-pad, LS/RS, LB/RB/LT/RT);
  - `83B5837F60704A2C` 1024x512 DXT5: HUD da batalha/tutorial (controle 360, LB/RB, LT/RT de arremesso,
    START Info, "LS", A);
  - `27FAA840DA560B8A` 1024x1024: menus (LB/RB, A); `9C9B03C6D8BF70C6`: HUD (X na carta);
  - `D849ABF336BB656E` 1024x256: "próximo" da caixa de diálogo (A verde e A contorno);
  - `D81AC1F05EC679AC` 1024x512: PRESS A (x2), B do ícone de voltar, controle 360 pequeno (o resto
    dessa textura é do Wii e não aparece).
  - `AEBEC5E0D5A88B50` 1024x512: controles dos minigames (controle 360 com halo, START, A/X, LS, RT);
  - `DFC8F856AB5567B7` 1024x1024: instruções dos minigames (LS/RS, RT, LB/RB, PRESS A);
  - `310943451D27014C` 512x512: HUD do Shooting Battle ("LS AIM" → "L", "RT PULL" → R2);
  - `51D49491807EC2DC` 1024x1024: loja/coleção (LB/RB).
  Mesma imagem com outro layout de fetch (hash cru diferente): o renderer compara os pixels decodificados
  de texturas do tamanho de um atlas (até 3 tentativas por slot) e pinta se baterem.
  Achar outras: `BAKUGAN_TEX_DUMP=<pasta>` grava PNG de cada textura distinta (canais crus; a versão
  pintada sai com hash ^ 1); `BAKUGAN_TEX_DUMP_AFTER=<s>`, `BAKUGAN_TEX_DUMP_ONLY=WxH,...`;
  `BAKUGAN_TEX_LOG=1` registra cada fetch/conteúdo distinto. Conferido no jogo: título, menus, história,
  loja, criação de personagem, batalha (cartas de habilidade, PRESS ✕) e os minigames Power, Shooting e
  Timing Battle.
- Pad ao vivo para testes: `BAKUGAN_INPUT_LIVE=<arquivo>` — o jogo relê o arquivo a cada 30 ms; uma linha
  `<botões hex>[/LT/RT/LX/LY/RX/RY]` vira o controle 1 (tem prioridade sobre o script); `off` devolve ao
  controle real/script. Com ele o name prompt abre normalmente.
- Sem controle físico neste PC: entrada real de DS4/DualSense ainda **não testada** aqui (só o pad de
  script). Batalhas de 240 s com ícones PS: 0 erros, 0 underruns.

## GPU travando na batalha → "device removed" (2026-12-14)
- Sintoma: em algumas partidas (3 de ~35 testes, sempre ao mirar/escolher o Bakugan ou na vez da CPU) um
  quadro leva 3-5 s ("slow frame ... gpu wait 4000+"), o Windows reinicia o driver e a imagem congela; o
  log mostra depois `pipeline creation failed (0x887A0005)` (DXGI_ERROR_DEVICE_REMOVED). O jogo segue rodando.
- Causa provável: os vertex shaders traduzidos (188 com controle de fluxo) viram `while (true) { switch (pc) }`;
  laços como "para cada luz" só terminam quando uma constante do jogo manda (contador vs `$sharedRegister(12).w`,
  `$spotLightsParam(0).w`). Com uma constante lixo/enorme num quadro a GPU gira até o TDR.
- Correção (`shader_compiler.cpp`, `kInjectionVersion` 3): trava de 4096 voltas injetada no `while (true)`
  (laços do Xenos têm no máximo 255 iterações). Batalha de 420 s depois: 0 erros, imagem normal.
- Diagnóstico: `BAKUGAN_DRED=1` liga o DRED do D3D12; quando o device é removido o log ganha
  `[gpu] device removed` + últimas operações da GPU e, se houver, o endereço da falha de página
  (`presenter.cpp`, `ReportDeviceRemoved`). A travada não se repetiu nas partidas com DRED, então a causa
  ainda não foi confirmada pelo DRED — se voltar, rodar com `BAKUGAN_DRED=1` e ler essas linhas.

## Menu de pausa no jogo (2026-12-14)
- `runtime\gpu\pause_menu.cpp` + `presenter.cpp`: Dear ImGui (DX12) sobre o último quadro. Abre com
  Esc/F1, botão PS/Xbox (Guide) ou Back+Start; o laço roda na thread da GPU dentro do Present, então o
  jogo fica esperando (pausa de verdade). Enquanto aberto: pad neutro para o jogo, áudio do host em
  silêncio sem consumir a fila, vblank parado; ao fechar a entrada só volta depois de soltar os botões.
- Itens: Continuar, Opções (tela cheia, VSync, volume, áudio acompanha FPS, ícones, controles =
  jogador 1; salvas e aplicadas na hora), Marcar um problema no log (= F12), Sair do jogo.
- `menu::OpenWithin(ms)`: os avisos de "slow frame" e "[xma] no decode request" não contam o tempo em
  pausa. Testado em batalha (abrir/fechar com Esc e F1, página Opções): sem pulo visível, 0 underruns.

## Atualização automática (2026-12-14)
- Cada build grava o commit em `build\generated\build_info.cpp` (`tools\cmake\build_info.cmake`, roda a cada
  build e só reescreve se o commit mudou) → `vestroia::BuildCommit()`. Aparece no log do jogo
  (`build: ..., commit xxxxxxx`), nas Opções do launcher e no `VERSION.txt` do pacote.
- `launcher\update.cpp`: ao abrir e a cada 15 min (`[launcher] check_updates`, Opções) compara o commit do
  build com `origin/main`. Checkout do código (launcher em `<repo>\build*\`): `git fetch` com o login do
  git deste PC (repositório privado), conta os commits que faltam e mostra os títulos num aviso em Início.
  Pacote: `git ls-remote`, depois a API pública do GitHub (só funciona com o repositório público).
  git roda sem janela e sem pedir senha (`GIT_TERMINAL_PROMPT=0`, `GCM_INTERACTIVE=never`), com timeout.
- "Atualizar agora" → `tools\scripts\update.ps1` num console: espera o launcher fechar e o jogo fechar,
  `git pull --ff-only --autostash`, submódulos de `third_party` se mudaram, XenonRecomp se
  `config\*.toml` mudou, `build.cmd`, reabre o launcher. Avisa (sem fazer) se `patches\` ou a extração de
  shaders mudaram. Teste sem publicar nada: `VESTROIA_UPDATE_TEST_COMMIT=<commit antigo>`.
- Atualização automática (`[launcher] auto_update`, padrão 1, Opções "Instalar atualizações sozinho"; só
  no checkout do código): com versão nova e o jogo fechado, o Início mostra 10 s de contagem ("Agora não"
  pula aquele commit) e segue o mesmo fluxo do "Atualizar agora". Com o jogo aberto, espera ele fechar.
- Launcher baixado do GitHub (pacote, sem checkout): `.github/workflows/launcher.yml` compila só o launcher
  (`-DVESTROIA_LAUNCHER_ONLY=ON`: sem ppc/, FFmpeg nem dados do jogo) a cada push no `main` e publica na
  release fixa `launcher-latest` o `ProjectVestroia.exe` + `version.txt` (`commit <sha>`, `sha256 <hex>`).
  O launcher compara o commit; "Atualizar agora" (ou o automático) baixa o exe, confere o SHA-256, renomeia
  o exe em uso para `.old`, põe o novo no lugar e reabre (`--wait-pid`); o `.old` é apagado ao abrir.
  Push de arquivos em `.github/workflows` exige o escopo `workflow` no login do gh
  (`gh auth refresh -h github.com -s workflow`).
- Pasta temporária: aberto direto pelo navegador (Opera/Chrome usam `C:\Windows\SystemTemp\scoped_dir...`)
  ou de dentro do .zip, o launcher roda numa pasta que é esvaziada sozinha — o `game\` e o `userdata\` somem e
  a instalação travou em 100% (thread do instalador presa no fim). `InTempFolder()` detecta isso: Início e
  Instalar mostram o aviso e o botão da ISO fica desligado. `InstallFromIso` confere se `game.partial` ainda
  existe no fim e só tira o `game` antigo (renomeado para `game.old`) depois do novo estar no lugar.

## Atualização incremental do jogo compilado no PC do jogador (2026-12-15)
O launcher do pacote recompila o jogo quando ele mesmo se atualiza (`game_build.txt` com commit diferente do
`BuildCommit()`). Antes, qualquer commit novo disparava a recompilação, e regenerar `ppc\` recompilava os 284
arquivos do código do jogo. Agora só o que mudou é refeito:
- **O que está compilado × o que chegou** (`launcher/rebuild.cpp`, `rebuild::Plan`): `git diff --name-only
  <commit do game_build.txt> <commit do launcher>` no `<launcher>\source` (com `git fetch` antes, se faltar
  um dos commits e as atualizações automáticas estiverem ligadas). Cada arquivo vai para uma parte:
  - código recompilado (`ppc\`): `config/bakugan.toml`, `config/switch_tables.toml`, `patches/xenonrecomp.patch`,
    `tools/XenonRecomp`;
  - shaders: `patches/xenosrecomp.patch`, `tools/XenosRecomp`, `tools/xexdump`;
  - fora do jogo: `launcher/`, `docs/`, `.github/`, `.claude/`, `*.md`, `assets/logo.png`, `tools/scripts/`
    (menos `gen_*.py` e `vsenv.cmd`, que entram no build do jogo);
  - motor (`Bakugan.exe`): todo o resto (conservador: arquivo desconhecido recompila).
- **Nada do jogo mudou** → sem compilação: `MarkCurrent` regrava o `game_build.txt` com o commit novo
  (`code:` guarda o commit de onde o código veio, `updated:` a data) e o launcher avisa "nada precisou ser
  recompilado".
- **Algo mudou** → o Início (e Opções → "Jogo compilado neste PC") mostra o commit compilado → o novo, as
  partes refeitas e as reaproveitadas, e os títulos dos commits. A recompilação automática só começa depois
  dessa análise (`PlanSettled`); se ela falhar (sem internet), segue o fluxo antigo.
- **`setup.ps1`**:
  - os stamps têm uma 2ª linha com o commit do XenonRecomp/XenosRecomp (antes uma mudança nos recompiladores
    não regenerava nada); stamp antigo sem essa linha é aceito e completado;
  - `ppc\` é gerado ao lado do anterior (`ppc.prev`) e os arquivos que saem idênticos voltam com a data antiga,
    então o Ninja recompila só os que mudaram de verdade;
  - `-ResetSubmodules` só faz `reset --hard` no submódulo que não está em "commit gravado + nosso patch" (o reset
    regravava os arquivos do patch e o Ninja recompilava os recompiladores a cada atualização);
  - os shaders vão para o launcher com `robocopy /MIR` (só os novos/alterados);
  - no fim, um resumo do que foi refeito ou reaproveitado.
- Medido no checkout de teste já compilado: atualização sem mudanças no jogo 35 s (antes recompilava os
  recompiladores); `-Force` (regera `ppc\` + shaders inteiros) 136 s, com 0 de 284 arquivos do `ppc\` mudados e
  o Ninja sem recompilar nenhum deles.
- Teste do launcher sem publicar nada: uma pasta com `ProjectVestroia.exe`, `source\` (clone do repositório),
  `game_build.txt` com um commit antigo e `settings.ini` com `auto_update=0`.

## Travamento no "Now Loading" (2026-12-16)
**Sintoma:** às vezes, sobretudo com o PC ocupado, a tela "Now Loading" nunca terminava (nada no log, o jogo
continuava desenhando). Era o caso visto uma única vez em 2026-11-13; a suspeita do lock XMA estava errada.

**Causa:** aviso perdido nas duas threads de carregamento do próprio jogo (monta: `sub_8212FA48`; lê:
`sub_82134720`). Cada uma tem as marcas "pedido", "em andamento" e "ocupada" e um evento de reset manual.
No Xbox 360 a janela era de poucos ciclos; no PC, com mais threads que núcleos livres, ela acontece:
1. Quem pede acorda a thread e só depois grava "ocupada". Se for interrompido entre as duas coisas, a thread
   termina e dorme antes; a marca atrasada fica valendo, e os pedidos seguintes não a acordam mais.
2. A thread limpa o evento logo depois de chegar um pedido e dorme com ele pendente.

**Correção** (ganchos em `config/bakugan.toml`, código em `runtime/kernel/sync.cpp`): quem pede sempre acorda a
thread (`AlwaysWakeHook`, 4 lugares) e a thread olha o pedido de novo antes de dormir (`BuilderHasRequestHook`
em 0x8212FC18, `ReaderHasRequestHook` em 0x821348E0). Cada aviso salvo aparece no log:
`Loading: ... had a request right before sleeping`.

**Prova:** com uma pausa de 60 ms posta de propósito no ponto 1, travava em 2 de 2 rodadas sem a correção e
passava por todas as telas com ela. Na versão final, 3 de 3 rodadas carregaram com 8 processos ocupando a CPU,
e uma partida de 15 min carregou a segunda partida normalmente.

## Instalar em outro disco (2026-12-16)
A instalação continua inteira numa pasta só, a do launcher (`InstallRoot()`). Escolher outro disco é rodar o
launcher de lá (`launcher/relocate.cpp`):
- **Instalação nova:** o cartão "Onde instalar" lista os discos. Só NTFS/ReFS são aceitos, porque o `setup.ps1`
  usa junctions. Ao escolher a ISO, o launcher se copia para `<disco>:\ProjectVestroia` (ou outra pasta), reabre
  lá com `--install-iso` e a extração começa sozinha.
- **Já instalado:** "Copiar para este disco" copia uma lista conhecida de itens, nunca a pasta inteira (pode ser
  Downloads). Vai para uma subpasta provisória, renomeada no fim. Não segue junctions, não copia as pastas
  `build` e não apaga a cópia antiga.
- O `settings.ini` antigo guarda `[launcher] moved_to`: o launcher velho abre o novo. Se o destino sumir, ele
  funciona normalmente.
- Atualizar, recompilar, jogar e reinstalar ficam bloqueados durante a cópia e durante a extração.
- `setup.ps1`: se o `CMakeCache.txt` for de outra pasta, apaga só aquele `build` e configura de novo.
- As ferramentas de compilação (~8 GB) continuam no C:.
- Testado: instalação por ISO no D:, cópia com espaço e acento no nome, cancelamento, pasta sem permissão,
  launcher antigo, `setup.ps1` numa pasta movida.

## Tema escuro e navegação do launcher (2026-12-16)
- `[general] theme`: 0 automático (Windows), 1 claro, 2 escuro (padrão). Vale para o launcher e para o menu de
  pausa, e troca na hora (`vestroia::DarkTheme`).
- O launcher inteiro pode ser usado pelo teclado ou controle: cima/baixo ficam na coluna, esquerda/direita passam
  do menu lateral para a página.

## Conquistas (2026-12-16)
- **Quem decide é o jogo.** Evento → `sub_821BD5E0` (contadas) ou `sub_821BD4C8` (de uma vez) → fila
  `sub_823B49D0` → `sub_823B4A18` → `sub_823B6A68` (índice → ID oficial) → `XMsgStartIORequest(0xFB, 0x000B0008)`.
  Antes a resposta era "não encontrado"; agora `runtime/kernel/game_achievements.cpp` grava e avisa. O jogo não
  manda nada quando ele mesmo desliga as conquistas (byte `obj+8`).
- **Lista:** recurso XDBF do `default.xex` (48 conquistas, 1000 G, ícones, 5 idiomas), lido por
  `common/achievements.cpp`. O jogo grava uma cópia em `userdata\achievements\game.xdbf` ao abrir, e o launcher lê
  dali. **Nada disso vai para o repositório** (`check_repo.ps1` recusa `*.xdbf` e `unlocked.tsv`). Os textos em
  português são nossos (`common/achievements_pt.inc`).
- **Progresso:** `userdata\achievements\unlocked.tsv` (ID e data); repetidas são ignoradas.
- **Aviso** (`runtime/gpu/achievement_toast.cpp`): no alto, no centro. Uma esfera cai, abre, mostra o ícone, e a
  barra traz nome e pontos. Há fila, e o som é próprio (`HostAudioPlayChime`, segue o volume).
- **Launcher e menu de pausa:** página "Conquistas" com resumo, filtro e lista (`common/achievement_ui.h`).
- **Opções:** `[game] achievement_popup` e `achievement_language` (0 automático, 1 PT, 2 EN, 3 DE, 4 FR, 5 ES, 6 IT).
- **Teste sem gravar:** `BAKUGAN_ACHIEVEMENT_TEST=<segundos>:<id>[,<id>...]`.
- **Verificado:** três conquistas postas na fila do próprio jogo chegaram ao arquivo e à tela, e a repetida não
  duplicou; aviso em 720p e 1440p, 30 e 60 fps, com o contador; leitor testado com 7.333 arquivos cortados ou
  danificados sob ASan/UBSan. **Falta ver:** uma conquista ganha jogando (nenhum objetivo foi cumprido nas
  partidas automáticas).
- As cumpridas antes desta versão não foram gravadas; só aparecem se o jogo as enviar de novo.

## Saves no Google Drive (2026-12-16)
Página "Nuvem" do launcher: login do Google, saves e conquistas no Drive do próprio jogador. Só o launcher muda; o
`Bakugan.exe` não precisa ser recompilado. Cadastro do projeto no Google e regra de não ligar cobrança:
`docs/GOOGLE_DRIVE.md`.
- **Código:** `launcher/http.cpp` (HTTPS e JSON), `google_auth.cpp` (login no navegador com PKCE, retorno em
  `127.0.0.1`; token cifrado pelo Windows em `%LOCALAPPDATA%\ProjectVestroia\google.dat`), `cloud_logic.h` (decisão,
  função pura) e `cloud.cpp` (pacote, Drive, troca do save, cópias). `launcher/launcher.cmake` põe o ID e a chave no exe;
  sem eles a página avisa que a versão não tem o recurso.
- **No Drive:** pasta "Project Vestroia". Cada envio é um zip **novo**, nunca sobrescrito, com um código e os códigos dos
  saves de onde veio (`appProperties`). Ficam os 10 últimos. As conquistas são uma lista por PC; o launcher soma todas e
  fica com a data mais antiga.
- **Decisão:** se um save descende do outro, vale o descendente. Se os dois mudaram, no primeiro login com saves
  diferentes ou se o save do PC sumiu, o jogador escolhe. Antes de trocar, o save antigo vai para
  `userdata\cloud\backup` (10 cópias, sem repetidas), que a página restaura.
- **Quando:** ao abrir o launcher, no JOGAR (até 8 s; depois o jogo abre assim mesmo) e quando o jogo fecha. Para isso,
  `--cloud-after-game <pid> <pasta>` fica esperando sem janela. Nunca troca o save com o jogo aberto.
- **Log:** `userdata\cloud\log.txt`, sem token nem e-mail.
- **Nomes e ícones das conquistas** num PC novo só aparecem depois de abrir o jogo uma vez, porque vêm do `default.xex`.
- **Testes:** `python tools\scripts\test\cloud_test.py build\ProjectVestroia.exe <pasta vazia>` usa o launcher de verdade
  contra `fake_drive.py`, com vários "PCs", quedas de rede e pacotes estragados. `cloud_logic_test.cpp` testa a decisão
  com partidas sorteadas.
- **Save válido:** começa com `BKN\0` e traz o próprio tamanho no byte 8 (big-endian). Conferido em 48 saves reais. Um
  save cortado não é enviado.
- **Verificado no Google de verdade (2026-12-16):** login, envio de uma cópia do save real e download numa segunda pasta,
  com o mesmo SHA-256.
- **Falta ver:** o que o Google mostra no login a uma conta que não é a do projeto.

## Português no lugar do sueco (2026-12-16)
Na tela de idioma do jogo, "Svenska" virou "Português" (com a bandeira do Brasil). Vozes em inglês; os outros seis idiomas
ficam como eram. **Os arquivos do jogador nunca são alterados:** as trocas são feitas na memória, na leitura. É preciso
recompilar o `Bakugan.exe` (o launcher faz isso sozinho).
- **Arquivos** (`runtime/kernel/translation.cpp`, chamado por `file.cpp`): o índice `d00.bin` volta com as entradas do
  sueco apontando para depois do fim do `d00.arc` (`kExtraBase`), e as leituras de lá são respondidas da memória. Vozes,
  vídeo e imagens sem palavras apontam para o inglês. Se algo não for como o esperado, o sueco (ou o inglês, numa imagem)
  fica como era.
- **Textos:** `config/lang/pt-BR.txt`, 1.813 linhas `seção.número<tab>texto`, embutidas no exe. Só tem o nosso português;
  o que não está nele aparece em inglês, lido do jogo do próprio jogador. Teste sem recompilar: `BAKUGAN_LANG_FILE=<arquivo>`.
- **Palavras nas imagens** (`translation_words.cpp` e a lista `translation_words.inc`, 17 arquivos): cada palavra é escrita
  de novo na hora, com a fonte do jogo e as cores, borda e brilho medidos na palavra que estava lá. As palavras grandes da
  batalha usam letras tiradas delas mesmas (`LoadBattle`). Nenhuma imagem do jogo está no repositório.
- **Letras sem serrilhado:** a imagem também é feita em 2x (`runtime/gpu/sharp_words.cpp`), e o renderizador a usa no
  lugar da original, achada pelo hash do conteúdo. Funciona junto com os ícones de PlayStation.
- **"TURNO P1":** o jogo junta nome + final da frase (`sub_82224730`); o gancho em `runtime/hooks/game_language.cpp` inverte a
  ordem só para esse texto, que termina com um espaço. Ali também está o idioma já marcado na tela de idioma
  (`[game] text_language`; na primeira vez, o do Windows).
- **Escolhas:** termos do jogo em inglês (G-Power, "a Gate Card", "a Ability Card", Stand, atributos, cartas, tipos de
  batalha); torneios traduzidos; falas informais, regras e descrições neutras.
- **Tempo:** ~1,2 s para as 53 palavras de `game.dat`, uma vez por sessão, durante o carregamento.
- **Testes:** menus, loja, cidade, perfil e partidas contra a CPU em português, ícones de Xbox e PlayStation, inglês sem
  mudança; 675 arquivos cortados ou danificados sob ASan sem falha. **Falta ver em jogo:** nome do jogador, torneio, placas
  de equipe, VITÓRIA/DERROTA/FIM DE JOGO, MORTE SÚBITA e as instruções de Shooting e Timing Battle.
- **Legendas:** o jogo não tem em nenhum idioma; ver "Legendas da história" logo abaixo.

## Legendas da história (2026-12-17)

O jogo só tem as falas em áudio. A legenda cobre a narração da abertura e as 25 cutscenes; gritos e frases de batalha ficam
de fora. **O código é publicado; os textos não** (`subtitles/` está no `.gitignore` e o `check_repo.ps1` a recusa). Sem o
arquivo da língua, não há legenda, e a opção nem aparece.

- **Arquivo:** `subtitles/<língua>.txt` (`en`, `de`, `fr`, `es`, `it`, `nl`, `pt-BR`), uma fala por linha, separada por tab:
  `arquivo  início  fim  quem  texto` (segundos dentro da voz; arquivo `vcm0001`… ou `intro`). `{NAME}` = nome que o jogador deu
  ao personagem. `BAKUGAN_SUBTITLES` aponta outra pasta. O português usa a voz em inglês.
- **Que voz toca** (`runtime/hooks/subtitles.cpp`): `sub_8212C378` atualiza cada som. Fluxo = `r32(som+8)`; o cabeçalho do
  arquivo é copiado para o fluxo (32 bytes em +44, 16 do formato em +124). Comparar esses 48 bytes com os dos `.past` abertos
  diz qual é (32 não bastam: há repetidos). Posição = u64 em som+33, dividido pela taxa. Na abertura, vale o tocador de vídeo.
- **Nome do jogador:** `r32(r32(0x829CA610)) + 0x120 + perfil*0x3660` (UTF-16BE); perfil em uso = byte em `0x829CA40C`.
- **Desenho** (`runtime/gpu/subtitle_overlay.cpp`): o balão de fala do próprio jogo, lido da cópia do jogador.
- **Cena e voz juntas:** a cena anda 1/30 s por chamada de `sub_8235CD78`, e a voz corre sozinha; um quadro perdido deixava
  a boca atrasada até o fim. Agora a cena dá um passo a mais na troca de câmera (atraso > 0,6 passo) ou se passar de
  3,5 passos. Passo a mais no meio do plano aparece como pulo. `BAKUGAN_SCENE_SYNC=0` desliga.
- **Opção** `[game] subtitles` (0 desligada, 1 pequena, 2 média, 3 grande), no menu Esc e no launcher.
- **Fazer os textos:** `tools/scripts/subtitles/extract_voices.py` e `transcribe.py` (Whisper local; nenhum áudio sai do PC).
  O Whisper marca o início até 0,4 s antes, solta a última palavra esticada cedo demais e às vezes **pula frases inteiras no fim
  do arquivo**. Sempre conferir pelos dois lados: todo som sem legenda, e cada legenda contra o que se ouve na janela dela.

## Launcher fora de build\ e o loop de atualização (2026-12-23)
- Bug: o launcher de `build_launcher\` (só o launcher, `-DVESTROIA_LAUNCHER_ONLY=ON`) se achava desatualizado e
  rodava o `update.ps1`. O `build.cmd` compila `build\`, e o script reabria o launcher de `build_launcher\`, ainda
  velho. Com isso ele recompilava para sempre. Além disso, o "Jogar" procurava `Bakugan.exe` ao lado do launcher,
  mas o status olhava em `build\`: dizia "pronto para jogar" e não abria nada.
- Correções:
  - `update.ps1` reabre `build\ProjectVestroia.exe` depois de compilar;
  - `update::MainLauncher()`: num checkout, o launcher fora de `build\` mostra o cartão "Launcher da pasta errada",
    com o botão "Abrir o launcher de build\", e não se atualiza nem recompila sozinho;
  - no checkout, o "Jogar" abre `<repo>\build\Bakugan.exe`.
- Teste: `VESTROIA_UPDATE_TEST_COMMIT=b516373` + `build_launcher\ProjectVestroia.exe` → o cartão aparece e, em 30 s,
  nenhum `update.ps1` é iniciado.

## Mods (2026-12-23)
- O jeito de usar e o formato estão em [MODDING.md](MODDING.md), e o plano inteiro em [PLANO_MODS.md](PLANO_MODS.md).
  Esta entrega cobre a fase 0.1, a fase 1 e o núcleo da fase 4.
- `runtime/kernel/archive_overlay.{h,cpp}`: a camada sobre `d00.bin`/`d00.arc` saiu de `translation.cpp` e virou
  etapas em ordem:
  1. a tradução (`translation::Apply`, o mesmo resultado de antes: 1815 textos, 22 arquivos do inglês, 8 telas de
     idioma, 17 imagens com palavras);
  2. os mods (`mod_layer.cpp`).

  Os dados feitos na 1ª leitura (`AddLater`) generalizam as antigas `Picture`.
- `common/mods.{h,cpp}`: pasta `mods\`, `mod.ini`, conflitos e `settings.ini` `[mods] active`. A página "Mods" do
  launcher usa esse código.
- `Bakugan.exe --archive-extract <media> <saída> <lista>` e `tools/modkit/arc.py list|info|extract`.
- Índice do arquivo: é uma **árvore binária de busca** (raiz em +0x14, filhos nos campos 3 e 4 do registro) e tem
  **220 nomes repetidos**. A busca chega na 1ª ou na última cópia conforme o nome, então os mods trocam todas as
  cópias. Detalhes em MODDING.md, "Formato do arquivo".
- Testado com mods locais em `mods\` (fora do git), pela rota `menu`:
  - `files\spani\main\main_swe.dat` com o menu francês e com o alemão ao mesmo tempo: o conflito saiu no log e o
    alemão (o último) ganhou;
  - `texts\pt-BR.txt` (common.26) mudou o texto do menu;
  - `files\movie\client_4_3.pam` (arquivo solto): o 1º logo virou o da Nelvana;
  - `hd\` com uma carta: o mod foi lido antes do pacote `hd\`. Nenhuma carta aparece na rota `menu`, então a imagem
    em si não foi vista na tela.

## RecompLauncher (2026-12-23)
- O [RecompLauncher](https://recomplauncher.com) instala recomps a partir da release do próprio projeto no GitHub e lê o
  `recomplauncher.json` que vem no zip. O guia deles é o
  [DEVELOPERS.md](https://github.com/elripalda/RecompLauncher/blob/main/docs/DEVELOPERS.md).
- `recomplauncher.json` (raiz do repositório):
  - a cópia do jogo é a ISO ou a pasta com o `default.xex`, conferida pelo título `41560857`;
  - o `prepare` roda `ProjectVestroia.exe --prepare --game=<cópia>` com `keeps_copy`: o jogo fica em `game\`, e depois de
    uma atualização o passo roda de novo sem a cópia;
  - a opção obrigatória das ferramentas de compilação (licença do Visual Studio) passa `--install-tools`;
  - o Play é `ProjectVestroia.exe --play`;
  - também traz saves, pastas, botões, o código de saída 252 e os requisitos do README.
- `launcher/recomp.{h,cpp}`:
  - `--prepare` não abre janela e escreve `progress <0..1> <texto>` no stdout:
    1. copia a pasta ou extrai a ISO para `game.partial` e confere o SHA-256 do `default.xex` (`wrong-input game ...` e
       código 3 quando a cópia não serve); só então ela vira `game\` (`PromoteGameFolder`);
    2. se o jogo já é desta versão, imprime `progress 1 Already built`; se a atualização não mexe no jogo, usa
       `rebuild::AnalyzeNow` + `MarkCurrent`;
    3. senão, apaga o `game_build.txt` (o arquivo de "pronto" do json) e chama `rebuild::RunHidden`: o mesmo bootstrap
       do "Recompilar o jogo", com `-Hidden` e, sem `--install-tools`, `-NoTools`;
    4. converte os `##STEP n/8` do `setup.ps1` e o `[a/b]` do Ninja em progresso; as outras linhas seguem para o log.
  - `--play` abre o `Bakugan.exe`, espera e devolve o código de saída dele; sem o jogo compilado, devolve 252.
- Com `RECOMPLAUNCHER=1` (`recomp::Active`): nada de procurar atualização, se atualizar sozinho ou recompilar sozinho, e
  nada de mover a instalação. O login do Google vai para `RECOMPLAUNCHER_DATA`. A página Opções explica isso.
- Releases:
  - `.github/workflows/release.yml`: uma tag `vX.Y.Z` gera `ProjectVestroia-vX.Y.Z-Windows-x64.zip` (exe, json e LICENSE)
    como a "latest" do GitHub, com as notas de `docs/releases/<tag>.md`;
  - a `launcher-latest` (autoatualização de quem baixou só o exe) virou pré-lançamento, para não ser a release que o
    RecompLauncher instala.
- Testado numa pasta à parte (`D:\rl_test`, com `RECOMPLAUNCHER=1` e `RECOMPLAUNCHER_DATA`):
  - os erros: `--play` sem o jogo (252), `--prepare` sem cópia, pasta sem `default.xex` e arquivo que não é ISO
    (`wrong-input`, código 3);
  - a cópia da pasta `game` (progresso dentro de cada arquivo) e a compilação inteira sem janela: 14 min, progresso de 0
    a 1, com `Bakugan.exe`, DLLs, `shaders_pc\` e `game_build.txt` no lugar;
  - de novo sem a cópia, e de novo com a cópia por cima: `progress 1 Already built`;
  - `--play`: o jogo abriu, desenhou e, fechado pela janela, o `--play` terminou junto.

  Não testado: a extração a partir de uma ISO de verdade (só o caso do arquivo inválido) e o RecompLauncher em si.
- Lançado do PowerShell 7, o `PSModulePath` dele fazia o Windows PowerShell carregar o `Expand-Archive` 7.x, que falha
  (FFmpeg). `BuildCommand` agora tira essa variável antes de iniciar a compilação.
- Para aparecer no catálogo: uma conta de desenvolvedor em recomplauncher.com (entrando com o GitHub dono do repositório)
  e o envio em https://recomplauncher.com/submit?platform=pc. Só o dono do repositório pode fazer isso.

## Roadmap pós-estabilidade (melhorias para PC)
Só começar depois que o jogo estiver estável e jogável do início ao fim. Ordem sugerida:

1. **Resolução (1080p / 1440p / 4K)** — *feito em 2026-12-15 (ver "Feito: resolução interna 1x a 4x").* O jogo renderiza a 1280x720 ou menos (cena a 560/1120 px com
   MSAA, ver seção acima). Opções: escala interna inteira (2x = 1440p, 3x = 4K) e saída para 1080p por
   downscale (2x → 1080p) ou upscale (720p + FSR). Como o código é nativo, dá para mudar direto no
   código do jogo o tamanho dos render targets/resolves e corrigir efeitos que dependem de pixel fixo
   (bloom, sombras, efeitos de tela, aliasing de EDRAM).
2. **FSR 1 + presets gráficos** — *FSR 1 feito em 2026-12-15 (ver "Feito: saída na resolução da janela
   + FSR 1"); anisotrópico também; AA (FXAA/SMAA) feito em 2026-12-15 (ver "Feito: anti-aliasing da
   cena 3D"); resolução interna também (item 1); presets também (ver "Feito: presets gráficos").* FSR 1 (EASU + CAS) como pós-processo em D3D12 (o presenter do Xenia
   já tem; levar para o renderizador nativo). Presets Baixo/Médio/Alto/Ultra = resolução interna +
   FSR/nitidez + anisotrópico + AA + VSync, salvos em `config/` (menu no jogo: item 5). 60 fps: item 6.
   - **Anti-aliasing** (opção "Anti-aliasing" na aba Gráficos):
     - MSAA original do jogo: a cena já usa MSAA na EDRAM (4x/2x, ver seção de transições acima) — o
       renderizador nativo tem que reproduzir; opção de forçar 4x/8x nos render targets da cena 3D.
     - SMAA (padrão recomendado) / FXAA (mais leve): pós-processo na imagem 3D **antes** do HUD/UI
       (achar no laço de desenho onde a cena termina e a interface começa, para não borrar textos).
     - SSAA: resolução interna maior + redução (2x → 1080p, 3x → 1440p), ver item 1; melhor qualidade.
     - TAA / DLAA / FSR nativo: dependem dos vetores de movimento do item 9.
     - Presets: Baixo = FXAA, Médio = SMAA, Alto = SMAA + MSAA 4x, Ultra = SSAA + SMAA.
3. **Input novo** — hoje `XamInputGetState`/`XInputSetState` (`runtime/kernel/xam.cpp`) usam XInput
   direto. Trocar por camada própria que monta um "pad de X360 virtual" a partir de:
   - SDL3 Gamepad API: DualShock 4, DualSense, Switch Pro, Joy-Cons (vibração, hot-plug, 4 jogadores);
     opção de trocar A/B no layout Nintendo.
   - Teclado + mouse: bindings configuráveis em `config/`; mouse → analógico direito (sensibilidade/curva).
4. **Ícones de botão por dispositivo** — detectar o controle ativo e trocar os ícones de Xbox por
   PlayStation/Switch/teclado: redirecionar no runtime a leitura das texturas/fontes dos ícones ou
   interceptar a função que escolhe o ícone. Arte própria (não copiar a oficial da Sony/Nintendo).
5. **Menu de configurações dentro do jogo** — reúne tudo acima (gráficos, input, ícones, áudio).
   - **Abordagem escolhida (2026-11-11): menu nosso com os recursos do próprio jogo.**
     - Entrada "Opções de PC" injetada nos menus Opções e Pausa do jogo: hook na função que monta a
       lista de itens do menu (achar pelo mapeamento das funções recompiladas). Atalho global (F1 /
       Start+Select segurados) abre o mesmo menu de qualquer lugar, como reserva.
     - Desenho: lógica e layout nossos, mas renderizados chamando as funções do jogo de texto/fonte,
       sprites/molduras e sons de navegação, com as mesmas transições — parece tela original.
       Depende do mapeamento dessas funções em `docs\D3D_MAP.md`.
     - Não mexe nos pacotes `.past/.pam/.par` (formato proprietário). Telas 100% no sistema de UI do
       jogo foram descartadas por custo/fragilidade.
     - Navegável por controle, teclado e mouse; ícones seguem o dispositivo ativo (item 4).
     - Textos que o jogo não tem (ex.: "FSR", "Resolução") desenhados com a fonte do jogo; traduções
       nossas acompanhando o idioma escolhido no jogo.
   - Abas: **Gráficos** (preset, resolução, escala interna, FSR/nitidez, anisotrópico, AA, VSync,
     30/60 fps), **Controles** (dispositivo, remapeamento, sensibilidade do mouse, troca A/B,
     vibração), **Interface** (tipo de ícone: auto/Xbox/PlayStation/Switch/teclado), **Áudio** (volumes), **Trapaças** (item 7).
   - Comportamento: mudanças aplicadas na hora quando possível (FSR, VSync, input); resolução/escala
     recria os render targets na próxima troca de cena ou pede reinício. Salvar em `config/` (mesmo
     arquivo lido na inicialização, editável à mão); "Restaurar padrão" por aba.
6. **60 fps sem mudar a velocidade do jogo** — hoje roda a ~30 fps com vblank de 60 Hz (provável
   intervalo de apresentação 2 no Present/VdSwap, `sub_82658178`, ver `docs\D3D_MAP.md`). Só trocar o
   intervalo para 1 deixaria tudo 2x mais rápido se a lógica avança por frame (comum em jogos de 2009).
   - **Passo 1 — investigar como o jogo mede o tempo:** onde lê o relógio (`mftb`/timebase,
     `KeQueryPerformanceCounter`, contador de vblank) e se animação/física/câmera/timers usam delta
     time ou passo fixo por frame. Achar o laço principal (update → draw → Present).
   - **Se usar delta time:** liberar intervalo 1 e corrigir os pontos que quebram.
   - **Se for passo fixo (mais provável) — abordagem escolhida: interpolação.** Lógica continua a
     30 Hz (velocidade, timers, regras de batalha e sincronia com áudio intactos); o renderizador
     desenha 60 fps gerando um quadro intermediário entre os dois últimos estados:
     - separar update e draw no laço principal (hook nas funções recompiladas) para poder desenhar
       duas vezes por update;
     - interpolar as transformações de câmera e objetos (matrizes/constantes de vertex shader entre o
       estado anterior e o atual; casar draws dos dois quadros pela ordem/endereço do objeto);
     - UI 2D, vídeos (FMV) e partículas sem par ficam como estão (repetem o quadro).
     - Custo: ~1 quadro de latência de input a mais (aceitável num jogo de batalha por turnos).
   - Descartado como padrão: corrigir à mão cada constante por frame (velocidades, timers, animações)
     — muitos pontos, bugs sutis de gameplay. Só para casos isolados.
   - Alternativa sem mexer no jogo: geração de quadros (FSR 3 Frame Gen / AFMF do driver), que depende
     dos vetores de movimento do item 9.
   - Opção no menu: 30 fps (original) / 60 fps (interpolado); detecta queda e volta para 30.
7. **Cheats (aba "Trapaças" no menu do item 5)** — temos a memória e o código do jogo, então dá para
   ler/escrever variáveis e fazer hook em funções. Trabalho principal: achar os endereços/funções
   (busca de memória estilo Cheat Engine dentro do runtime + mapeamento das funções recompiladas).
   - **Base: códigos originais do jogo** (fonte pedida: GameFAQs, bloqueia acesso automático; mesmos
     códigos em CheatHappens/GameRevolution/SuperCheats). Digitados como **nome do jogador** ao começar
     um novo jogo:

     | Código   | Efeito            |
     |----------|-------------------|
     | 33204429 | +1.000 BP         |
     | 42348294 | +5.000 BP         |
     | 46836478 | +10.000 BP        |
     | 18499753 | +100.000 BP       |
     | 26037947 | +500.000 BP       |
     | 44982493 | Bronze Warius     |

     Relatos (não confirmados) de códigos promocionais de Ravenoid e Manion que não funcionariam no X360.
     - Tarefa: achar no código a rotina que confere o nome digitado (os números **não** aparecem em
       claro nem como int32 BE em `config\image.bin` — provável hash do nome, valor montado em partes
       ou tabela num `.past`). Achando, a aba Trapaças chama **a mesma rotina do jogo** (mais seguro para
       o save, o jogo grava tudo do jeito dele) a qualquer momento, sem precisar de jogo novo; e ver se
       a tabela tem códigos extras (Ravenoid/Manion, outros Bakugan) e liberá-los.
     - **Na aba Trapaças viram opções de um clique (sem digitar código nem começar jogo novo):**
       - BP: botões "+1.000 / +5.000 / +10.000 / +100.000 / +500.000 BP" (efeito único por clique,
         respeitando o máximo do jogo) e opção "BP máximo" que mantém o valor sempre no topo.
       - "Desbloquear Bronze Warius" (e Ravenoid/Manion/extras se existirem na tabela): ao ativar,
         entrega o Bakugan; fica permanente depois que o jogo salvar — desligar não remove.
       - Opção "Aplicar ao carregar o save": reaplica automaticamente as opções marcadas toda vez que
         um save é carregado / um jogo novo começa.
       - Implementação: (1) preferida — chamar a rotina do jogo que concede o efeito do código, com o
         código escolhido, fora da tela de nome; (2) se a rotina não puder ser chamada solta — hook na
         checagem do nome para considerar os códigos marcados como digitados ao criar o jogo novo;
         (3) último recurso — escrever direto as variáveis (BP, flag do Bakugan) achadas pela busca de
         memória.
       - Salvo em `config/` (cheats marcados), por save.
     - **Teste pendente (quando o jogo estiver jogável): os códigos originais salvam?** Esperado: sim
       (códigos oficiais; nenhuma fonte cita bloqueio de save/conquistas). Fazer backup do save antes.
       1. Jogo novo com o código como nome (ex.: 33204429 e 44982493).
       2. Anotar: BP recebido, Bronze Warius na coleção, que nome fica no perfil (o número ou pede outro).
       3. Salvar, fechar o jogo, abrir de novo e carregar: BP e Bronze Warius continuam?
       4. Gastar BP na loja e salvar de novo (BP vale como normal?); ver se conquistas seguem liberando.
       5. Repetir com a opção de um clique do menu e comparar o save (`savegame.txt`) com o do passo 3.
     - Desbloqueio legítimo já conhecido: forma evoluída dos Guardian Bakugan = comprar o Guardian e
       derrotá-lo pela 2ª vez.
   - Cheats próprios (termos do jogo, tirados da lista de conquistas):
     - Coleção: todos os Bakugan (incl. formas evoluídas), todos os Gate Cards e Ability Cards, todos
       os personagens e campos de batalha do Park.
     - Recursos: BP (Bakugan Points) e Ranking Points definidos/multiplicados (limitados ao máximo do
       jogo); subir no Bakugan World Rankings.
     - Progresso: liberar os torneios (Neo Challengers → Ultimate Battle) e todos os personagens no
       Battle Arena Mode.
     - Batalha: G-Power máximo/multiplicador, Fuel infinito para steering, Special Shot sempre
       disponível, vitória com um golpe, oponente enfraquecido, ganhar o Gate Card na hora.
     - Conquistas: aviso de que cheats de coleção/progresso concluem conquistas sem jogar.
   - Utilidades: câmera livre, esconder HUD (fotos), acelerar a batalha (2x/4x, opcional, sem afetar
     os 60 fps do item 6).
   - Procurar menu de debug escondido (strings tipo "debug"/"test" no xex; jogos da época costumam ter).
   - Proteções: aviso ao ativar, opção de não salvar o progresso enquanto houver cheat ativo e backup
     automático do save antes do primeiro uso.
8. **Tradução para português (PT-BR)** — *feita em 2026-12-16, menos as legendas (ver "Português no lugar do sueco").*
9. **DLSS / FSR 2-3 (pesquisa, bônus)** — exigem vetores de movimento por pixel, que o jogo não gera.
   Possível porque temos o código: achar as matrizes de câmera (atual e anterior) nas funções
   recompiladas e gerar motion vectors a partir do depth buffer. Fazer por último.
10. **Multiplayer em rede (System Link / online) — sem custo** — no X360 o online exigia Xbox Live Gold;
    no port não há Microsoft no meio. O jogo importa 29 funções `NetDll_XNet*` (`XNetStartup/Connect/
    CreateKey/RegisterKey/XnAddrToInAddr/QosListen/QosLookup/...`, ver `docs/imports.txt`), ou seja, já tem
    código de rede. Plano:
    - **Investigar primeiro:** o jogo tem System Link (LAN) ou só Xbox Live? Achar quem chama `XNetQos*`/
      `XSession*` e os sockets (`NetDll_socket/sendto/recvfrom`) e testar no Xenia Canary.
    - **Fase 1 — System Link/LAN:** implementar `XNet*` no runtime traduzindo XNADDR/chaves para IP:porta
      reais e sockets UDP do Windows (broadcast na LAN para a descoberta de partidas).
    - **Online grátis sem servidor:** com LAN funcionando, jogar pela internet com Radmin VPN / ZeroTier /
      Tailscale (rede virtual = mesma LAN). Opção extra: IP direto (host abre a porta no roteador).
    - **Fase 2 (opcional):** servidor próprio de matchmaking/relay (VPS pequena, ~US$ 0–5/mês) que
      responde às `XNetQos*`/sessões e repassa pacotes quando o P2P falha. Steam networking descartado
      (não dá para publicar o port na Steam).
    - Pré-requisito: lógica da batalha determinística/sincronizada entre os dois PCs (verificar dessincronia).
    - **Personagem criado vs. personagem criado (desejo do usuário):** o executável contém a string
      "Ranked Match" → o jogo tem modo online Xbox Live nativo. A confirmar se ele usa o brawler criado
      no save (nome, aparência, Bakugan, cartas):
      - Se usar: basta a rede funcionar (Player Match/System Link). "Ranked Match" exige servidor próprio
        para estatísticas/leaderboard (`XSessionWriteStats` etc.).
      - Se não usar (só personagens do desenho): mod que envia os dados do personagem do save ao outro PC
        no início da partida — exige mapear o formato do save e como o versus escolhe personagens.
      - Investigação: abrir o menu online (port e Xenia Canary), achar as referências a "Ranked Match" e o
        que é enviado pela rede, testar versus local com dois saves com personagens diferentes.
11. **Pular vídeos de abertura / tela de idioma** — opção no menu (item 5); hook no player de vídeos
    (`runtime/hooks/movie_player.cpp`) encerrando o vídeo na hora e idioma salvo em `userdata\`.
12. **Sistema de mods** — *núcleo feito em 2026-12-23 (ver "Mods" e docs/MODDING.md); o resto em docs/PLANO_MODS.md.* — pasta `mods\<nome>\` que sobrepõe arquivos de `game\` na camada de arquivos
    (`runtime/kernel/` → `game:`), com ordem de prioridade; pacotes de textura HD carregados por hash
    no upload de textura do renderizador nativo; hooks de código C++ substituindo `sub_XXXXXXXX`.
13. **Save states** — snapshot do bloco fixo de 4 GB do guest + estado das threads/objetos do kernel e da
    GPU. Difícil (threads no meio de chamadas nativas); útil para testes. Baixa prioridade.
14. **Conquistas** — feito em 2026-12-16 (ver seção "Conquistas").
15. **Pós-paridade (técnico)** — remover a dependência do Xenia; cache de pipelines/shaders pré-compilados
    (sem travadas na 1ª vez de cada efeito); otimizar funções quentes apontadas pelo profiler;
    instalador que extrai a partir da ISO do próprio usuário (distribuir só o executável).
16. **Linux (pesquisa, longo prazo)** — renderizador em Vulkan e runtime do kernel portável.
17. **Skill do projeto (`/bakugan-teste`)** — ✅ criada 2026-11-13: `.claude\skills\bakugan-teste\SKILL.md` +
    `tools\scripts\test\` (`bakugan-test.ps1 -Route title|menu|name|story|arena|battle|play`, `run_shots.ps1`,
    `sheet.ps1`, `log_summary.ps1`); saída em `test_runs\`. Junta o
    ciclo de teste num comando: compilar (`build.cmd`/relink), regenerar `ppc/` quando o `config/bakugan.toml`
    mudar, backup/restore do save (`tools\scripts\save.ps1`), abrir o jogo com roteiros prontos
    (`BAKUGAN_INPUT_SCRIPT`: até o modo história, batalha na arena r1..r6, tela de nome; com
    `BAKUGAN_INPUT_SCRIPT_RELEASE` para devolver o controle), prints via `PrintWindow` e resumo do
    `bakugan.log` (erros, imports em stub, áudio/underruns, "Window closed").
18. **Skill genérica "recompilar um jogo de Xbox 360"** — só no fim, com o processo estável. Fonte: este
    documento + `docs\D3D_MAP.md`. Conteúdo: extrair ISO/XEX, configurar o XenonRecomp (hooks midasm,
    funções problemáticas) e regenerar, imports do kernel/XAM, renderizador nativo (Xenos → D3D12), e
    diagnósticos já resolvidos aqui (kicks/lock do XMA, mipmaps, param gen, saves, fechamentos silenciosos).

Tudo isso vale para o renderizador nativo (decisão acima); o Xenia só serve de referência até a paridade.

### Como as opções gráficas entram no renderizador nativo (`runtime/gpu/renderer.cpp`)
O jogo continua mandando os mesmos comandos Xenos; as opções mudam **como o nosso D3D12 executa**
esses comandos, sem mexer no código do jogo (exceto 60 fps). Detalhes do renderizador em `docs\D3D_MAP.md`.
- **Configuração:** objeto `GraphicsSettings` carregado de `config/` na inicialização e alterado pelo
  menu (item 5); o renderizador lê no início de cada quadro. Mudanças pesadas (escala, MSAA) recriam os
  RTs no próximo quadro/troca de cena.
- **Escala de resolução:** os RTs do host (por base EDRAM) são criados com tamanho × escala; viewport,
  scissor e coordenadas de resolve multiplicados pela escala (mesmo mecanismo do ×2 em x da grade de
  amostras 4xMSAA). Resolves já viram texturas na GPU por endereço → ficam no tamanho escalado; só se a
  CPU do jogo ler um resolve da memória é que precisa reduzir. Constantes de shader com tamanho de texel
  fixo (ex.: 1/1280, 1/560 em blur/bloom) e `g_HalfPixelOffset` ajustados pela escala (detectar por
  shader/hash e corrigir caso a caso).
- **Apresentação na GPU:** hoje o presenter destila o front buffer na CPU; trocar por apresentar direto
  a textura do último resolve antes do `VdSwap` → necessário para escala, AA e FSR (e mais rápido).
- **Cadeia de pós-processo**, na ordem:
  1. Cena 3D: o resolve da cena (hoje 1120 px/2x) marca o fim do 3D → aplicar **SMAA/FXAA** nesse
     ponto, antes da UI ser desenhada por cima (texto continua nítido).
  2. UI desenhada pelo jogo normalmente (na resolução escalada).
  3. Quadro final → **FSR 1 (EASU + RCAS)** ou redução (SSAA) até o tamanho da janela → swap chain.
- **MSAA:** amostras do RT do host = max(jogo, opção); hoje a grade 4x é simulada com largura 2P —
  avaliar RTs D3D12 com MSAA real + `ResolveSubresource` para permitir 8x.
- **Anisotrópico:** ao criar os samplers a partir das fetch constants, forçar `MaxAnisotropy` 4/8/16
  quando o filtro for linear com mip.
- **VSync / limite:** `Present(1/0)` da swap chain + controle de ritmo próprio (o jogo continua ditando
  30 fps; ver item 6).
- **60 fps (item 6):** o renderizador grava a lista de draws + constantes do quadro; desenha o quadro
  intermediário reexecutando-a com as matrizes interpoladas. *Feito em 2026-12-15 (ver "Feito: 60 fps
  interpolado").*
- **Ordem de implementação:** só depois da paridade com o Xenia (3D da batalha correto) — apresentação
  na GPU → escala → SMAA/FSR → anisotrópico/VSync → MSAA real → 60 fps.

### Feito: saída na resolução da janela + FSR 1 (2026-12-15)
- `settings.ini` ganhou `[graphics]`: `upscaler` (0 bilinear, 1 FSR 1), `sharpness` (0–100), e já reserva
  `aa`, `anisotropy`, `render_scale`, `fps60`, `preset` para as próximas fases.
- **Presenter** (`runtime/gpu/presenter.cpp`):
  - a swap chain agora tem o tamanho da área cliente da janela (ou do monitor em tela cheia) e é
    redimensionada no `WM_SIZE` (`ApplyResize`, na thread da GPU; minimizar não muda o tamanho);
  - o quadro do jogo (1280x720) é copiado para `s_frame` e escalado por shader (`Compose`) para um
    retângulo 16:9 com faixas pretas; o menu ImGui é desenhado depois, na resolução da janela.
- **`runtime/gpu/postfx.cpp`** + `shaders/postfx.hlsl`:
  - passes bilinear, FSR 1 EASU (escala) e RCAS (nitidez; `stops = 2*(1 - nitidez/100)`);
  - pixel shaders sobre um triângulo de tela cheia, compilados pelo DXC na inicialização;
  - o HLSL e os headers da AMD (`third_party/fsr1`, MIT, FidelityFX-FSR v1.0.2) entram no exe como
    texto (`tools/cmake/embed_text.cmake` → `build/generated/postfx_embedded.cpp`);
  - se o FSR falhar ao compilar, cai para bilinear; se nada compilar, volta ao modo antigo (swap chain
    do tamanho do quadro, cópia direta).
- **Medição:** timestamps de GPU (início do quadro do renderizador, escala, fim) → linha
  `[gpu] gpu ms per frame: frame X scale Y (FSR 1, 1280x720 -> WxH)` a cada 60 quadros.
  - GTX 1050 Ti: FSR 1 para 1920x1080 ≈ 0,8 ms, bilinear ≈ 0,1 ms.
- **Menu de pausa → Opções:** "Escala da imagem" (Bilinear / AMD FSR 1) e "Nitidez (FSR)", valendo na hora.
- **Testes:** `bakugan-test.ps1 -Full` grava prints no tamanho real da janela (para comparar nitidez).
  - Rodadas sem erros nem underruns em: title; arena r1 em janela 1782x1032 com FSR e com bilinear;
    tela cheia 1920x1080; redimensionar, janela alta (faixas pretas), maximizar, minimizar e restaurar
    durante o jogo; menu aberto com a janela maximizada e restaurada.
  - O visual "posterizado" da água/céu ampliado é o próprio quadro de 1280x720 (igual antes da mudança na
    mesma escala); melhora só com a escala interna (fase 4).

### Feito: filtro anisotrópico + MSAA da cena resolvido como no hardware (2026-12-15)
- **Anisotrópico** (`[graphics] anisotropy`, padrão 8x; menu de pausa e launcher): samplers lineares
  viram `D3D12_FILTER_ANISOTROPIC`. O nível faz parte da chave do cache de samplers, então a mudança
  no menu vale no próximo uso. Custo medido: dentro do ruído (< 0,3 ms/quadro).
- **Resolve com média das amostras:** o resolve escalado usava sempre a amostra 0. O jogo pede
  `copy_sample_select = 01` (média das 2 amostras) no resolve da cena 3D (1120x584, MSAA 2x) — agora o
  blit segue o campo (amostra única, média de 2 ou de 4, regras do `SanitizeCopySampleSelect` do Xenia;
  profundidade nunca é média). É o anti-aliasing original do jogo: bordas do tabuleiro e linhas do chão
  menos serrilhadas. `BAKUGAN_RESOLVE_POINT=1` volta ao comportamento antigo (comparação).

### Feito: 60 fps interpolado + contador de FPS + apresentação sem espera (2026-12-15)
- **Opção** `[graphics] fps60` (padrão desligado; menu de pausa e launcher). A lógica, o áudio e os vídeos
  continuam a 30 fps (`Host audio sync … speed 1.000`); só a tela ganha um quadro intermediário.
- **Como funciona** (`renderer.cpp`, `InterpolatedFrame`):
  - o quadro guarda todas as suas command lists (pool `s_listPool`) e, por draw, uma chave (hash VS/PS,
    endereço do fetch, primitiva + contagem, VTE) e o ponteiro das constantes de VS no upload ring;
  - depois do quadro real: espera a GPU, casa cada draw com o do quadro anterior pela chave e grava no
    ring a média 50% das constantes de VS (registros que "saltam" mais de 75% do valor não misturam);
  - corte de cena (sem quadro anterior, < 50% casados ou > 25% com salto) → só o quadro real;
  - uma lista de restauração copia o quadro real para o presenter (`PresenterRealFrameTarget`) e volta
    cada recurso ao estado do início do quadro (`s_frameStartStates`, gravado em `Transition`); depois as
    mesmas listas são reexecutadas → quadro intermediário, apresentado na hora e **sem esperar a GPU**;
  - o quadro real vai para a thread de ritmo do presenter (`PresenterQueueFrame`, timer de alta
    resolução, meio intervalo depois, 8–25 ms).
  - Validação: dump `BAKUGAN_PRESENT_DUMP=<s>:<n>` (quadros apresentados em `userdata/present_dump`,
    R = real da thread de ritmo, P = dado pelo renderizador). Na batalha, entre dois reais o fundo andou
    6 px e o intermediário ficou a 3 px de cada um; sem fantasmas, HUD estável.
  - Só misturam os registros que **andam de forma regular**: mesma direção e passo parecido (0,4x a 2,5x) com o do
    quadro anterior, componente por componente (`Steady`, `s_prevDelta`). Um valor que pula entre desenhos - a boca
    escolhida numa folha de bocas enquanto o personagem fala, o quadro de um sprite - ficava no meio do caminho entre
    dois ("a boca corre", pedaços de textura vizinhos); agora vai direto para o valor novo (2026-12-22).
    A boca fala andando em passos iguais pela folha (registro 148 = `(1, 1, 0.25, -0.75)`: escala e lugar na folha,
    0.5 → 0.25 → 0), o que parece movimento regular: por isso um valor que sai de um múltiplo exato de 1/32 e cai em
    outro, pulando uma casa ou mais, nunca mistura (`Swapped`). Conferido com `BAKUGAN_PRESENT_DUMP` no quarto:
    60 quadros apresentados, nenhuma boca cortada.
  - Limitação: animações de menu/UI que mudam os **vértices** (não as constantes) saem iguais ao quadro
    real (nos menus: 99% casados, 0% misturados) — interpolar vertex buffers fica para depois.
- **Proteção de velocidade** (os quadros extras nunca podem deixar o jogo lento):
  - janelas de 1 s com a taxa do jogo, sem contar quadros > 100 ms (carregamento, save);
  - janela < 27,5 fps com o 60 fps ativo → pausa (2 s, dobrando até 120 s);
  - volta só com 3 janelas seguidas ≥ 29 fps **e** folga do command processor (tempo ocioso esperando o
    jogo, `CommandProcessorIdleTicks`) ≥ custo medido do quadro extra + 4 ms; o custo medido relaxa
    durante a pausa para ser medido de novo;
  - `BAKUGAN_FPS60_FORCE=1` desliga a proteção (diagnóstico).
- **Medições (Ryzen 5 2400G + GTX 1050 Ti):**
  - menus e seleção de arena: 59,4–59,8 apresentações/s com o jogo a ~30; custo do quadro extra ≈ 0–2 ms;
  - arena 3D e batalha: o jogo já fica a 25–28 fps **sem** o 60 fps (limite de CPU do jogo, o command
    processor fica ~9 ms ocioso por quadro); com a interpolação forçada cai a 13–17 fps → a proteção
    mantém desligado. Em CPU mais rápida a batalha deve ter folga.
  - logs: `[gpu] 60 fps: X of Y frames interpolated …`, `[gpu] 60 fps timing per frame …`,
    `[gpu] 60 fps paused/resumed …`, `[gpu] presents per second: … (game frames …)`.
- **Apresentação sem espera** (vale com e sem 60 fps): o `Swap` não espera mais a GPU terminar o quadro;
  o `BeginFrame` seguinte espera (`WaitReplayDone`) antes de reaproveitar listas, upload ring e recursos
  aposentados, e o presenter espera em `BeginList`/`ApplyResize` (`WaitPresented`). A etapa de
  apresentação no 3D caiu de ~9 ms para ~1 ms no thread da GPU. Os dumps de resolve ainda esperam.
- **Swap chain com 3 buffers:** com 2, o quadro intermediário às vezes esperava um buffer ainda na tela
  (até 16 ms).
- **Contador de FPS** (`[graphics] fps_counter`, F3 no jogo, menu de pausa, launcher): canto superior
  esquerdo, "Jogo NN fps" (quadros do jogo) e "Tela NN fps" (apresentações).

### Plano: interpolação melhor a 60 fps e depois 120 fps (aprovado 2026-12-23)
Limitações do método atual (acima): (1) `WaitGpu` antes de misturar (as constantes são reescritas no lugar)
→ na batalha a proteção desliga o 60 fps neste PC; (2) `Steady` não mistura o 1º quadro de um movimento, a
aceleração forte nem o 1º quadro depois de um corte; (3) decisão por registro, não por matriz (matriz torta
por um quadro); (4) média linear encolhe o que gira rápido; (5) casamento pelo endereço do vertex buffer
deixa partículas/UI dinâmica sem par; (6) vértices animados não interpolam; (7) ritmo da apresentação
depende do tempo do quadro real.
- **Fase 0 — medir:** motivos de rejeição por cena (sem par, pulo, `Steady`, `Swapped`, corte), histograma
  do intervalo entre apresentações, conjunto fixo de cenas com `BAKUGAN_PRESENT_DUMP` (menus, quarto com
  fala, seleção de arena, lançamento, Gate Card, câmera da batalha) = referência "antes".
- **Fase 1 — sem espera da GPU (base do 120):** draws leem as constantes de VS de um buffer DEFAULT que recebe
  uma cópia antes de cada execução (`[cópia reais][listas][cópia misturadas][restauração][listas]`, uma
  submissão); mistura só nos registros usados, pula draws sem mudança, SIMD. Meta: quadro extra < 2 ms de CPU.
- **Fase 2 — qualidade:** classificar constantes pelo fluxo no microcódigo (posição → sempre mistura; só
  texcoord → regra de folha/boca; cor/fade → mistura); agrupar por matriz (`dp4` da mesma entrada); slerp
  quando mundo vier separado da projeção; casamento de reserva sem endereço; regra de pulo revista e motivo de
  cada corte no log; conferir efeitos que leem o quadro anterior.
- **Fase 3 — vértices animados** (depois do 120): misturar a posição dos vértices de draws casados.
- **Fase 4 — ritmo:** apresentar por horário (frações iguais do intervalo suavizado), alinhado ao vblank.
- **Fase 5 — 120 fps:** `fps_target` 30/60/120/Auto; N intermediários (α = i/(N+1)) numa submissão, cada um
  na sua textura, fila na thread de ritmo; proteção em degraus 120 → 60 → 30; cada execução ≤ ~8 ms de GPU.
  Depois: 144 Hz/VRR com α pelo horário do vblank.

#### Fase 0 feita (2026-12-23): medições
- **Ferramentas:** linha `[gpu] 60 fps why not: …` junto das estatísticas (draws com/sem par, quantos parariam sem o
  endereço do vertex buffer, motivo de cada corte de cena, motivo de cada registro não misturado);
  `BAKUGAN_FPS60_STATS_FRAMES=<n>` (padrão 300); `BAKUGAN_FPS60_TRACE=1` lista os registros que mais pulam /
  mudam de direção / de velocidade com os últimos valores; `[gpu] present pacing: …` a cada 10 s (histograma do
  intervalo entre Presents, média, dispersão, p95 e "N frames over M refreshes" do DXGI). Resumo em tabela:
  `tools\venv\Scripts\python.exe tools\scripts\test\ipstats.py <bakugan.log>`.
- **Rodadas** (`arena r1`, configurações do usuário: escala 150%, SMAA, VSync; `BAKUGAN_FPS60_FORCE=1`):
  `test_runs\arena_r1_fase0_force_*`, `…_fase0_trace_*`, `…_fase0_dump_*` (dump de 16 quadros aos 104 s +
  `dump_sheet.png` = referência "antes").
- **Menus:** 95–100% dos draws casados, mas **0 com constantes em movimento** — as animações de menu são por
  vértice; o 60 fps não muda nada neles (Fase 3 é o que daria efeito ali). Ritmo: 85% dos intervalos em 14–19 ms,
  ~10% em 10–14; ~1,5% dos refreshes repetem quadro (595 quadros em 604 refreshes).
- **Arena 3D (forçado):** só **11–21 de 60** quadros interpolados; os cortes são quase todos "many jumps"
  (36–49 por 60 quadros). Registros em movimento: 40–56% misturados, 19–28% rejeitados por "mudou de
  direção" e 24–29% por "mudou de velocidade". Draws sem par: 1–3% (o casamento não é o problema).
  - **Pulo falso:** a regra "mudou mais de 75% do tamanho" pega translação que passa perto de zero
    (`c16 (…, -4.12) → (…, 0.08)` com a rotação quase igual) e câmera rápida (`c7 w 5.4 → 26.6`); direções que
    viram de verdade (`c200–c224`, partículas/luz) também contam e empurram o quadro todo para "corte".
  - **Ossos:** `c53–c102` são matrizes de ossos 3x4 (escala ~0,033, translação ~35); componentes minúsculos
    (0,0062 → 0,0062187) trocam de direção ou de ritmo e o registro inteiro fica sem mistura → personagem a 30.
  - **GPU:** quadro real 23–26 ms + intermediário 20–22 ms na 1050 Ti a 150% → o limite ali é a GPU (o jogo
    cai a 11–18 fps forçado; 249 quadros em 572 refreshes). A 120 fps nessa escala não cabe; medir a 100%.
- **Conclusão para as próximas fases:** (a) a regra de pulo deve medir o passo contra a escala do objeto (parte
  3x3), não contra o próprio valor, e o corte de cena deve olhar a câmera, não a contagem de draws; (b) `Steady`
  deve ignorar componentes de passo desprezível (e na Fase 2 ser trocado pela classificação por shader);
  (c) Fase 3 sobe de importância para os menus.

#### Correções rápidas feitas (2026-12-23), antes da Fase 1
- **Pulo com histórico:** um componente que muda mais de 75% do tamanho do registro só é pulo se **não** andou
  do mesmo jeito no quadro anterior (`Steady` contra `s_prevDelta` do par) — câmera rápida e translação
  passando por zero viram movimento.
- **Corte de cena** quando mais da metade dos draws **em movimento** pula (`jumps * 2 > matched - still`), em vez
  de 25% de todos os casados (interface parada não conta; partículas que pulam só ficam no valor novo).
- **`Steady` ignora componentes desprezíveis** (passo < 1% do maior valor do registro); a troca de folha
  (`Swapped`) continua testada antes, em todos os componentes.
- **Resultado** (`test_runs\arena_r1_fix1_trace_*`, mesmas condições): arena **52–59 de 60** quadros
  interpolados (antes 11–21), registros misturados **88–96%** (antes 40–56%), cortes 0–5 por 60 quadros.
  Dump aos 104 s (`dump_sheet.png`, `mouth_sheet.png`): braço/mão no meio entre os reais, boca vai direto de
  fechada para aberta, olhos sem meio-termo, sem fantasmas.

#### Fase 1, 1ª tentativa (2026-12-23): o plano original não vale — redesenho
- **Tentado:** constantes de VS de cada draw num slot de um buffer da GPU, preenchido por cópias na fila (prólogo
  antes de cada envio; cópia dos misturados na lista de restauração), sem `WaitGpu`.
- **Por que não serve:** a camada de validação (`BAKUGAN_D3D12_DEBUG=1`, nova) acusou **error 553** — o D3D12
  não deixa executar uma command list de novo enquanto a execução anterior dela não terminou na GPU. O
  `WaitGpu` antes do quadro intermediário existe por isso também, não só pelas constantes. Revertido; sem o
  erro depois (`test_runs\arena_r1_fase1b_debug_*`). Pelo mesmo motivo, 3 intermediários (120 fps) não podem
  reexecutar as mesmas listas em sequência sem esperar a GPU entre um e outro.
- **Mantido:** cópia das constantes na CPU no momento do draw (`s_frameVs`); a mistura não lê mais a memória de
  upload (write-combined): **5,2–5,6 ms → 0,7–1,0 ms** por quadro na arena (`…_fase1b_*`). Os timestamps de GPU só
  são resolvidos depois de escritos (sumiu o error 1319 do 1º quadro).
- **Custo que sobra no thread da GPU** (arena, 150%, forçado): espera do quadro real 4–6 ms + mistura ~1 ms + espera
  do intermediário no começo do próximo quadro 5–6 ms ≈ 11 ms, com 9–11 ms de folga → a proteção ainda pausa.
- **Novo desenho da Fase 1:** gravar as listas do(s) intermediário(s) **junto** com as do quadro real (cada
  comando vai para K+1 listas, um alocador por lista; o `SetGraphicsRootConstantBufferView(0, …)` de cada lista
  aponta para a sua cópia das constantes, escrita no fim do quadro antes do envio). Listas diferentes → sem
  error 553, sem `WaitGpu`, e 120 fps = K = 3. Queries de tempo e dumps de resolve só na lista real.

#### Fase 1 feita (2026-12-23): intermediário gravado junto com o quadro real
- **Como:** `s_list` virou um `Recorder` (`renderer.cpp`) que repete cada comando na lista real e nas listas do(s)
  intermediário(s) (`s_replay[k]`: alocador, pool e listas próprios; `kMaxReplays = 3`). Única exceção:
  `SetVsConstants` — cada lista do intermediário lê a sua cópia das constantes de VS (alocada no upload ring no
  draw, já com os valores reais); no fim do quadro só os draws misturados são sobrescritos (α = (k+1)/(K+1)).
  `FlushMidFrame` fecha e guarda as listas do intermediário e abre outras; o envio é
  `[restauração][listas do intermediário][timestamps]` logo atrás do quadro real, sem esperar a GPU.
  Queries e dumps vão para todas as listas (com dumps não há intermediário).
- **Gravação só quando serve:** `ReplaysWanted()` no `BeginFrame` = 0 com 60 fps desligado ou com a proteção em
  pausa (antes do fim da pausa); a proteção continua avaliando as janelas todo quadro. Falha ao criar lista ou
  cópia → `s_replayBroken`, quadro normal.
- **Validação:** `BAKUGAN_D3D12_DEBUG=1` sem nenhum erro (`test_runs\arena_r1_fase1c_debug_*`); dump aos 104 s com a
  câmera descendo: cada intermediário entre os dois reais (`…_fase1c_*\dump_sheet.png`).
- **Resultado:** espera do quadro real no thread da GPU **4–6 ms → 0,1 ms**. Com escala 100% (sem forçar,
  `…_fase1c_guard100_*`): a proteção **não pausou** na arena; jogo 26–30 fps, tela ~55 fps, 46–59 de 60
  quadros interpolados (antes a proteção desligava o 60 fps nessa cena). Com 150% + SMAA a GPU (1050 Ti) não dá
  conta: quadro real 17–20 ms + intermediário ~11 ms por quadro do jogo — a proteção decide.
- **Pendente:** mistura sobe a 2–4 ms em cenas com ~300 draws (percorre os 256 registros de cada draw) → Fase 2
  (só os registros usados pelo shader, SIMD).

#### Fase 2 feita (2026-12-23): rotações, matrizes inteiras e custo da mistura
- **Medido antes** (`test_runs\battle_r1_fase2_medir_*`, partida real com lançamentos, 100%, forçado): 20–55% dos
  draws misturados tinham alguns registros deixados no valor novo (~10 por draw: linhas de ossos que mudaram de
  direção) → matriz torta no intermediário; linhas que giram encolhiam com a média linear — em geral ~1%, mas em
  trechos do lançamento / Bakugan rolando até 25–91%.
- **Linha de rotação** = xyz mudou mas o comprimento ficou (±0,2%): rotação do objeto ou da câmera (a linha de
  P·V·W mantém o comprimento quando W ou V giram); sprite/boca de folha não faz isso. Ela é **sempre misturada**
  (só a troca de folha, `Swapped`, ainda vale) e volta ao **comprimento** interpolado depois da média (na metade
  é exatamente a interpolação esférica da linha). Linha que girou **mais de 90°** num quadro (produto escalar
  negativo): o draw inteiro fica no valor novo (não dá para saber o sentido). Resultado
  (`…_fase2_rot_*`): registros misturados 99–100%, draws com matriz parcial 3–23% (antes 20–55%).
- **Custo:** bits por draw com os registros que mudaram (só eles são vistos na comparação e na mistura), buffers
  mantidos entre quadros (`s_prevMoved`, `s_deltaSpare`), comprimentos ao quadrado, escrita direta só dos
  registros misturados na cópia de cada lista, contadores locais. Partida com ~400 draws/quadro: **~9,3 ms →
  ~3,3 ms** (`…_fase2_custo4_*`; linha `[gpu] 60 fps blend cost …`). Sobra ~58 ns por registro em movimento;
  se precisar, dividir a mistura em 2 threads.
- **Não feito, com motivo:** classificação pelo microcódigo do shader (as linhas de rotação resolvem a maior parte:
  99–100% misturados; o tradutor não tem metadados de uso das constantes — seria um analisador novo); casamento de
  reserva sem endereço (draws sem par 1–5%, e só ~5% deles achariam par assim); efeitos que leem o quadro anterior
  (nenhum defeito nos dumps de menu, arena e batalha).

#### Fase 4 feita (2026-12-23): ritmo das imagens (pacing)
- **Medido:** os quadros do jogo chegam ao `Swap` quase sempre **< 4 ms** (com GPU pesada, 4–8 ms) depois do vblank
  emulado (`kernel/video.cpp`, agenda exata de 16,667 ms); entre um quadro e outro passam 2 vblanks, às vezes 1
  ou 3 (o jogo recupera um atraso). O tempo de chegada em si varia mais (mistura, CPU) — por isso a 1ª tentativa
  (grade que segue a chegada, PLL) quase não melhorou (`…_fase4a/4b_*`).
- **Como ficou:** cada imagem recebe o **tempo emulado** que ela representa — a real, o vblank do seu quadro; a
  intermediária, o vblank anterior — e é mostrada um **atraso fixo** depois. Os tempos dos vblanks emulados vêm da
  grade ideal (o thread acorda até ~1 ms atrasado, nunca adiantado; grade nova se os vblanks pararam, ex. menu de
  pausa). O atraso cobre a intermediária pronta na GPU (90º percentil dos últimos 64 quadros, medido com os
  timestamps + `GetClockCalibration`), ~2 ms do scaler e ¼ de refresh; sobe na hora, desce um refresh por vez
  depois de 3 s sobrando (cada mudança custa uma imagem repetida ou descartada). Cada imagem é apresentada **no
  meio do refresh** anterior ao vblank da tela em que deve aparecer (vblank e período do DWM,
  `DwmGetCompositionTimingInfo`; `IDXGIOutput::WaitForVBlank` voltava na hora aqui). Duas imagens no mesmo
  refresh: a intermediária sai; uma real vai um refresh depois.
- **Presenter:** fila com hora marcada (2 conjuntos × 4 vagas; `PresenterQueueTarget` / `PresenterQueueFrames`),
  servida pelo thread de pacing; ele espera a GPU **fora** da trava (senão o thread da GPU do jogo esperava junto e
  o jogo caía para ~15–25 fps). Corte de cena (quadro sem intermediária) também passa pela fila
  (`PacedRealFrame`). A mesma fila serve a fase 5 (3 intermediárias).
- **Resultado** (batalha r1, 100%, forçado, com o launcher aberto usando ~9% da GPU nos dois): intervalos entre
  apresentações no refresh certo (14–19 ms) **97–98%** (antes 78–81%); nos menus 98–99% (antes ~85%); o resto é
  quase só buraco exato de 1 refresh (30–36 ms) quando o próprio jogo leva 3 vblanks. Na tela (DXGI): ~598/602
  refreshes com imagem nova. Jogo a 28–31 fps (antes 23–27 na mesma condição). Custo: **atraso de ~41 ms** do vblank
  emulado até a tela (~10 ms a mais que antes) — a margem do 90º percentil e do ¼ de refresh.
- Camada de depuração: 0 erros (o callback agora conta erros e avisos separados e ignora os avisos 820/821 de
  valor de clear, que enchiam o limite e podiam esconder erros). 150% sem forçar: o guarda de velocidade pausa
  como antes; 60 fps desligado: normal. Log: `[gpu] 60 fps pacing: …` e `60 fps arrival after the emulated vblank …`.
- Monitor do usuário: o DWM informa refresh de 16,668 ms (60 Hz).

#### Fase 5 feita (2026-12-23): 120 fps
- **Opção** `[graphics] fps_target` = 30 / 60 / 120 (menu de pausa e launcher: "Quadros por segundo"). `fps60` continua
  sendo gravado (1 se > 30) e é lido quando `fps_target` não existe (configurações antigas abrem em 60).
- **Intermediárias por quadro:** 60 → 1, 120 → 3 (t = ¼, ½, ¾; `kMaxReplays = 3`). Com VSync, no máximo o que a tela
  mostra: refreshes por quadro do jogo − 1 (tela de 60 Hz: 1; 120/144 Hz: 3), vindo do DWM e consultado 1×/s.
- **GPU:** cada intermediária tem sua lista "depois" (copia a imagem para a vaga da fila e devolve os recursos ao
  estado do início do quadro para a próxima): `restore, replay0…, depois0, replay1…, depois1, replay2…, depois2`.
  As listas "depois" dividem um alocador (criadas e fechadas uma por vez: lista nova nasce gravando — criar 3 de
  uma vez falhava). Timestamps por lista (real 0/1, intermediária k 2+2k/3+2k) e resolve por N.
- **Ritmo:** as imagens dividem igualmente o tempo emulado desde o quadro anterior (30 fps: 8,3 ms com 3
  intermediárias); o atraso cobre a intermediária que mais precisa (pronta + distância até a real); a real é
  agendada primeiro e as intermediárias de trás para frente, cada uma com um refresh só dela (senão sai). Sem VSync
  as imagens vão no horário exato (sem refresh).
- **Guarda de velocidade em degraus:** jogo < 27,5 fps com 3 intermediárias → **120 → 60** (10 s, dobrando até 300 s);
  volta para 120 depois de 10 s a 30 fps com folga para o dobro do custo; com 1 intermediária, pausa como antes.
- **Medido** (batalha r1, 100%, tela de 60 Hz, então 120 sem VSync): partes leves **117–119 imagens/s**, ~95% dos
  intervalos em 4–10 ms; imagens capturadas P P P R em sequência, com passos regulares. Na batalha pesada, 3
  intermediárias não cabem na GTX 1050 Ti (o jogo cai para 12–16 fps forçado); sem forçar, a guarda desceu para 60,
  voltou para 120 e desceu de novo, como planejado. 120 com VSync numa tela de 60 Hz: 1,00 intermediária por quadro.
  Camada de depuração a 120: 0 erros. 30 fps: normal.
- **Ruído nas medidas:** três processos `pagentactivationruntimestarter.exe` (abertos desde 22/12) usam ~1 núcleo
  cada; nas rodadas da noite de 23/12 a parte só de CPU (mistura, tradução) ficou 2–3× mais lenta e o jogo caiu para
  17–21 fps na batalha **também com a versão da fase 4** (`…_fase4_ref_*`) — não é regressão. Comparar sempre A/B
  na mesma hora.

### Feito: anti-aliasing da cena 3D (FXAA / SMAA) (2026-12-15)
- **Opção** `[graphics] aa`: 0 desligado (padrão), 1 FXAA, 2 SMAA. Menu de pausa (vale na hora) e launcher.
- **Onde:** no `render::Resolve`, logo depois do resolve da cena 3D — o primeiro resolve de cor do quadro
  vindo de superfície MSAA com pelo menos 640x360 (no jogo: 1120x584 a partir da superfície 2x,
  `copyctl=00100040`; menus e batalha). A interface é desenhada depois, em outra superfície, então
  texto e HUD não passam pelo filtro (medido: diferença 0 nos pixels do HUD).
- **Como:** a cena é copiada para uma textura temporária e o filtro escreve de volta no resolve:
  - FXAA: implementação própria (bordas por luminância, busca ao longo da borda, termo sub-pixel), com
    limiares conservadores (0,166 / 0,0833) porque as texturas do jogo têm muito ruído;
  - SMAA 1x preset High: `third_party/smaa` (MIT, iryoku/smaa 71c806a), `SMAA.hlsl` embutido como texto e
    compilado com `SMAA_CUSTOM_SL` (o caminho HLSL 4 declara samplers com sintaxe do Effects, que o DXC
    não aceita); tabelas `AreaTex.h`/`SearchTex.h` enviadas uma vez; 3 passes (bordas → pesos → mistura);
  - se o SMAA falhar (compilação/pipeline), cai para FXAA.
- **Diagnóstico:** `BAKUGAN_AA_DEBUG=1` pinta de magenta os pixels em que o FXAA atua (SMAA: mostra os
  pesos). Comparação: dump de resolves (`BAKUGAN_NATIVE_LOG_AT` + `BAKUGAN_NATIVE_DUMP_RESOLVES`) da
  arena 3D aos 108 s com cada modo, recortes ampliados — SMAA tira os degraus das diagonais do
  tabuleiro sem borrar pedra/água; FXAA suaviza menos.
- Observação: na tela de seleção de arena o resolve da cena está preto (a prévia é imagem pronta), então
  ali o filtro não muda nada.
- `tools/cmake/embed_text.cmake` agora escreve literais `'\xNN'` (o SMAA.hlsl tem bytes UTF-8 em
  comentários, que estouravam o `char`).

### Feito: resolução interna 1x a 4x (2026-12-15)
- **Opção** `[graphics] render_scale` em %: 100 (padrão), 150, 200, 300, 400 → quadro do jogo 1280x720,
  1920x1080, 2560x1440, 3840x2160, 5120x2880. Menu de pausa (vale no quadro seguinte) e launcher.
- **Como** (`renderer.cpp`, fator S em quartos: `s_scale4` 4/6/8/12/16): os alvos de EDRAM já eram texturas na
  grade de amostras (MSAA 2x = altura dobrada); a escala multiplica essa grade por S. Viewport (`g_NdcScale`),
  scissor, resolves (tamanho; a média das amostras continua 2:1 sobre a grade maior) e o front buffer seguem S.
  Os pixels por amostra não mudam o desenho, então nenhum shader do jogo precisa de exceção.
- **Texturas vindas de resolve** guardam a escala com que foram feitas (`Resolved::scale4`); o índice do
  descritor leva a escala nos bits 20+ e o shader (`shader_compiler.cpp`, função injetada `TexDims`) tira esses
  bits e devolve o tamanho do console. Assim offsets em texels do `tfetch`, pesos bilineares (`getWeights2D`)
  e bicúbico continuam em texels do console (bloom/desfoque com o mesmo raio). Posição de pixel (param gen /
  VPOS) anda em passos de 1/S dentro do pixel do console (`g_PixelScale.zw`).
- **Memória:** em 1x os alvos ocupam a altura toda da EDRAM como antes; com escala começam com 256 linhas e
  crescem (`EnsureRows`, cópia do conteúdo; profundidade recomeça limpa) até a área usada pelo scissor/resolve.
  4x na arena: ~1 GB de alvos (a altura toda seria ~2,5 GB). Log: `[gpu] render target ... grows`.
- **Troca ao vivo:** no início do quadro todos os alvos são descartados e recriados no novo tamanho (o jogo
  limpa e redesenha tudo a cada quadro; views RTV/DSV/SRV reaproveitadas). Teste:
  `BAKUGAN_RENDER_SCALE_AT=<s>:<%>[,...]` (segundos desde o 1º quadro).
- **Saída:** o presenter aumenta o `s_frame` para o tamanho do quadro. Quadro maior que a janela = supersampling:
  passe `PASS_DOWNSAMPLE` (`postfx.hlsl`, média da área de cada pixel de saída); menor = FSR 1/bilinear.
- **Verificado:**
  - 1x sem mudança;
  - arena r1 em 1,5x/2x/3x/4x: sequência de telas igual à de 1x (capturas a cada 1 s), contorno, bloom,
    desfoque de fundo, água e HUD certos, 0 erros;
  - trocas ao vivo 1,5x→3x→1x→2x: 0 erros;
  - 2x com 60 fps forçado: 0 erros;
  - batalha em 1,5x + SMAA: SMAA na cena de 1680x876, 0 erros, áudio normal;
  - abertura em 2x: 0 erros.
- **Custo na GTX 1050 Ti** (arena, janela 720p): 1x ~25 fps (limite de CPU), 2x ~21, 4x ~15. Em placa mais
  forte, 2x/3x devem ficar nos 30 do jogo.

### Feito: presets gráficos + menu de pausa em páginas + ícones trocados ao vivo (2026-12-15)
- **Presets** (`vestroia::ApplyGraphicsPreset`, `common.cpp`; `[graphics] preset`), no launcher ("Qualidade
  gráfica") e no menu de pausa ("Qualidade"):

  | Preset | Resolução interna | Escala | AA | Anisotrópico |
  |---|---|---|---|---|
  | Baixo | 1x | bilinear | desligado | desligado |
  | Médio | 1x | FSR 1 | FXAA | 4x |
  | Alto | 1,5x | FSR 1 | SMAA | 8x |
  | Ultra | 2x | FSR 1 | SMAA | 16x |

  Mexer à mão numa dessas opções muda para "Personalizado". 60 fps, VSync e tela cheia ficam fora dos
  presets (escolha do jogador).
- **Menu de pausa:** Continuar / Gráficos / Controles e som / Conquistas / Marcar problema / Sair.
  - **Gráficos:** qualidade, resolução interna, AA, anisotrópico, escala, nitidez, 60 fps, contador,
    tela cheia, VSync; tudo vale na hora.
  - **Controles e som:** ícones dos botões, controles = jogador 1, volume, áudio acompanha o FPS, aviso e
    idioma das conquistas, tema do menu.
  - A janela tem altura máxima de 96% da tela, e páginas maiores rolam.
- **Ícones ao vivo:** trocar "Ícones dos botões" (Automático / Xbox / PlayStation) muda na hora as dicas do
  menu e os ícones nas texturas do jogo. As texturas de ícones são conferidas a cada quadro com
  `icons::ModeSalt()` na chave, e `Save()` chama `icons::ReloadSettings()`.
  - Verificado em batalha pelo teclado (Esc, setas, Enter): RT → R2 e R2 → RT na hora.
  - Preset "Alto" escolhido no menu: 1,5x + SMAA no quadro seguinte. 0 erros.

### Feito: teclado e mouse (2026-12-16)
O teclado e o mouse não imitam só o controle: o mouse aponta direto onde o jogo guarda uma posição ou um ângulo.
- **Arquivos:** `common/keyboard.*` (teclas, opções, captura da tecla nova), `runtime/input/kbm.*` (mensagens da janela →
  controle virtual do jogador 1), `runtime/hooks/mouse_aim.cpp` (ganchos do jogo), `runtime/input/pointer.*` (ponteiro),
  `common/input_ui.h` (página de opções, a mesma no launcher e no menu Esc), `runtime/gpu/key_icons.*` (arte das teclas).
- **Situação (`Context`)**: os ganchos marcam a cada quadro o que o jogo está fazendo, e cada tecla muda de função com isso.

  | Função | Situação |
  |---|---|
  | `sub_822DA208` | tela de início: qualquer tecla ou botão (também do controle) vira A |
  | `sub_822513F8` | escolher o Bakugan |
  | `sub_8226DF18`, `sub_8226E638` | lugar da Gate Card |
  | `sub_82257F18` | mira do lançamento: o movimento do mouse soma no ângulo, com os limites do jogo |
  | `sub_8224F598` | força |
  | `sub_8223C788` | guiar |
  | `sub_822BD248` / `sub_822BF8D0` / `sub_822C8408` | Power / Shooting / Timing Battle |
  | `sub_823AC870` | leitura do controle: aqui a posição do mouse entra no cursor do jogo (1280x720) |
- **Menus:** o jogo (que veio do Wii) ainda testa qual item está embaixo do cursor; só faltava ligá-lo (`sub_823AD2B0`).
- **Escolha por minigame** e guiar: `[input] mouse_power/shooting/timing/driving`. As teclas sempre guiam; o mouse soma.
- **Teclas:** `[keys]` guarda só o que difere do padrão, por posição física (scan code).
- **Ícones:** estilo "teclado e mouse" (`icons=3`, ou automático pelo que foi usado por último). Cada ícone tem a situação
  a que se refere; a textura só é repintada quando a resposta muda. Imagens traduzidas são achadas pelo hash dos pixels
  da original.
- **Atraso** medido entre a leitura do comando e a entrega da imagem: 9 a 25 ms nos menus e na batalha (30 fps), menos de um
  quadro do jogo. Um toque mais curto que um quadro fica guardado até o jogo ler.
- **Testes:** `BAKUGAN_KBM_SCRIPT` (`kbm_test.h`) põe teclas e mouse dentro do jogo sem tocar nos de verdade; `a1`/`a2` é um
  jogador automático (`BAKUGAN_KBM_AIM_WAIT=<quadros>`: fica esse tempo parado na mira). `BAKUGAN_SETTINGS=<arquivo>` usa
  outro `settings.ini`. `run_shots.ps1` abre o jogo atrás das outras janelas e sem o foco (`BAKUGAN_TEST_BACKGROUND`),
  menos quando o jogo é entregue ao jogador (`-Release`/`-KeepOpen`) ou com `-Screen`; `bakugan-test.ps1 -User <pasta>`
  roda numa cópia do save.
- **Batalha, descobertas de 2026-12-19/20 (testes com o usuário):**
  - Força: "o medidor enche sozinho; RT escolhe a força; soltar RT lança quando os anéis alinham". Depois que RT é
    apertado o jogo para de chamar `sub_8224F598` (sem marca de Power) enquanto os anéis fecham: a situação Power fica
    enquanto o botão está segurado (`Frame`), senão o botão era solto por nós e o lançamento saía sozinho.
  - Escolher o Bakugan vale quando o A é **solto**: na escolha, o clique vira um A curto e, segurado, segue como a força
    (`s_carryFrom`, ~1/4 s; clique rápido só escolhe).
  - Zoom da mira: o jogo alterna a cada clique do L3 (`+76` do objeto da mira); aqui dura enquanto o botão está segurado.
  - Mira: o botão "Y GATE CARD" (só no modo história) abre a Gate Card completa (`sub_8226DF18`, escolhe carta e lugar);
    a versão só com a carta é `sub_8226E638` (troca com LB/RB; aqui também clique nas setas/na carta, ←/→, A/D).
  - O "Y" do botão GATE CARD não é o da folha de botões (`EC07092E…`): é um desenho próprio, na folha 1024x2048 dos
    textos da batalha ("Errou", "Vitória"…, 336,1471–368,1502). Como ela é traduzida, passa pelo caminho do texto
    nítido (`sharp::Register`) e só é achada pelos pixels da original: a linha `[sharp] … original pixels …` (com
    `BAKUGAN_TEX_LOG`) dá o valor para a tabela de `button_icons.cpp`. Para achar a textura de um desenho:
    `BAKUGAN_NATIVE_LOG_AT=<s>` registra um quadro inteiro (posição e coordenadas de cada desenho) e `BAKUGAN_TEX_LOG`
    dá o hash de cada endereço.
  - Power Battle no mouse: cada trecho de movimento (`kStep` 20 contagens) vira o analógico de lado, no máximo a cada
    2 quadros (o de um polegar rápido).
  - Tipo do minigame da batalha: `(batalha + 32)`, lido em `sub_822BB1D8` (0 Power, 1 Shooting, 2 Timing), copiado
    do byte `+9421` dos dados da batalha. Leitores da entrada: tabela do gerente em `0x82035B48` (provável: 7 segurado, 8
    apertado, 9 solto, 21 analógico esquerdo).
- **Corrigido junto:** clicar com o mouse no menu Esc derrubava o jogo (a trava do ImGui era pedida duas vezes quando o
  Windows avisava, na mesma hora, que o mouse foi solto).

## Story mode (2026-11-11)
- Travava no fundo vermelho após "Now Loading": o jogo pede o nome do jogador via `XamShowKeyboardUI`, mas o
  gerenciador de UI do sistema do jogo (`sub_823B7820`) só abre outra UI depois de ver `XN_SYS_UI = fechado`;
  só mandávamos isso uma vez no início, então após o seletor de dispositivo ficava "ocupado" (retorna 170 sem
  chamar o import). Agora toda UI do sistema transmite `XN_SYS_UI` aberto→fechado (`BroadcastNotification`).
- `XamShowKeyboardUI` abre uma caixa de texto do Windows (`runtime/kernel/text_prompt.cpp`), assíncrona
  (ERROR_IO_PENDING + overlapped completado no OK). Testes automáticos / `BAKUGAN_PLAYER_NAME` respondem direto.
- `XamInputGetKeystrokeEx` implementado (pad real via `XInputGetKeystroke`; pad roteirizado vira eventos).
- Referência: dá para dirigir o Xenia Canary real por teclado (`--keyboard_mode=1 --hid=keyboard`; A = `;`,
  START = `X`, Enter confirma a caixa de nome) — usado para descobrir a caixa "Name".

- XamShowKeyboardUI async: complete the overlapped, wait ~300 ms, then broadcast XN_SYS_UI closed. The game (sub_823B7A08) clears its 'keyboard pending' flag (state+20) on UI close and only reads the result while that flag is set; closing in the same instant hangs on the red screen. Test without a window: BAKUGAN_PROMPT_AUTO=<ms>.
