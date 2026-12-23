# Plano: save editor, Bakugan em todos os atributos, sistema de mods e template do Blender

> Plano aprovado em 2026-12-22. **Andamento:** a 1ª entrega (2026-12-23) cobre a fase 0.1, a fase 1 e o núcleo da
> fase 4: pasta `mods\` com `files\`, `texts\` e `hd\`, página "Mods" do launcher e `tools/modkit/arc.py`. Veja
> `docs/MODDING.md`. O resto continua pendente: fases 0.2–0.4, 2, 3, os dados/balanceamento da fase 4, e as
> fases 5, 6 e 7.

## Contexto
O port (Project Vestroia) já roda o jogo inteiro. O usuário quer quatro recursos novos:
1. um **save editor**;
2. todos os Bakugan nos **6 atributos** (ex.: Dragonoid Aquos/Haos/…);
3. **mods** fáceis de fazer e de instalar (troca de arquivos, texturas HD, balanceamento por texto, trapaças/extras);
4. um **template do Blender** para criar Bakugan novos;
5. **cartas novas** (Gate/Ability) feitas por mod.

Decisões do usuário:
- O save editor fica numa **página do launcher**, no **estilo do PKHeX**.
- As cores dos atributos novos vêm de um **recolorir automático**, feito na máquina do jogador.
- Recebem os atributos que faltam **todos os Bakugan que têm menos de 6**.
- Os mods incluem: pasta `mods\` com gerenciador, texturas HD, dados/balanceamento e trapaças/extras.

Regra do repositório: nada do jogo vai para o GitHub. Recoloridos, templates do Blender e dumps são **gerados no PC do jogador** a partir da cópia dele, como já acontece com a tradução.

## O que já existe e será reaproveitado
- **Camada sobre o arquivo do jogo:** `runtime/kernel/translation.cpp`. Ela lê o índice `d00.bin` ("PAA\0": registros nome/tamanho, tabela de offsets) e o `d00.arc`. Também reescreve entradas para dados que ficam depois de `kExtraBase` e são servidos da memória, com geração preguiçosa na 1ª leitura (`Picture`). O `Unpack()` (XMemCompress/LZX) também está lá. O jogo aceita dados **descompactados**, então não precisamos de compressor.
- **Textura trocada por hash do conteúdo:** `runtime/gpu/sharp_words.cpp`, mais o renderizador (`runtime/gpu/renderer.cpp`).
- **Ferramentas:**
  - `tools/scripts/xenos_texture.py` (destiling de texturas Xenos), `raw_to_png.py`
  - `ParseTexts`/`BuildTextFile` (textos `.txb`)
  - `tools/scripts/save.ps1` (backup/restore do save)
- **Save:** `userdata\content\00000001\bakugan-title\savegame.txt` (55.788 bytes).
  - Começa com `BKN\0`, versão `00050100`, tamanho em +8.
  - É a imagem da memória dos 4 perfis: `0x3660` bytes cada, nome em +0x120, ponteiro em `0x829CA610`, perfil ativo em `0x829CA40C` (ver `runtime/hooks/subtitles.cpp`).
  - Decks "Pyrus1..6" em 0x293C, passo 0x4C.
  - Há 48 saves reais em `userdata_backup\` para comparar.
- **Modelos** (levantados nesta sessão): `bakugan/NN_Nome_AT_{1,2,P_1,P_2,U_1,U_2}.bin`, com AT = FI/WA/EA/DA/LI/WI.
  - `_1`/`_P_1`/`_U_1` são **idênticos byte a byte entre atributos** (geometria).
  - `_2`/`_P_2`/`_U_2` mudam (texturas). Logo, um atributo novo = **reusar a geometria + gerar texturas recoloridas**.
  - O exe só tem os sufixos `_FI/_WA/…` e `%s_%s`. A lista de espécies está nos dados (provavelmente `game_common_*.bin`).
  - Referências com os 6 atributos (para "aprender" as cores): Juggernoid, Robotallion, Saurus, Serpenoid, Falconeer, Stinglash, Griffon, Laserman, Centipoid, FearRipper, Siege, Terrorclaw, Gargonoid, Leonidas, OmegaLeonidas.
  - Faltam atributos em 26 espécies: Dragonoid, Delta Dragonoid, Tigrerra, Blade Tigrerra, Preyas (3), Angelo, Diablo, Gorem, Hammer Gorem, Skyress, Storm Skyress, Hydranoid, Dual Hydranoid, Reaper (falta FI), Cycloid, Sirenoid, Fortress, Tentaclear, Harpus, Manion, Ravenoid, Warius, Monarus, Vladitor, Battle Ax Vladitor, Naga. Os `PM_*` (versões da história) ficam fora no início.
- Launcher: ImGui, `launcher/main.cpp`; as páginas já seguem um padrão (Início/Instalar/Opções/Nuvem).
- Roadmap: os itens 7 (trapaças) e 12 (mods) de `docs/PIPELINE.md` são absorvidos por este plano.

## Fase 0: investigação (engenharia reversa; sem ela as outras fases não andam)
Cada achado entra em `docs/MODDING.md`, com seções "Formato do arquivo", "Save", "Modelo".
1. **Índice do arquivo:** como o jogo acha um nome (busca linear, binária ou hash; os campos 3–4 do registro, ex.: 2056, 32). Dá para **acrescentar nomes novos** no índice, ou só redirecionar os que existem? Teste: trocar `00_Dragonoid_FI_2` pelo `_2` do Juggernoid via camada.
2. **Tabela de espécies/atributos:** procurar em `game_common_1/2.bin` e `common_2.bin` (descompactados com `GameFile()`) os nomes `Dragonoid`, `Juggernoid` e IDs 0–82. Achar a tabela por espécie com a máscara de atributos, G-Power, preço e se aparece na loja. Confirmar com breakpoints de leitura (hook) nas funções que montam a loja/coleção.
3. **Layout do save:** diff dos 48 saves, mais saves novos feitos de propósito: comprar 1 Bakugan, mudar de deck, ganhar BP, avançar a história.
   - Mapear: BP, Ranking Points, coleção de Bakugan (indexada por espécie×atributo? Se o save já reserva 6 atributos por espécie, os atributos novos só precisam de bits), cartas, decks, aparência, progresso, estatísticas.
   - Confirmar se há checksum: achar a função que grava (`XamContent*`/`NtWriteFile` → quem chama) e ver o que ela calcula.
4. **Formato do modelo** (`_1` = malha/esqueleto, `_2` = texturas; P = esfera?, U = aberto?) e de `bakugan/motion/MEV_*`:
   - vértices, índices, ossos, pesos, UV, materiais;
   - cabeçalho do pacote de texturas (formato DXT/tiling, que o `xenos_texture.py` já cobre em parte).

## Fase 1: kit de mods (base comum)
- Novo `common/game_archive.{h,cpp}`: leitura do índice PAA, `Unpack`, `GameFile`, saídos de `translation.cpp` para que launcher, runtime e ferramentas usem o mesmo código.
- Novo `runtime/kernel/archive_overlay.cpp`: generaliza a camada da tradução em **camadas com prioridade**, nesta ordem: tradução → variantes de atributo (fase 3) → mods (fase 4). Cada camada pode:
  - redirecionar uma entrada;
  - servir dados gerados (preguiçoso, após `kExtraBase`);
  - acrescentar nomes, se a fase 0.1 permitir.

  `translation.cpp` passa a ser uma camada.
- `tools/modkit/` (Python, roda com o venv):
  - `arc.py list|extract|info`
  - `tex.py export|import` (textura Xenos ↔ PNG)
  - `model.py dump`

## Fase 2: save editor no estilo PKHeX (página "Save" do launcher)
Modelo de uso do PKHeX (o usuário pediu "no mesmo esquema"): abrir o save, ver a coleção em grade com imagens, clicar num item e editar tudo dele num painel, conferir a legalidade, importar/exportar itens soltos e editar em lote. A arte é a do jogo do próprio jogador; nada do PKHeX é copiado (código ou visual).
- `common/save_format.{h,cpp}`: leitura/escrita tipada dos campos mapeados na fase 0.3, com validação (`BKN\0`, tamanho, checksum se houver). Fica em `common/` para uma futura aba no jogo.
- `common/game_db.{h,cpp}`: "banco de dados" das espécies, atributos, cartas, G-Power base, preços e nomes (lido da cópia do jogo via `game_archive`, nos textos do idioma escolhido). Serve ao editor, ao verificador de legalidade e às fases 3/4.
- `launcher/save_editor.cpp` (nova página; `main.cpp` só registra a página). Layout:
  - **Barra de cima:** abrir (save do jogo detectado sozinho, ou arrastar e soltar qualquer `savegame.txt`/backup), salvar, salvar como, desfazer/refazer, seletor de perfil (1 de 4).
  - **Esquerda, ficha do item selecionado:** para um Bakugan, espécie, atributo, G-Power, forma (normal/evoluída), em qual deck está e os demais campos que a fase 0.3 achar. Para uma carta (Gate/Ability), tipo, valor e quantidade. Lista suspensa com busca, ícones de atributo e prévia com a imagem do jogo.
  - **Direita, "caixas":** a coleção em grade com o ícone de cada Bakugan/carta, paginada como as caixas do PKHeX, mais uma linha de "time" com os decks (Pyrus1..6, 3 Bakugan + cartas cada). Arrastar entre coleção e deck; clique direito com Ver / Definir / Excluir / Clonar.
  - **Abas do perfil (Trainer Info):** nome, BP, Ranking Points, aparência/personagem, estatísticas (vitórias, derrotas, partidas), progresso (torneios Neo Challengers → Ultimate Battle, personagens do Battle Arena, campos do Park), conquistas ligadas ao save.
  - **Legalidade:** cada item recebe um selo ✔/⚠ (G-Power fora do que o jogo dá, espécie×atributo que não existe sem a fase 3, carta repetida acima do limite, deck incompleto). Um relatório "Verificar save" lista tudo. Gravar algo ilegal só depois de confirmar.
  - **Importar/exportar:** um Bakugan ou um deck inteiro para um arquivo próprio (`.bkg` / `.bkdeck`, binário com cabeçalho nosso) e **texto para compartilhar** (ex.: `Dragonoid (Pyrus) G:450 / Gate: … / Ability: …`), copiável para a área de transferência, como o "Showdown export".
  - **Editor em lote:** linhas `campo=valor` com filtro (ex.: `=Atributo=Pyrus` / `.GPower=500`) aplicadas a toda a coleção.
  - **Atalhos (trapaças que mexem no save):** "BP máximo", "Tudo da coleção" (inclui os atributos da fase 3, se ligados), "Todas as cartas", "Liberar todos os torneios/personagens", "Bronze Warius/Ravenoid/Manion".
  - **Banco de dados:** lista de todas as espécies × atributos × cartas, com filtro, para clicar e "colocar na coleção".
  - **Comparar saves:** diferença campo a campo entre o atual e um backup (útil também para a engenharia reversa da fase 0.3).
- Segurança:
  - recusa editar com o jogo aberto;
  - backup automático antes de gravar (mesmo destino do `save.ps1`);
  - limites do jogo respeitados;
  - aviso de que conquistas podem liberar;
  - a nuvem (`cloud.cpp`) trata o save editado como descendente normal.
- CLI para testes: `ProjectVestroia.exe --save-dump <arquivo>` e `--save-set campo=valor`.

## Fase 3: Bakugan em todos os atributos
- **Recolorir** (`runtime/kernel/attribute_variants.cpp`, que gera no PC do jogador na 1ª leitura e guarda em cache em `userdata\cache\variants\`):
  1. Com as 15 espécies de 6 atributos, medir para cada par (atributo A → B) o mapeamento de cor das áreas que mudam entre as texturas, comparando `_2` de A e B pixel a pixel. O resultado é uma curva/LUT de matiz/saturação/valor por atributo, mais a máscara do que **não** muda (olhos, metal, detalhes).
  2. Para Dragonoid FI → WA: aplicar a LUT FI→WA só nos pixels dentro da faixa de cor do atributo de origem e preservar o resto.
  3. Recodificar DXT com um encoder de BC1/BC3 (biblioteca de cabeçalho único, ex.: `bc7enc_rdo`/`rgbcx`, em `third_party/`) e refazer o tiling Xenos.
  4. Ajustes à mão por espécie em `config/variants.txt` (nosso texto, sem dados do jogo): faixa de matiz e exceções.
- **Arquivos:** novas entradas `NN_Nome_AT_{1,P_1,U_1}` apontam para a geometria do atributo original; `_2/_P_2/_U_2` são as texturas geradas.
- **Lógica do jogo:**
  - liberar a combinação na tabela de espécies (fase 0.2), por patch no arquivo de dados via camada ou na memória depois da carga;
  - preços e G-Power iguais aos do original;
  - ícone/carta do Bakugan na loja e na coleção: recolorir também, se forem por atributo.
- **Opção** `[mods] all_attributes=1` no launcher (Opções → Jogo). Ao desligar, um save que tem esses Bakugan deve continuar abrindo: testar e, se preciso, trocar pela versão original ao carregar.

## Fase 4: mods (pasta + gerenciador + texturas HD + dados)
- **Pasta** `mods\<nome>\`:
  - `mod.ini`: nome, autor, versão, descrição, link;
  - `files\` (mesmos nomes do arquivo do jogo, ex.: `files\bakugan\00_Dragonoid_FI_2.bin`; sobrepõe pela camada);
  - `textures\<hash>.png|dds` (HD);
  - `data\*.txt` (balanceamento);
  - `texts\<língua>.txt` (mesmo formato de `config/lang/pt-BR.txt`; `BuildTextFile`).
- **Gerenciador:** página "Mods" do launcher para ligar/desligar, ordenar por prioridade (último vence), abrir a pasta e detectar conflitos (dois mods no mesmo arquivo). A lista vai para `config/settings.ini` `[mods]`; o runtime lê ao iniciar.
- **Texturas HD:** no upload de textura do renderizador, consultar a tabela hash → arquivo dos mods ativos, usando o mesmo mecanismo de `sharp_words.cpp`. Em `BAKUGAN_TEX_DUMP=1`, o jogo grava as texturas que aparecem como `<hash>.png` para quem faz o mod.
- **Dados/balanceamento** (`data\bakugan.txt`, `cards.txt`, `shop.txt`, `economy.txt`): colunas legíveis (espécie, atributo, G-Power, preço, BP por vitória, dificuldade da IA). O runtime aplica no arquivo de dados (camada) ou na memória, conforme a fase 0.2. `modkit` gera esses `.txt` com os valores originais para servirem de ponto de partida.
- **Rede futura:** guardar o hash da lista de mods ativos para conferir entre dois PCs (item 10 do roadmap).

## Fase 5: trapaças e extras (no jogo, menu Esc → aba "Trapaças")
- As da batalha, em hooks nas funções achadas: G-Power máximo/multiplicador, Fuel infinito, Special Shot sempre disponível, oponente enfraquecido.
- Códigos originais do jogo: achar a rotina do nome (PIPELINE item 7) e liberar Bronze Warius/Ravenoid/Manion.
- Utilidades: câmera livre, esconder HUD, acelerar a batalha 2x/4x.
- Música própria: `mods\<nome>\music\<faixa>.ogg` substitui a faixa pelo nome do `.past` no `host_audio.cpp`.
- Proteções do item 7: aviso, opção de não salvar com trapaça ativa, backup.

## Fase 6: Bakugan novos com template do Blender
- **Add-on** `tools/blender/io_bakugan/` (Python, Blender 4.x):
  - **importar** `NN_*_{1,2,P_1,P_2,U_1,U_2}.bin`: malha, esqueleto, pesos, UV, materiais e texturas como PNG; formas esfera e aberta como coleções separadas;
  - **importar** as animações `MEV_*`/motion;
  - **exportar** de volta para o formato do jogo.
- **Template:** botão "Criar template" no add-on, ou `modkit template --from 00_Dragonoid`. Ele gera, no PC do jogador, um `.blend` com o esqueleto e as animações de um Bakugan existente, a forma esfera de referência, a escala, os limites (ossos, vértices, tamanho de textura) e nomes de material já certos. O artista modela por cima e exporta. O `.blend` não vai para o GitHub (vem da cópia do jogo).
- **Etapa A (substituir):** o export vira um mod (`files\bakugan\NN_*.bin`) que troca um Bakugan existente nos 6 atributos (usa a fase 3 para recolorir).
- **Etapa B (espécie nova):**
  - slot novo na tabela de espécies (ID livre, ex.: 90+), com nome/descrição em `texts\`, G-Power e preço em `data\`;
  - ícone/carta da loja como PNG do mod;
  - entradas novas no índice (requer fase 0.1 = "acrescentar nomes");
  - bits da coleção no save (fase 0.3; se o save não tiver espaço para IDs novos, guardar num arquivo paralelo `userdata\mods_save.bin` e injetar ao carregar).
- `docs/MODDING.md`: "Fazer um Bakugan no Blender", passo a passo com limites e erros comuns.

## Fase 7: cartas novas (Gate Card e Ability Card)
Já se sabe que a arte de cada carta é `texture/card/<N>.bin` (280 arquivos, um por ID; há pacotes HD de cartas em `extraido\cartas_bakugan*.zip`). Os textos estão nos `.txb` e as animações de abrir Gate Card em `MoAni/enshutu/gatecard_open_*.pen`.
- **Investigação (soma-se à fase 0):**
  - a tabela de cartas: ID, tipo Gate/Ability, cor/atributo, valor, preço, raridade, se aparece na loja e no pacote; procurar nos dados (`game_common_*`) e em `spani/card/card.dat`;
  - **como o efeito é executado:** pelo que já se conhece do jogo, deve ser um `switch` por ID ou uma tabela de funções no código. Mapear as funções de efeito em `ppc/` (`tools/scripts/switch_tables.py` ajuda a achar o `switch`);
  - o limite de IDs no save (coleção de cartas, fase 0.3).
- **Definição no mod** `mods\<nome>\cards\<id>.ini`:
  - nome e descrição por idioma (vão para `texts\`);
  - tipo, atributo, valor, preço, raridade, loja sim/não;
  - **efeito**, de duas formas:
    1. **Reusar um efeito do jogo com outros números** (sem programar): `effect=base:<id de carta original>` e parâmetros (`gpower=+150`, `attribute=Aquos`, `target=self|opponent`, `condition=…`). O jogo roda a rotina dele com os valores do mod. Começa por aqui.
    2. **Efeito novo** (para programador): `mods\<nome>\cards\<id>.lua` com uma API pequena que expomos: `GetGPower`/`AddGPower`, atributo do Bakugan no campo, de quem é o turno, cartas na mão, `OnOpen`/`OnBattleEnd`. Lua embutido no runtime (`third_party/lua`, MIT), chamado pelo hook na função que despacha os efeitos. Sem acesso a arquivos ou rede.
  - **arte:** `art.png` (convertida para textura Xenos pelo modkit, ou servida pelo caminho das texturas HD) e moldura/ícone de atributo do próprio jogo.
- **Runtime:**
  - IDs novos acima do último original (ex.: 1000+) acrescentados na tabela de cartas (camada sobre o arquivo de dados ou patch na memória);
  - arte nova como entrada nova `texture/card/<id>.bin` no índice (precisa de 0.1 = "acrescentar nomes"; se não der, uma textura existente é trocada por hash só quando a carta nova aparece);
  - se o save não tiver espaço para IDs novos, a posse vai para `userdata\mods_save.bin` (o mesmo da fase 6B) e é injetada ao carregar.
- **Save editor:** as cartas dos mods aparecem no banco de dados e na grade com o selo "mod", e dá para colocá-las nos decks.
- **Ferramenta:** `modkit card new --base <id>` cria a pasta com o `.ini` preenchido com os valores da carta original e a arte exportada em PNG para editar.

## Ordem e entregas
0 (investigação) → 1 (kit) → 2 (save editor) → 3 (atributos) → 4 (mods) → 7 (cartas novas: primeiro efeito reusado, depois Lua) → 5 (trapaças) → 6 (Blender A, depois B).

As fases 2 e 3 dependem de 0.2/0.3. As cartas novas dependem da tabela de cartas e do despacho dos efeitos. A fase 6 depende de 0.4 e é a maior: o formato 3D é proprietário e ainda desconhecido. Cada fase fecha com commit + nota em `docs/PIPELINE.md` + entrada em `docs/MODDING.md`.

## Verificação
- **Camada/kit:** `modkit arc.py extract` de um arquivo, e o mesmo arquivo servido pela camada sai com o mesmo SHA-256; o jogo abre com a tradução funcionando igual (`/bakugan-teste -Route menu`).
- **Save editor:**
  - editar BP com o jogo fechado → `/bakugan-teste -Route menu` → print mostra o BP;
  - jogar uma partida e salvar → o editor relê sem erro;
  - diff binário mostra só os bytes pretendidos;
  - save corrompido (cortado ou aleatório) é recusado sem travar;
  - mover um Bakugan da coleção para um deck no editor → ele aparece no deck dentro do jogo;
  - exportar um deck como `.bkdeck` e como texto, importar num outro perfil → decks iguais;
  - item ilegal feito de propósito recebe ⚠ e o relatório o aponta;
  - lote `.GPower=500` com filtro Pyrus muda só os Pyrus (conferir pelo "Comparar saves").
- **Atributos:**
  - prints da loja/coleção com Dragonoid Aquos/Haos/…; partida no Battle Arena com ele (`-Route battle`);
  - folha de contato com as 26 espécies × 6 atributos (`tools/scripts/test/sheet.ps1`) para conferir as cores;
  - desligar a opção → o save continua abrindo.
- **Mods:**
  - mod de exemplo (troca uma textura de menu + um texto + um preço) aparece no jogo;
  - dois mods em conflito → aviso no launcher;
  - mod com arquivo corrompido → o jogo usa o original e registra no `bakugan.log` (rodar com ASan, como a tradução).
- **Cartas novas:**
  - mod com 1 Gate Card "base + números" e 1 Ability Card em Lua;
  - as duas aparecem na loja e no save editor, entram num deck e funcionam numa partida contra a CPU (`-Route battle`; o `bakugan.log` registra quando cada efeito roda);
  - erro no Lua → a carta não faz nada e o log registra, sem travar.
- **Blender:** importar e exportar o Dragonoid sem alterar → arquivo idêntico (ou equivalente) e o jogo mostra igual; depois um modelo trocado aparece na batalha.
- **Sempre:** `tools/scripts/check_repo.ps1` (nenhum arquivo do jogo, recolorido ou `.blend` gerado entra no repositório) e backup do save (`save.ps1 backup`) antes de cada teste.
