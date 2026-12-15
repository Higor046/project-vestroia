# Mapa do D3D estático do jogo (renderizador nativo, sem Xenia)

Objetivo: substituir a emulação da GPU Xenos (Xenia) por hooks nas funções do D3D do XDK que o jogo
linka estaticamente, renderizando direto em D3D12 com os shaders do XenosRecomp (`shaders_pc\`).
O Xenia continua como renderizador padrão até o nativo alcançar paridade
(seleção planejada: `BAKUGAN_RENDERER=native`).

## Ferramentas
- `tools\scripts\find_pm4_writers.py image.bin ppc_func_mapping.cpp` — funções que montam cabeçalhos
  PM4 tipo 3 (desenho, IM_LOAD, constantes, eventos). Mostrou o D3D em ~0x8263xxxx–0x8267xxxx.
- Rastreador de chamadas: `cmake -DBAKUGAN_D3D_TRACE=ON` (script `build\cfg_trace.cmd ON|OFF`).
  `tools\scripts\gen_d3d_trace.py ppc\ppc_func_mapping.cpp runtime\hooks\d3d_trace_gen.cpp [lo hi]`
  gera um hook para cada função da faixa (padrão 0x82630000–0x826A0000, 3792 funções; pula as que o
  runtime já sobrescreve). Saída `userdata\d3d_trace.txt` a cada 10 s: endereço, chamadas totais,
  chamadas **externas** (vindas de fora da faixa = API pública; detectado por profundidade por thread,
  porque `skip_lr = true`) e 6 amostras de r3–r8/f1 com o nº do swap.
- `tools\scripts\disfunc.py image.bin ppc_func_mapping.cpp addr[,addr] [max]` — desmonta funções inteiras.
- `tools\scripts\classify_d3d.py image.bin ppc_func_mapping.cpp d3d_trace.txt` — tamanho, stores
  relativos ao device, chamadas e amostra de argumentos; `annotate_d3d_regs.py register_table.inc <saída>`
  acrescenta o nome do registrador Xenos de cada store no espelho.
- Rodada de referência (2026-11-11, ~185 s até a batalha): `build\d3d_classify2.txt`; 352 funções
  chamadas, ~110 chamadas pelo jogo.

## Device (`IDirect3DDevice9`, guest 0x40008900; também é o user data da interrupção da GPU)
O D3D do XDK guarda o estado como **valores de registradores Xenos** + bits de sujeira; o envio ao
ring buffer acontece no desenho (flush em `sub_8264BA18`/`sub_8264C4B0` via `sub_82666330`,
`sub_826666C8`, `sub_82667508`, `sub_82665F98`, `sub_82666570`).
| Offset | Conteúdo |
|---|---|
| +0x00, +0x08 | máscaras de sujeira das constantes ALU (0x4000–0x43FF, 0x4400–0x47FF) |
| +0x10 | máscara de sujeira dos blocos de registradores abaixo (bits 0–11 → 0x2200, 12–16 → 0x2180, 22–42 → 0x2100, 42–57 → 0x2000) |
| +0x18 | sujeira de fetch constants (32 bits baixos) e do bloco 0x2280 (bits 34–54) |
| +0x20, +0x28 | outras máscaras (+0x28 testado contra +0x10 antes de `sub_82665F98`) |
| +0x780 | espelho das constantes float 0x4000–0x43FF |
| +0x1780 | espelho 0x4400–0x47FF |
| +0x2880 | espelho a partir de 0x2000 (RB_SURFACE_INFO, RB_COLOR_INFO, RB_DEPTH_INFO, …) |
| +0x28CC | espelho a partir de 0x2100 |
| +0x2920 | espelho 0x2180–0x2184 (SQ_*) |
| +0x2934 | espelho 0x2200–0x220B (RB_DEPTHCONTROL, RB_BLENDCONTROL0, RB_COLORCONTROL, …, PA_SU_SC_MODE_CNTL) |
| +0x2964 | espelho a partir de 0x2280 |
| +0x2ED8 | ponteiro do objeto de shader/declaração definido por `sub_82650C10` |

## Funções identificadas (rodada de referência)
Confiança: **A** = confirmado pelo código; **B** = pelos registradores/argumentos; **?** = hipótese.
| Função | Chamadas externas | Identificação | Conf. |
|---|---|---|---|
| sub_82640D30, 82640D60, 82641A20, 826424C8 | 4–6 mil | SetRenderState → PA_SU_SC_MODE_CNTL (cull/fill/offset) | B |
| sub_82640D90, 826412C8 | 9–100 mil | SetRenderState → RB_COLORCONTROL (alpha test/ref) | B |
| sub_82640E40 … 826411D0 (8 funções) | 4–19 mil | SetRenderState → RB_BLENDCONTROL0–3 (blend ops/fatores) | B |
| sub_826414D0, 82641510, 82641540, 826415F0 | 6–100 mil | SetRenderState → RB_DEPTHCONTROL (z enable/func/write, stencil) | B |
| sub_82641790, 826417B0, 826417D0 | 4 mil | SetRenderState → RB_STENCILREFMASK | B |
| sub_82641A70 | 4,5 mil | SetRenderState → RB_COLOR_MASK (color write enable) | B |
| sub_82642058, 82641850 | 4 mil | SetRenderState → PA_CL_CLIP_CNTL / PA_CL_VTE_CNTL | B |
| sub_826424F8 | 4 mil | SetRenderState → VGT_MULTI_PRIM_IB_RESET_INDX | B |
| sub_826427A8, 82642950, 82642BF0 | 38–44 mil | SetSamplerState (dev, sampler, …) – sujam fetch constants | ? |
| sub_82643358, 82643500, 82647780, 826507E8, 826509F0 | 2–50 mil | SetTexture/SetStreamSource/SetIndices/Set*Shader (todos chamam `sub_826613D8`) | ? |
| sub_82643E90 | 13 mil | SetViewport/SetScissorRect (args com 1280/720) | ? |
| sub_82644310 | 4,4 mil | SetRenderTarget/SetDepthStencilSurface (RB_SURFACE_INFO, RB_DEPTH_INFO, RB_HIZCONTROL) | B |
| sub_8264A580 | 8,7 mil (~2/frame) | Resolve (flush de estado + cópia EDRAM) | ? |
| sub_8264B9F8 | 53 mil | prepara desenho UP (dev+0x30 = dev+0x3554) | A |
| sub_8264BA18 | 53 mil | DrawVerticesUP (dev, prim, nº vértices, stride, …) – flush + desenho | B |
| sub_8264C4B0 | 4,3 mil | Draw(Indexed)Vertices – flush + desenho | B |
| sub_826502B0 | 125 mil | SetVertex/PixelShaderConstantF (dev, registrador, dados, nº vec4) | B |
| sub_82650C10 | 58 mil | guarda objeto em dev+0x2ED8 (SetVertexDeclaration/SetVertexShader?) | ? |
| sub_82658178 → sub_82658180 | 4267 (1/frame) | Present/Swap (chama VdSwap) | B |
| sub_82659D08 | 6,6 mil | Clear (dev, count, rects, flags 0x1F, cor, z) | B |
| sub_8263FFB0 | 1 | criação/inicialização do device | B |
| sub_8263FE18 | – | InsertCallback (já com hook em movie_player.cpp) | A |
| sub_82637FA0, 82638038, 82637638, 826375F8 … | muitas | alocação/liberação de memória física (XPhysicalAlloc/Free, flags 0xF8000030) – não é API gráfica | B |
| sub_82639500 | 28 mil | áudio (tag 'XAu2'), fora do escopo | B |

## Próximos passos
1. Confirmar as hipóteses (?) desmontando cada uma e comparando com os campos de `d3d9types` do XDK
   (assinaturas por argumentos; objetos D3DResource com cabeçalho de fetch constant).
2. Mapear os objetos: textura/superfície/vertex buffer/index buffer/shader (layout do cabeçalho,
   onde fica o fetch constant, EDRAM base/pitch/formato da superfície).
3. Esqueleto `runtime/gpu_native/`: dispositivo D3D12 próprio, hooks das funções acima ativados por
   `BAKUGAN_RENDERER=native`; primeiro alvo: Clear + Present (tela limpa na cor certa), depois os
   vídeos/logos (DrawVerticesUP com textura), menus, batalha.

## Progresso do backend nativo (padrão desde 2026-11-13; `BAKUGAN_RENDERER=xenia` volta à GPU do Xenia)
- `runtime/gpu/command_processor.cpp`: processador de comandos Xenos próprio (semântica dos pacotes
  igual à do Xenia): registradores, constantes, fences (EVENT_WRITE_SHD, MEM_WRITE, COND_WRITE,
  REG_TO_MEM), **writeback dos scratch registers em big-endian** (o fence que o D3D espera no 1º quadro
  fica em SCRATCH_ADDR+4 = 0x1FC70004), WAIT_REG_MEM, interrupções, indirect buffers, bins/predicação,
  occlusion query falsa, swap. Uma única thread mesmo com `VdInitializeRingBuffer` chamado 2x.
  Diagnóstico: `BAKUGAN_GPU_PACKET_LOG=<n>` registra os n primeiros pacotes não nulos; espera presa >2 s
  é registrada (`WAIT_REG_MEM stuck`).
- `runtime/gpu/presenter.cpp`: janela Win32 + swap chain D3D12; mostra o front buffer da memória
  (destile na CPU, 8_8_8_8).
- **Estado (2026-11-11):** o jogo roda inteiro sem a GPU do Xenia (logos/vídeos avançam, ~30 fps), tela
  preta (desenhos e resolves ainda são ignorados).
- Próximo: renderizar. Ordem: (1) render targets + Clear + Resolve (copiar o RT do host para a memória
  da textura destino, em layout tiled) → (2) tradução dos shaders a partir do **microcódigo** carregado
  por IM_LOAD (os vertex shaders têm os `vfetch` reescritos pelo D3D; usar o núcleo do XenosRecomp em
  modo sem metadados) → (3) vertex/index buffers e texturas (destile + endian + formatos) → (4) estados.

## Shaders no backend nativo (2026-11-11)
- **Criação:** `sub_82653768` = CreatePixelShader(container) → objeto (cabeçalho 0x28, microcódigo em
  `+0x18`); `sub_826539D8` = CreateVertexShader(container) → objeto (cabeçalho 0x368, microcódigo em
  `+0x20`; guarda cópias das instruções vfetch para reescrever). `sub_82679FA0` só lê a tabela de
  constantes (não cria shader). Hooks em `runtime/gpu/shader_registry.cpp`: hash XXH3 do contêiner
  (virtual+físico) = nome em `shaders_pc/hlsl/<hash>.{vs,ps}.hlsl`.
- **Carga pela GPU:** pixel shaders via `IM_LOAD` (endereço físico → registro: identificados).
  Vertex shaders do jogo também via `IM_LOAD` (endereço). Os shaders **internos** (D3D clear/resolve,
  vídeo CRI, UI) vêm por `IM_LOAD_IMMEDIATE` (microcódigo embutido no ring, sem contêiner): ~9 VS e
  ~3 PS até o título (ex.: VS 24 dwords = quad de tela cheia; PS 36 dwords `A0B5089C468B8CE8` (hash Xenia)
  = YUV→RGB do vídeo com 3 tfetch2D). Casamento por diferença de dwords com VS de mesmo tamanho
  (`MatchImmediateVertexShader`) não acha nada para esses (não há contêiner).
- Desmontagem de referência dos 218 shaders vistos até a batalha: `userdata\shader_dump\*.ucode.{vert,frag}`
  (gerado no modo Xenia com `BAKUGAN_DUMP_SHADERS`).

## Plano do renderizador nativo
1. **Compilação de shaders em tempo de execução** (DXC, `tools/XenosRecomp/thirdparty/dxc-bin`):
   - contêiner conhecido → HLSL de `shaders_pc/hlsl` com `g_SpecConstants()` definido por macro
     (evita o link de bibliotecas DXIL) → DXIL, cache em disco por (hash, spec constants);
   - microcódigo cru → **contêiner sintético** → `ShaderRecompiler::recompile` (XenosRecomp como
     biblioteca): tabela de constantes com um array float4 c0–c255 (VS) / c0–c223 (PS) e samplers
     s0–s15; elementos de vértice = um por endereço de vfetch (descobertos numa 1ª passada) com usage
     TexCoord N; interpoladores ligados por registrador (VS oN ↔ PS rN como TEXCOORDN).
2. **Contrato de bind** (XenosRecomp/Unleashed, `shaders_pc/shader_common.h`): cbuffers `b0/b1/b2
   space4` (constantes VS 256×float4, PS 224×float4, SharedConstants com índices de descritor de
   textura/sampler por dimensão + `g_Booleans`, `g_SwappedTexcoords`, `g_HalfPixelOffset`,
   `g_AlphaThreshold` em c16/c17), heaps bindless `t0 space0..2` (2D/3D/Cube) e `s0 space3`.
3. **Vértices:** semântica de cada entrada do VS → endereço da vfetch (dos elementos do contêiner,
   lido na memória do jogo) → no microcódigo *reescrito* carregado pela GPU, a mesma instrução dá
   fetch constant (0x4800+), offset, stride e formato → input layout D3D12 + vertex buffer (cópia da
   memória com troca de endian).
4. **Texturas:** fetch constants → destile + endian + formatos (DXT1/3/5, 8888, 565, …) → cache por
   endereço+descritor, invalidação por hash do conteúdo.
5. **Render targets:** RB_SURFACE_INFO/RB_COLOR_INFO/RB_DEPTH_INFO → RT do host por (base EDRAM, pitch,
   formato, MSAA); resolve = cópia do RT do host para a textura destino (tiled na memória, ou mantida
   na GPU), escolhendo pelo **último RT desenhado** naquela base (evita o embaralhado de aliasing).
6. **Estados:** blend/depth/stencil/raster/viewport/scissor dos registradores.
Ordem para a primeira imagem: vídeo/logos (VS quad interno + PS YUV, 3 texturas k_8) → UI → 3D.

## Estado do renderizador nativo (2026-11-11, fim do dia)
- **Primeiras telas desenhadas sem o Xenia:** logo de carregamento, "Language Settings", texto de
  copyright, ícone de salvamento. ~30 fps. Atalho: `build\run_native.cmd`.
- Arquivos: `runtime/gpu/renderer.cpp` (D3D12: assinatura raiz no contrato do XenosRecomp, RTs por base
  EDRAM, resolve → textura GPU por endereço, texturas de memória com destile/endian, vértices/índices,
  GS para rect list, transformação de viewport no VS via g_NdcScale/g_NdcOffset),
  `shader_compiler.cpp` (DXC em runtime + cache `build\cache\shaders`; injeta g_NdcScale/Offset),
  `raw_shaders.cpp` + `xenos/raw_translate.cpp` (microcódigo cru → contêiner sintético → XenosRecomp),
  `shader_registry.cpp` (hooks de Create*Shader, metadados do contêiner copiados na criação).
- Lições: copiar só os vértices referenciados (o tamanho da fetch constant pode ser enorme) e só as
  texturas usadas pelo shader (máscara lida do HLSL).
- Faltando / próximos: itens do menu de idioma não aparecem; mips; texturas 3D/cubo; culling;
  stencil; MRT; formatos de vértice inteiros; resolves de profundidade; custo de hash de texturas
  (~10 ms/quadro); `BAKUGAN_NATIVE_DRAW=0` desliga o desenho (só sincronização).
- **Tela de idioma e vídeos de abertura corretos no modo nativo.** Correções:
  - buscas de vértice "mini" herdam constante/stride da busca *completa* mais próxima (pode vir depois
    no endereço) — antes liam a constante 0 e a interface saía esticada/sumia;
  - `Clear()` do D3D é um retângulo desenhado com shaders internos (VS cru `388157F6EB93CFF4`, PS cru
    `EEE202984083E5BF`) numa superfície que *alia* outras na mesma base EDRAM (ex.: 560px 4xMSAA × 1280px):
    vira clear real de todos os RTs daquela base (cor e z vêm do vértice 0) — sem isso, rastros;
  - pixel shaders crus usam c253–c255 (constantes YUV do vídeo): array de constantes PS com 256.
- Diagnóstico: `BAKUGAN_NATIVE_LOG_FRAMES=a-b` registra cada draw/resolve/swap dos quadros a..b.
- **2026-11-11 (cont.):** modo nativo vai do início à batalha: menu principal, seleção de arena,
  carregamentos, "GAME START", "P1'S TURN", diálogos e HUD da batalha corretos.
  - Busca de vértice "completa" sem componentes (só configura constante/stride para as minis) agora é
    reportada pelo XenosRecomp (`/* vfetch @N setup */`) — sem isso os botões do menu sumiam.
  - Vértices: copia só a faixa [menor índice, maior índice] + `VGT_INDX_OFFSET`; buffers ≤16 MB são
    copiados inteiros uma vez por quadro e compartilhados; troca de endian por dword.
  - Roteiro de teste (`BAKUGAN_INPUT_SCRIPT`) recalibrado: título 96 s, save 102 s, ↓ 110 s, A 112 s, A a
    cada 3 s a partir de 116 s → Battle Arena.
- **Pendências do nativo:**
  1. **3D da batalha errado** (arena escura/ruidosa, blocos azuis, Bakugans pretos): investigar formatos
     de vértice inteiros/normais (`uint4` NORMAL/TANGENT/BLENDINDICES, spec R11G11B10), texturas com mips,
     cubemaps/3D (hoje nulas), culling/stencil, render targets com MSAA e resolves de profundidade.
  2. Desempenho na batalha ~7–8 fps: cópia de vértices (~80 ms/quadro) → buffers persistentes na GPU com
     detecção de escrita; hash de texturas.
  3. Título: brilho estourado sobre o logo e "PRESS START" ausente.
- **3D da batalha (em andamento):**
  - resolve de profundidade implementado (passo de shader: plano de profundidade → textura R32_FLOAT no
    endereço de destino; RTs de profundidade agora `R32G8X24_TYPELESS` + DSV D32S8 + SRV);
  - cubemaps (6 faces consecutivas alinhadas a 4 KB → TextureCube);
  - **grade de amostras da EDRAM:** superfícies 4xMSAA de pitch P usam RT do host de largura 2P (viewport e
    scissor ×2 em x) — a cena 3D é desenhada a 560 px/4x e resolvida como 1120 px/2x;
  - log por tempo: `BAKUGAN_NATIVE_LOG_AT=<segundos>`.
  - Ainda errado: polígonos gigantes de cor sólida, ruído em paredes (sem mipmaps), personagem escuro.
    Próximos: mipmaps (inclusive mip tail empacotado), formatos de vértice inteiros (numFormat integer
    sem normalização), culling, comparação draw a draw com o Xenia.
- **Ligação VS↔PS:** PS cru + VS com contêiner (par mais comum na batalha) agora traduz o PS com a tabela de
  exports do VS (registrador r ← semântica do export o<r>); antes lia TEXCOORDr inexistentes → preto.
  Fundo e arena passaram a aparecer.
- Conversão de vértices na CPU (`NeedsConversion`/`DecodeVertexElement`): inteiros sem normalização para
  entradas float (índices de osso 8888) e dados não-float para entradas `uint4` (NORMAL/TANGENT → bits de
  float). Normais 10_11_11 → VS com spec R11G11B10.
- Máscara de samplers só com os usados no corpo do shader (os crus declaram os 16).
- Teste: roteiro pula o vídeo de abertura (START em 45/48 s) → batalha em ~96 s.
- **Ainda errado:** personagens/Bakugans pretos (shaders de pele com rampa toon 128×4; VS/PS crus
  `15F21A31DCEACC00` / `411A6B95585E44DD`); lento na batalha (~6–7 fps; conversão/cópia de vértices
  ~145 ms/quadro). Próximo: comparar constantes/texturas do mesmo desenho com o Xenia (log de registradores
  no modo Xenia), buffers de vértice persistentes na GPU.
- **Personagens deixaram de ser pretos:** a rampa de toon 128×4 (DXT1, mips empacotados) tem o nível 0 dentro
  do bloco empacotado (lado ≤16 → deslocamento de 16 texels no eixo curto, regra `GetPackedMipOffset` do
  Xenia). Implementado para o nível base de qualquer textura com `packed_mips`.
- Grade de amostras completa: 2x = 1×2 amostras/pixel, 4x = 2×2; desenhos escalam viewport/scissor em x e y;
  resolves com escala usam um blit (pixel ← amostra (x·sx, y·sy)); profundidade idem (R32_FLOAT).
  - 2026-12-15: o blit segue `RB_COPY_CONTROL` bits 4–6 (`copy_sample_select`: 0–3 amostra única, 4 = média
    0+1, 5 = média 2+3, 6 = média das 4); na grade do host a amostra i do 4x fica em (i&1, i>>1) e a do 2x em
    (0, i). O resolve da cena da batalha usa 4 (média) → AA original do jogo.
- Culling por `PA_SU_SC_MODE_CNTL` (face==0 → frente anti-horária), alpha test com tolerância de 1/255.
- Diagnóstico: `BAKUGAN_DUMP_DRAW_COUNT=<n>` (ou 999999 = 1º desenho com a rampa 128×4) grava
  `regs_native.bin` / `regs_xenia.bin` para comparar registradores do mesmo desenho nos dois modos.
- **Ainda errado:** manchas pretas/roxas grandes nos personagens (sombra? mips?), céu/fundo da arena em
  triângulos coloridos, desempenho (~6 fps na batalha).
- **Grande correção do 3D (estilhaços/céu preto):** reinício de faixa (primitive restart). Os índices de 16 bits
  são convertidos para 32 bits; o índice de reset do jogo (`VGT_MULTI_PRIM_IB_RESET_INDX`, 0xFFFF) agora vira
  0xFFFFFFFF (valor de corte do D3D12 para índices de 32 bits). Com isso a arena Ventus fica praticamente igual
  ao Xenia (céu, correntes, asas, personagens).
- Teste determinístico: escolher o 3º mapa (→ ×3 a partir de Random) em vez de Random; personagens ainda variam.
- Pendente: alguns materiais (bordas metálicas) com cor errada; desempenho; um encerramento silencioso visto 1×
  durante o vídeo da Nelvana (não reproduziu).
- **Desempenho:** buffers de vértice persistentes (heap de upload, reescritos só quando o hash do conteúdo muda)
  e cache das conversões de elementos → custo de vértices ~145 ms → ~30–48 ms/quadro na batalha.
- **Cores erradas pendentes:** materiais reflexivos (aro dourado → vermelho-escuro, cristais brancos → verdes,
  pilares sem detalhe). Suspeita: cubemaps / shaders de reflexo. Diagnóstico: `BAKUGAN_NATIVE_NO_CUBE=1` (cubemaps
  nulas), `BAKUGAN_NATIVE_DEPTH_CONST=<v>` (resolves de profundidade com valor fixo).
- **Testes:** o jogo memoriza o último mapa escolhido na seleção de arena, então "→ ×N" não é determinístico entre
  execuções. Para comparar com o Xenia, restaurar o save antes de cada teste (pendente).
- Áudio no modo nativo: picotes/música da arena ausente — provavelmente efeito da lentidão; verificar após
  ganhos de desempenho (modo Xenia toca normalmente).
- **Teste cenário por cenário (2026-11-11):** `run_same.ps1` restaura o save base e escolhe a arena com → ×N
  (o mesmo N pode cair em arenas diferentes no Xenia e no nativo por diferença de tempo na tela de seleção).
  Resultado comparando arenas iguais:
  - **Ventus**: nativo ≈ Xenia ✔
  - **Subterra**: chão amarelo/vermelho chapado no nativo (Xenia: areia texturizada) ✘
  - **Darkus**: céu verde-neon no nativo (Xenia: tempestade roxa/branca) ✘
  - Aquos/Pyrus: não caíram no nativo neste teste.
  Texturas do Darkus são DXT1/DXT5 comuns → suspeita no shader dos materiais (bools/ramos, constantes literais
  de shaders crus, `g_Booleans` de PS crus com índice absoluto 128+).
- **Correções de cor (2026-11-11):**
  - Formatos 16 bits do Xenos guardam X (vermelho) nos bits baixos: `k_5_6_5`/`k_1_5_5_5` agora trocam R↔B na
    carga (DXGI `B5G6R5`/`B5G5R5A1` têm azul nos bits baixos); `k_4_4_4_4` expande X,Y,Z,W = bits 0,4,8,12.
    Adicionados `k_8_8_8_8_AS_16_16_16_16` (50), `DXT*_AS_16_16_16_16` (51–53), `k_2_10_10_10_AS_16` (54),
    `k_DXT5A` (59, BC4). Formato não suportado agora é registrado uma vez no log (`unsupported texture format`).
  - XenosRecomp: `CondExec*`/`CondExecPred*` eram traduzidos sem a condição (bloco sempre executava). Agora
    envolvem o bloco em `if ((g_Booleans & X) ==/!= 0)` / `if ([!]p0)`; o `End` fica fora da condição.
    Afetou só 30 VS (partículas) no `shaders_pc` — HLSL regenerado.
- **Causa real das cores erradas (2026-11-11):** o D3D do 360 *reescreve e reordena* os `vfetch` do vertex
  shader ao vincular a declaração de vértices (em ordem de offset no stream), trocando também o swizzle de
  destino. A tabela de elementos do contêiner (endereço → semântica) passa a apontar para outro fetch: o
  céu recebia a UV (2 floats) como COLOR0 → azul/roxo virava verde/amarelo. Correção: no registro guardamos
  o registrador/swizzle de destino do `vfetch` original de cada elemento; no draw (`RelocateFetches`) o
  fetch patchado que escreve o mesmo registrador é usado, e a diferença de swizzle vira um remapeamento de
  componentes na conversão de CPU. Também aplicado `exp_adjust` do fetch (escala 2^n).
  Verificado com o dump do Xenia (`BAKUGAN_DUMP_SHADERS`): `vfetch_mini r2.xw_y, Offset=4 ...`.
- **Resolve com troca R↔B (2026-11-11):** `RB_COPY_DEST_INFO` bit 24 (`copy_dest_swap`) faz o hardware gravar
  X = azul na memória; o jogo lê de volta com swizzle `ZYXW`. Nossa cópia mantém a ordem do render target, então
  `Resolved::swapRB` troca X↔Z no swizzle do SRV. Corrigia transições de menu (vermelho→roxo, azul→verde),
  pele azul / cabelo azul dos personagens e Bakugans na seleção (tudo que passa por render-to-texture).
- **Desempenho (2026-11-11):** batalha nativa ~28–30 fps (limite do jogo; Xenia ~12 fps na mesma cena).
  - Buffers de vértice vistos pela 1ª vez (ou cujo conteúdo muda) vão para o anel de upload por quadro; só
    buffers estáticos (mesmo hash na volta) viram recurso persistente — criar `CommittedResource` por buffer
    dinâmico custava ~45 ms/quadro.
  - Envio de comandos no meio do quadro (`FlushMidFrame` a cada 128 draws, `BAKUGAN_NATIVE_FLUSH=n`) — a GPU
    trabalha enquanto o resto é gravado; `Present(0)` sem esperar vsync (o jogo se cadencia pelo vblank).
  - Log a cada 30 quadros com detalhe: hash de VB, conversões, índices, cópias de VB.
- **Diagnóstico de travamentos:** `BAKUGAN_SAMPLE_AT=<s>[,<dur>]` amostra a pilha de todas as threads do jogo
  (suspende + unwind) e loga as cadeias mais frequentes (`SAMPLE ...`).
- **Param gen / posição do pixel (2026-11-13):** a água da Aquos calcula a UV do reflexo a partir da posição do
  pixel (`abs(rN.xy) * c254.xy`, c254 = 1/1120, 1/584). No Xenos isso vem de `SQ_PROGRAM_CNTL.param_gen` (bit 18):
  o hardware escreve a posição no registrador `SQ_CONTEXT_MISC.param_gen_pos` (bits 8–15) do PS. Os shaders crus
  declaravam r0–r15 todos como interpoladores → o reflexo era lido num ponto fixo (água sem reflexo). Agora o
  draw passa esse registrador ao tradutor (`fieldC` do contêiner sintético; o registrador sai da lista de
  interpoladores) e a injeção do compilador troca `(iPos.xy - 0.5)` por `floor(iPos.xy * g_PixelScale.xy)`
  (c20 = 1/escala da grade de amostras do MSAA). `kInjectionVersion` em `shader_compiler.cpp` invalida o cache
  de DXIL quando a injeção muda.
- **Diagnóstico `BAKUGAN_NATIVE_DUMP_RESOLVES=1`** (com `BAKUGAN_NATIVE_LOG_AT`/F9): no quadro registrado, grava
  cada textura de resolve em `userdata/resolves/<base>_<w>x<h>[_depth].bmp` (profundidade normalizada).
  Usado para ver que os reflexos/shadow map estavam corretos e o erro era na leitura.
