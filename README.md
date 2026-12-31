# LANPlay para Windows

Cliente gratuito e de código aberto de Remote Play para PS5 e PS4 na rede local e pela internet,
pensado para o **ROG Ally X**, mas roda em qualquer PC com Windows 10/11 de 64 bits. É o irmão do
[LANPlay do Mac](https://github.com/buzato/lanplay): mesmo núcleo (libchiaki do
[chiaki-ng](https://github.com/streetpea/chiaki-ng) e a ponte em C), com interface própria para Windows.

> Projeto independente, sem relação com a Sony Interactive Entertainment. PlayStation, PS4, PS5 e
> DualSense são marcas da Sony, citadas aqui só para dizer com o que o LANPlay é compatível.

## Como usar

1. Baixe o `LANPlay-<versão>-windows.zip` da [última release](https://github.com/buzato/lanplay-windows/releases/latest),
   extraia numa pasta sua (por exemplo `Documentos\LANPlay`) e abra `LANPlay.exe`. Se o Windows
   mostrar "O Windows protegeu o computador", clique em **Mais informações → Executar assim mesmo**.
   Na primeira vez o Windows pergunta sobre o firewall: permita em **redes privadas**, senão o
   app não acha o console. Depois disso o LANPlay se atualiza sozinho.
2. **Parear:** no PS5, Configurações → Sistema → Uso remoto → Vincular dispositivo. No LANPlay,
   a tela inicial já oferece "Parear" com o console que respondeu (ou digite o endereço) e pede o
   código de 8 dígitos. O **ID da conta PSN** é preenchido ao "Entrar na PSN" (passo 4).
3. **Jogar:** a tela inicial mostra o último jogo e os recentes. "Continuar jogando" conecta,
   "Abrir e jogar" abre o jogo escolhido no PS5 e conecta, "Acordar e jogar" liga o console antes.
   Em **Biblioteca** ficam todos os seus jogos, inclusive os comprados que você nunca abriu, com
   busca e favoritos.
4. **Conta PSN:** em Ajustes → Conta PSN, "Entrar na PSN" abre a página da Sony numa janela do
   LANPlay. Isso preenche o ID da conta, liga a capa do jogo aberto, a biblioteca e o jogo pela
   internet (colar o npsso continua como alternativa). **Fora de casa:** longe da rede de casa, o botão vira "Jogar pela internet".
5. **Atalho:** Ajustes → Consoles → "Criar atalho para jogar direto" põe na área de trabalho um atalho que já
   conecta (`LANPlay.exe --jogar "PS5-126"`). Dá para adicionar no Armoury Crate ou na Steam.

## Controles do Ally no jogo

| Botões | No PS5 |
|---|---|
| A B X Y, gatilhos, analógicos, direcional | ✕ ○ □ △, L2/R2, sticks, setas |
| Menu | Options |
| View (sozinho) | Create |
| View + Menu | menu do LANPlay: continuar, botão PS, sair, sair e pôr em repouso |
| View + B | botão PS |
| View + X | clique do touchpad |
| View + Y | mostra/esconde a barra de status |
| View + A | liga/desliga o microfone do Ally |
| View + LB | captura de tela (Imagens\LANPlay) |
| View + RB | salva o clipe dos últimos 30 s, 1 ou 2 min (Vídeos\LANPlay) |
| Tocar na tela | dedo no touchpad |
| Esc / F1 (teclado) | sair / painel |

Botões extras: em Ajustes → Controles, "Adicionar botão" e aperte o botão. M1/M2 do Ally
precisam antes virar uma tecla no Armoury Crate (por exemplo F13/F14). Ações: botão PS, Create,
touchpad, Options, L3, R3, clipe, captura, microfone, menu e barra de status.

Quando o PS5 abre o teclado dele, o LANPlay mostra uma caixa de texto com o teclado de toque do
Windows. O giroscópio do próprio Ally vai para o console (Ajustes → Controles); com um
DualSense ligado, vale o dele.

## Luzes do Ally

A cor que o jogo pede para a light bar do DualSense vai para os anéis RGB dos analógicos do Ally,
escrita direto no controle do Ally (os mesmos comandos "Aura" que o Handheld Companion usa):
azul padrão, a cor do jogador, vermelho com pouca vida… Ao sair do jogo, volta a sua cor
(Ajustes → Luzes e energia, com um teste vermelho/verde/azul). Se o Armoury Crate trocar a cor de
volta, deixe o efeito dele em Estático. A Iluminação dinâmica do Windows foi tentada antes, mas o
Windows encerrava o app (0x80073CFB): ela só atende apps empacotados.

## Bandeja e avisos

O LANPlay fica na bandeja (perto do relógio) enquanto está aberto, com "Jogar no …" no menu. Ele
avisa quando o console liga, quando um jogo abre e quando há atualização. Em Ajustes →
Windows dá para fechar a janela e deixá-lo na bandeja.

## Launchers (Winhanced e outros)

O LANPlay aceita ser aberto do mesmo jeito que o chiaki-ng e o PXPlay, então dá para pôr o caminho
do `LANPlay.exe` no lugar de um deles num launcher:

- como chiaki-ng: `LANPlay.exe stream "PS5-126" 192.168.0.20 --fullscreen --exit-app-on-stream-exit`
  (e `LANPlay.exe list`, que lista os consoles pareados);
- como PXPlay: `LANPlay.exe --integration-api=1 --launch-mode=direct-stream --console-id=<MAC>
  [--console-ip=…] [--on-stream-exit=standby]`.

Ele acorda o console se precisar (ou conecta pela internet), entra no jogo e fecha quando a sessão
acaba. Código de saída: 0 jogou, 12 console não pareado, 14 não conectou. A linha de comando
recebida fica no session.log (sem senhas).

## Imagem e hardware do Ally

- **Melhorar a imagem (GPU):** duas passadas de shader no próprio D3D11 do app: escala Lanczos-2
  quando o stream é menor que a tela (720p → 1080p) e a nitidez RCAS do FSR 1 da AMD (desfaz o
  borrado da compressão sem criar halos). Liga em Ajustes → Imagem, com controle de nitidez.
- **Modo do Ally durante o jogo:** Silencioso/Desempenho/Turbo pelo driver ATKACPI da ASUS (o
  mesmo caminho do Handheld Companion); o modo de antes volta no fim. Silencioso basta para streaming.
- **Frame gen:** o PS5 manda até 60 fps; para 120 fps na tela de 120 Hz use o AMD Fluid Motion Frames
  (AFMF) no LANPlay. A barra de status mostra a taxa da tela e o modo do Ally.

## Qualidade automática

A taxa de bits das configurações vira o máximo. O LANPlay aprende, por console, a taxa que a rede
aguenta (perdeu muitos quadros → começa 25% mais baixo da próxima vez; foi limpo → tenta 5 Mbps a
mais) e, no meio do jogo, se a rede perder quadros por 10 s, oferece "Reconectar a X Mbps" no menu
(View + Menu).

## Latência

O painel mostra **Chegada→tela** (do quadro chegar da rede até ser apresentado), a
decodificação e se ela é na GPU (D3D11VA) ou na CPU. O mesmo aparece a cada 5 s no log:
`%APPDATA%\Buzato\LANPlay\session.log`. A sincronia vertical vem desligada (menor latência;
a imagem pode rasgar em cenas rápidas) e pode ser ligada em Ajustes.

## Compilar (no Mac)

Precisa do `mingw-w64` (Homebrew). O núcleo (libchiaki e a ponte em C) vem do
[LANPlay do Mac](https://github.com/buzato/lanplay), como submódulo em `lanplay/`.

```bash
git clone --recursive https://github.com/buzato/lanplay-windows.git
scripts/build-deps.sh   # uma vez: dependências, libchiaki e a ponte
scripts/build.sh        # o app, em dist/LANPlay
```

Para ver e testar as telas sem jogar: `tools/preview/run.sh <pasta de capas> <saída>` desenha tudo
no Mac com dados de exemplo e confere a navegação, e `scripts/tour.sh` monta uma versão que passeia
sozinha pelas telas no Windows, com pasta de dados própria (`%APPDATA%\Buzato\LANPlay-teste`).

As fontes das dependências ficam em `deps/downloads`, conferidas por SHA-256 antes do uso.

## Privacidade

- O login da PSN acontece na página da própria Sony. Os tokens ficam só neste PC e só falam com
  os servidores da Sony.
- O LANPlay não manda nada para outro lugar sem você pedir. Se ele fechar de repente, a tela
  inicial pergunta se você quer enviar o log (dados técnicos: PC, rede local, consoles e jogos,
  sem senhas nem contas). Dá para deixar o envio automático em Ajustes.
- As atualizações vêm das releases deste repositório e só são instaladas com a assinatura do projeto.

## Apoiar

O LANPlay é gratuito. Se ele te ajuda, dá para pagar um café pelo botão em Ajustes.
Avisos de bug e ideias são bem-vindos nas [issues](https://github.com/buzato/lanplay-windows/issues).

## Licença

AGPL-3.0 (veja [LICENSE](LICENSE)), a mesma da libchiaki do chiaki-ng. Quem distribuir uma versão
modificada precisa publicar o código dela também.

Também usa: SDL3 (zlib), Dear ImGui (MIT), FFmpeg (LGPL-2.1), Opus (BSD), Mbed TLS (Apache-2.0),
curl (licença curl), json-c (MIT), libevent (BSD), miniupnpc (BSD) e o WebView2 Loader da Microsoft.
