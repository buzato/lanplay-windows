# LANPlay para Windows

Responda em português do Brasil.

App de Remote Play do PS5 para o ROG Ally X do usuário. Ele é compilado no Mac (mingw-w64) e
**não roda aqui**: não há Wine nem Windows. O primeiro teste de verdade acontece no Ally, depois
que a atualização chega.

## Publicar atualizações (faça sozinho)

O app se atualiza pelas releases do GitHub (`buzato/lanplay-windows`, público) e, de reserva,
pelo Cloudflare R2 (bucket `lanplay-updates`, pasta `windows/`). O manifesto vai sempre para os
dois, e o app fica com o build mais alto que tiver assinatura válida.
Quando uma mudança no app Windows estiver pronta, publique sem pedir confirmação:

1. `scripts/build.sh` precisa terminar sem erro.
2. Para mudança grande (telas novas, threads, rede, atualizador), peça antes uma revisão
   independente focada em crash. Um crash na abertura impede o próprio auto-update de corrigir
   o problema, e aí o usuário tem que copiar o app de novo na mão.
3. Faça o commit e o push (o código de cada build publicado precisa estar no GitHub, por causa
   da AGPL; nunca faça commit de credenciais) e depois rode
   `scripts/publish.sh "o que mudou, em uma linha, em português"`. O script incrementa
   `BUILDNUMBER`, cria a release `b<n>` no GitHub, assina o
   manifesto e confere a assinatura. Faça o commit e o push do `BUILDNUMBER` alterado.
4. Aumente o `VERSION` (por exemplo 0.2.0 → 0.3.0) quando houver mudança que o usuário vá notar.
5. Diga ao usuário o número do build publicado e o que muda para ele.

Nunca publique um build que não compilou ou que você sabe estar quebrado. Para desfazer uma
publicação, republique o código anterior: o script sempre gera um número de build novo, e o app
só aceita um número maior que o seu.

## Testar as telas

- `src/ui.*` (kit) e `src/screens.*` (telas a partir de dados simples) não usam Windows:
  `tools/preview/run.sh <capas> <saída>` desenha tudo no Mac e confere a navegação pelo controle.
  Rode depois de mexer nas telas. As capas de jogos ficam fora do repositório.
- `scripts/tour.sh` compila uma versão de teste que passeia pelas telas no Windows e grava imagens
  em `%APPDATA%\Buzato\LANPlay-teste`, sem tocar nos dados do LANPlay instalado. Dá para rodar no
  Ally por SSH (nessa sessão o renderer é OpenGL e os sensores de movimento não mandam leituras).

## Chave de assinatura

- A chave privada fica só em `~/.config/lanplay/update-signing-key.pem` (chmod 600).
- Nunca leia o conteúdo dela, nunca a copie para o repositório e nunca a envie para lugar nenhum.
- A chave pública está em `src/update-public-key.pem` e embutida em `src/updater.cpp`. Trocar a
  chave faz os apps já instalados recusarem todas as atualizações seguintes.

## Núcleo compartilhado com o Mac

- libchiaki e a ponte em C (`Sources/CChiaki/bridge.c`) vêm do submódulo `lanplay/`, preso num
  commit de `buzato/lanplay`. O código do Mac é editado no checkout `../lanplay`, não no submódulo.
- Para testar uma mudança na ponte antes do push: `LANPLAY_DIR=../lanplay scripts/build-deps.sh &&
  scripts/build.sh`. O núcleo é recompilado sozinho quando o commit ou as mudanças do LANPlay mudam.
- Para publicar: commit e push em `../lanplay`, depois
  `git -C lanplay fetch -q && git -C lanplay checkout <commit>`, commit do submódulo aqui, push, e
  `scripts/publish.sh`. O script recusa publicar se o submódulo tiver mudanças, não estiver no
  commit registrado ou não estiver no GitHub.

## Logs e crashes do Ally

- O envio automático do log é opcional (desligado por padrão; no Ally do usuário está ligado).
  Desligado, a tela inicial pergunta depois de um crash. O botão "Enviar o log agora" fica em
  Configurações → Sobre.
- O receptor é o app `lanplay-logs` no Coolify (código em `logserver/`), em
  https://lanplay-logs.buzato.dev.br.
- `scripts/logs.sh` lista os logs; `scripts/logs.sh <nome>` mostra um. Quando há crash, ele traduz
  `LANPlay.exe+0x…` em função e linha com `symbols/<build>/LANPlay.exe`. O `publish.sh` guarda
  esses símbolos a cada build publicado.
- O token de leitura fica em `~/.config/lanplay/log-read-token`. Não leia nem imprima esse token.
- O token de envio está no app, que é público, e só serve para enviar. O receptor limita os
  envios por endereço e no total.
- Depois de um crash, olhe primeiro o log (`scripts/logs.sh`) antes de pedir algo ao usuário.

## Privacidade

- Nunca registre no log, nem mostre, os tokens PSN ou o npsso.
- `psn.dat` é criptografado com DPAPI. O log tem só status, nomes de jogos e métricas.
