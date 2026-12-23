# Mods do Project Vestroia

Um mod é uma pasta dentro de `mods\`, ao lado de `game\`. Ele troca arquivos, textos ou imagens do jogo **enquanto o
jogo roda**, sem mudar nada na instalação. Desligou o mod, voltou o original.

Os mods têm arquivos do jogo, então nunca vão para o GitHub: `/mods/` está no `.gitignore` e o
`tools\scripts\check_repo.ps1` recusa a pasta.

Plano completo (save editor, atributos, cartas novas, Blender): [PLANO_MODS.md](PLANO_MODS.md).

## Ligar, desligar e ordenar

No launcher, na página **Mods**:
- ligue ou desligue cada mod;
- mude a ordem com **Subir** e **Descer**: quando dois mods trocam o mesmo arquivo, vale o que está mais abaixo, e a
  página avisa quais arquivos estão em conflito;
- **Abrir a pasta mods** abre a pasta;
- com o jogo aberto, a lista fica travada, porque o jogo só lê os mods quando abre.

A escolha fica no `settings.ini`, em `[mods] active=pasta1|pasta2|...`, na ordem de prioridade.
O `bakugan.log` mostra:
- os mods carregados;
- quantos arquivos e textos cada um trocou;
- os conflitos;
- o que ficou de fora e por quê.

## Fazer um mod

```
mods\
  meu_mod\
    mod.ini
    files\...        arquivos do jogo trocados
    texts\...        textos do jogo
    hd\...           imagens maiores
```

Pastas que começam com `_` ou `.` não são mods (ex.: `mods\_extracted`, onde o `arc.py` extrai).

### mod.ini

Texto UTF-8. Todos os campos são opcionais; sem `name`, aparece o nome da pasta.

```
name=Menu em francês
author=Fulano
version=1.0
description=Troca o menu principal pelo da versão francesa.
link=https://...
```

### files\: trocar arquivos do jogo

O caminho dentro de `files\` é o caminho do arquivo **em `game\media`**:
- uma entrada do arquivo do jogo (`d00.arc`), ex.: `files\spani\main\main_swe.dat`;
- ou um arquivo solto, ex.: `files\movie\client_4_3.pam`, `files\sound\...`.

O jogo aceita os arquivos **descompactados**, como o `arc.py` extrai: não é preciso recompactar (XMemCompress).

Para achar e extrair os arquivos, use `tools\modkit\arc.py` (Python):

```
python tools\modkit\arc.py list "spani/main/*"            # nomes e tamanhos (* e ?, sem diferença de maiúsculas)
python tools\modkit\arc.py info spani/main/main_swe.dat   # onde está, se é compactado, onde pôr no mod
python tools\modkit\arc.py extract "spani/main/*"         # extrai descompactado em mods\_extracted
```

A descompactação é feita pelo próprio jogo (`build\Bakugan.exe --archive-extract`), então compile o jogo antes.
No pacote do launcher, use `--game <pasta com media\>` e `--exe <Bakugan.exe>`.

Arquivos úteis:
- `spani\<tela>\<tela>_swe.dat`: as telas do menu em português (o português usa o lugar do sueco). As outras línguas
  são `_fre`, `_ger`, `_ita`, `_spa`, `_dut`, e o inglês não tem sufixo.
- `texture\card\<N>.bin`: arte das cartas.
- `bakugan\NN_Nome_AT_*.bin`: modelos dos Bakugan.

### texts\: textos do jogo

`texts\pt-BR.txt` muda os textos em português, por cima da tradução. `texts\English.txt` muda os em inglês; o mesmo
vale para as outras línguas do jogo (`German`, `French`...).

O formato é o mesmo de `config\lang\pt-BR.txt`: uma linha por texto, com `<seção>.<número>`, um TAB e o texto.
`\n` quebra a linha e `#` começa um comentário.

```
# o texto embaixo de HISTÓRIA no menu principal
common.26	Se torne o maior guerreiro Bakugan!
```

Os números estão em `config\lang\pt-BR.txt`. Textos que o mod não lista ficam como estão.

### hd\: imagens maiores

Mesmo formato da pasta `hd\` do jogo (opção "Texturas HD"):
- `hd\<grupo>\original\<nome>.png`: a imagem do jogo, do jeito que aparece;
- `hd\<grupo>\<nome>.png`: a imagem nova, 2× a 8× maior.

O jogo reconhece a textura pelos pixels da original. A imagem de um mod ganha da pasta `hd\`. A opção
"Texturas HD" precisa estar ligada.

## O que ainda não dá

- **Acrescentar arquivos novos** (um Bakugan ou uma carta que não existe): por enquanto o mod só troca o que já existe.
  Veja "Formato do arquivo" abaixo.
- **Validar o conteúdo**: um arquivo cortado ou no formato errado é entregue ao jogo do jeito que está e pode travá-lo.
  Arquivo vazio ou ilegível fica de fora (o jogo usa o original e o log avisa).
- **Balanceamento por texto** (G-Power, preços, BP): depende de achar as tabelas do jogo (PLANO_MODS, fase 0.2).

## Formato do arquivo (fase 0.1)

`game\media\d00.bin` é o índice e `d00.arc` são os dados. Inteiros big endian.

| Onde | O quê |
|---|---|
| +0x00 | `PAA\0` |
| +0x08 | número de entradas (6373) |
| +0x0C | início dos registros (0x20), 16 bytes cada |
| +0x10 | início da tabela de offsets (4 bytes por entrada: posição no `d00.arc`) |
| +0x14 | **raiz da árvore** (índice de uma entrada; 3098) |
| registro | `u32 nome` (posição do texto no próprio índice), `u32 tamanho`, `u32 filho esquerdo`, `u32 filho direito` (0xFFFFFFFF = nenhum) |

- **O índice é uma árvore binária de busca**: comparação byte a byte, como `strcmp`, com diferença de maiúsculas.
  A ordem em-ordem está ordenada e as 6373 entradas são alcançadas a partir da raiz. Os nomes ficam no fim do
  arquivo, na ordem das entradas.
- **220 nomes aparecem mais de uma vez** (ex.: `movie/now_logo_4_3.pam`, `player/05_Alice_2.bin`). A busca na árvore
  chega às vezes na primeira cópia e às vezes na última, então a camada troca **todas** as entradas com o nome.
- Entrada compactada: começa com `0FF512EE` (XMemCompress/LZX; tamanho descompactado em +28).
- **Redirecionar** uma entrada (mudar tamanho e offset) funciona: é o que a tradução e os mods fazem. Os dados novos
  ficam depois de 0xC0000000 e são servidos da memória (`runtime\kernel\archive_overlay.cpp`).
- **Acrescentar um nome** é viável, mas ainda não foi feito. É preciso:
  1. por um registro novo e o nome no índice, o que desloca a tabela de offsets e os nomes;
  2. pendurar a entrada como filho da folha onde a busca pelo nome termina (inserção em árvore binária);
  3. o tamanho do `d00.bin` que o jogo vê precisa crescer junto (a consulta de tamanho do arquivo ainda devolve o
     tamanho real).

  Fica para as fases 6 e 7 (Bakugan e cartas novas).

## Como funciona por dentro

- `common\mods.{h,cpp}`: lê a pasta `mods\`, o `mod.ini` e os conflitos (jogo e launcher).
- `runtime\kernel\archive_overlay.{h,cpp}`: a camada sobre o arquivo do jogo, montada na 1ª leitura do índice, por
  etapas em ordem:
  1. a tradução (`translation.cpp`);
  2. os mods (`mod_layer.cpp`).

  Os arquivos dos mods são lidos do disco na primeira vez que o jogo os pede. Os soltos são redirecionados na abertura
  (`file.cpp` → `archive::Redirect`).
- `runtime\gpu\hd_textures.cpp`: lê o `hd\` dos mods ativos antes do pacote `hd\`.
- Limites: cada arquivo até 256 MB, e os mods juntos até 768 MB de arquivos do `d00.arc` (os arquivos soltos não
  contam).
