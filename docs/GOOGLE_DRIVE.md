# Cadastro do Project Vestroia no Google (uma vez, grátis)

Este guia é para quem **mantém** o projeto. Os jogadores não fazem nada disto: só clicam em "Entrar com o Google" no
launcher, com a conta deles.

O cadastro gera um ID e uma chave que identificam o launcher para o Google. Leva uns 15 minutos. O console do Google
aparece no idioma da conta; os nomes abaixo estão em inglês, como na documentação oficial.

## Regras
- **Nunca ligue uma conta de cobrança (billing) neste projeto.** Sem ela, a API do Drive não gera cobrança; se o limite
  grátis estourar, o Google só recusa os pedidos por um tempo
  ([limites oficiais](https://developers.google.com/workspace/drive/api/guides/limits)).
- **Não apague a conta nem o projeto.** O login pararia para todos os jogadores. Os saves deles continuariam no PC e no
  Drive de cada um.
- **Não publique a chave** em chat, print, issue ou código.

## Passos
1. **Conta.** Crie uma conta Google só para o projeto. O e-mail dela aparece para os jogadores na tela de login, então
   não use o pessoal. Ative a verificação em duas etapas.
2. **Projeto.** Em <https://console.cloud.google.com>, com essa conta: menu → IAM & Admin → Create a Project.
   - Nome: `Project Vestroia`. Não use "Bakugan", que é marca registrada.
   - Se o site oferecer avaliação gratuita ou pedir cartão, ignore: não é necessário.
3. **API.** Menu → APIs & Services → Library → procure **Google Drive API** → **Enable**.
4. **Tela de login.** Menu → Google Auth platform → Get started:
   - App name: `Project Vestroia`;
   - User support email: o e-mail da conta do projeto;
   - Audience: **External**;
   - Contact information: o mesmo e-mail.
   - Não envie logo: ela obriga a passar pela verificação de marca.
   - Depois, em **Branding**, preencha os links, que o Google exige dos apps publicados:
     - Application home page: `https://higor046.github.io/project-vestroia/`;
     - Privacy policy: `https://higor046.github.io/project-vestroia/privacidade.html`;
     - Authorized domains: `higor046.github.io`.

     As duas páginas ficam no ramo `gh-pages` deste repositório.
5. **Permissão.** Google Auth platform → Data Access → Add or Remove Scopes → marque só
   `https://www.googleapis.com/auth/drive.file` → Update → Save. Se ela não aparecer na lista, cole o endereço em
   "Manually add scopes", no fim do painel → Add to table. Essa permissão só deixa o launcher ver os arquivos que
   ele mesmo criou.
6. **Publicar.** Google Auth platform → Audience → **Publish app** → Confirm. O status deve ficar "In production". Em
   "Testing", só entra quem for cadastrado, e o login vence em 7 dias. Se o botão estiver apagado, faltam os links do
   Branding (passo 4).
7. **Credencial.** Google Auth platform → Clients → Create Client:
   - Application type: **Desktop app**;
   - Name: `Launcher`;
   - Create. Copie o **Client ID** e o **Client secret** (ou baixe o JSON): a chave pode não ser mostrada de novo.

## Onde guardar
**No GitHub** (para o launcher que os jogadores baixam): repositório → Settings → Secrets and variables → Actions → New
repository secret. Crie dois:

| Name | Secret |
|---|---|
| `GOOGLE_CLIENT_ID` | o Client ID (termina em `.apps.googleusercontent.com`) |
| `GOOGLE_CLIENT_SECRET` | o Client secret |

**No PC de desenvolvimento** (para testar): crie `config\google_client.ini`. O git ignora esse arquivo, e o
`check_repo.ps1` impede que ele seja publicado.

```
[google]
client_id=...
client_secret=...
```

Depois, rode `build.cmd ProjectVestroia`. Sem esses dados o launcher compila normalmente, e a página "Nuvem" avisa que a
versão não tem o recurso.

## Sobre a chave
Ela vai dentro do `ProjectVestroia.exe`, e alguém com conhecimento técnico consegue tirá-la de lá. O Google sabe disso e
não trata a chave de programas de computador como segredo
([documentação](https://developers.google.com/identity/protocols/oauth2)). Ela não dá acesso ao Drive de ninguém: cada
jogador precisa autorizar o próprio. Se alguém abusar dela, crie outra em Clients e atualize os dois lugares acima.
