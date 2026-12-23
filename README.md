# LinceDesk

Acesso remoto de tela **em C++ nativo para Windows**, feito para redes locais (LAN): rápido, sem nuvem, sem licença paga e **sem sessão RDP**.

O LinceDesk espelha a tela física de um computador da rede e envia mouse/teclado por um canal criptografado. O software que você usa continua rodando normalmente na sessão local do computador de origem — o LinceDesk não cria sessão de Área de Trabalho Remota (RDP), não instala driver de vídeo virtual e não altera a topologia de monitores.

**Versão atual: [1.0.0-beta10](https://github.com/ricardohdev/LinceDesk/releases/latest)** (Windows 10/11, 64 bits). As novidades de cada versão estão na [página de releases](https://github.com/ricardohdev/LinceDesk/releases).

## Por que acesso remoto sem RDP?

Alguns aplicativos com licenciamento vinculado ao computador ou à sessão local podem entrar em modo de avaliação (*trial*) quando executados dentro de uma sessão RDP do Windows. O LinceDesk evita esse cenário porque não usa RDP em nenhum momento: ele apenas captura a tela da sessão física e injeta mouse/teclado localmente.

Se um aplicativo licenciado localmente abrir em modo de avaliação, verifique:

- O LinceDesk está aberto **diretamente no computador** (sessão física), e não foi iniciado a partir de uma sessão RDP?
- A sessão do computador está desbloqueada e com usuário logado?
- Não há uma sessão RDP ativa ou desconectada desse computador?
- Em computadores com duas GPUs, a captura por DXGI está funcionando (veja *Desempenho e diagnóstico*)?

O LinceDesk detecta quando foi iniciado dentro de uma sessão RDP/fora do console físico e mostra um aviso na tela inicial.

## Recursos

- **Host + cliente no mesmo executável**: aba *Este computador* (servidor) e *Acessar computador* (cliente).
- **Captura DXGI Desktop Duplication** com fallback automático para **GDI BitBlt**; tenta todos os adaptadores que expõem a tela e volta a tentar DXGI periodicamente se cair para GDI.
- **Vídeo H.264** (Media Foundation, codificação pelo processador ou, opcionalmente, pela placa de vídeo) com ajuste automático de bitrate conforme a rede; telas acima de 1080p são reduzidas para 1080p na transmissão, ou enviadas na resolução nativa se você preferir.
- **Nitidez para CAD**: onde a tela está parada ou muda pouco, a imagem é enviada sem perda, pixel a pixel; o vídeo H.264 cobre só o que se move muito (pan, zoom, vídeos). Linhas finas coloridas e textos ficam idênticos aos do host.
- **Modo compatível por blocos 64×64** (quando o H.264 não está disponível): apenas regiões alteradas são enviadas, comprimidas com **LZ4** (codificação paralela em até 4 threads em quadros com muitas regiões alteradas).
- **Ritmo de quadros configurável**: 15, 24, 30 ou 60 fps (padrão 60 fps), com temporização em microssegundos para não haver deriva contra telas de 60 Hz. Quem acessa também pode mudar, no botão de fps da janela remota, sem reconectar (não altera a configuração do host e fica salvo para as próximas conexões; precisa do beta10 nos dois PCs).
- **Imagem por UDP (opcional)**: para Wi-Fi que perde pacotes. No TCP, um pacote perdido segura tudo o que vem atrás; no UDP, só o pedaço perdido é reenviado. O que o UDP não entregar em 0,3 s segue também pelo TCP, então nada se perde, e a nitidez exata é mantida. Teclado, mouse e arquivos continuam sempre no TCP.
- **Visualizador com Direct3D 11**: a placa de vídeo converte as cores e redimensiona a imagem, e cada quadro aparece assim que chega. Sem Direct3D, volta sozinho ao desenho por software (GDI, com escalonamento **AVX2**/SSE4.1 em até 4 threads).
- **Reconexão automática**: se a rede cair, a janela remota mantém a última imagem e tenta reconectar por até 2 minutos.
- **Um acesso por vez, com aviso**: se outra pessoa já estiver conectada, quem tenta entrar vê o nome do computador dela ("MATEUS já está conectado."). O nome só é informado a quem digitou a senha certa.
- **Mouse e teclado completos**: botões, roda, botões laterais, teclas modificadoras e atalhos (`Alt+Tab`, tecla Windows etc.) capturados por hook de teclado.
- **Atalhos locais no visualizador**: `Alt+F11` entra e sai da tela cheia (o `F11` sozinho e o `Esc` vão para o computador remoto), `Ctrl+Alt+End` pede `Ctrl+Alt+Del` ao host (veja *Limitações*).
- **Criptografia AES-256-GCM** via Windows CNG/BCrypt (acelerada por AES-NI) em cada registro, com nonce e AAD por sequência; autenticação mútua com **PBKDF2-HMAC-SHA256** (120.000 iterações).
- **Proteções do host**: senha aleatória de 12 caracteres (protegida com DPAPI no disco; alterar a senha em execução passa a valer imediatamente), bloqueio temporário após 5 tentativas erradas, confirmação opcional de cada conexão e bloqueio de teclado/mouse locais durante a sessão (saída de emergência: `Ctrl+Alt+F12`).
- **Ponteiro do mouse** com o formato do computador remoto (texto, redimensionar, mão etc.).
- **Área de transferência**: sincronização de texto nos dois sentidos, com opção de desligar. O que você copia em outros programas só é enviado quando você volta à janela remota, e conteúdo marcado como privado por gerenciadores de senhas nunca é enviado.
- **Acompanha a tela do host**: se a resolução mudar ou um monitor for desligado/conectado durante a sessão, a imagem se reajusta sozinha.
- **Transferência de arquivos** nos dois sentidos, com progresso e sem travar a imagem; os recebidos ficam em `Downloads\LinceDesk`. No visualizador também é possível arrastar e soltar arquivos.
- **Múltiplos monitores**: o host escolhe a tela monitorada e o cliente pode alternar entre elas na barra de ferramentas. *Todos os monitores* usa captura GDI (uma duplicação DXGI por monitor está no roadmap).
- **Serviço do Windows (opcional)**: acesso também na tela de login e nos avisos de administrador (veja *Serviço do Windows*).
- **Bandeja do sistema**, início automático do servidor, liberação de firewall com um clique (UAC) e opção de reiniciar como administrador.
- **Sem dependências em tempo de execução**: executável único, estático (~1,9 MB).

## Como usar

1. No **computador de origem** (onde está o software licenciado), faça logon físico normalmente, deixe a sessão desbloqueada e abra `LinceDesk.exe`.
2. Confira se a janela **Este computador** **não** mostra o aviso amarelo de sessão RDP. Copie o endereço IP, a porta (padrão `47890`) e a senha.
3. No **outro computador** da mesma rede, abra `LinceDesk.exe`, vá em **Acessar computador**, informe endereço, porta e senha e clique em **Conectar**.
4. Use o computador remoto normalmente. O visualizador captura o teclado quando está em foco; clique na imagem para focar.
5. Se o Firewall do Windows perguntar, permita o acesso. O botão **Liberar firewall** cria a regra de entrada só para o LinceDesk (requer administrador) e deixa escolher entre redes privadas, qualquer rede local ou qualquer origem (VPN).

Dicas:

- Fechar a janela do host (X) minimiza para a bandeja enquanto o servidor está ativo. Para encerrar de verdade, use o menu da bandeja → **Sair**.
- Com o servidor ativo, o PC não dorme. Para mudar isso, desmarque **Manter este PC acordado** no menu da bandeja (dormindo, ele não aceita conexões).
- Se o servidor estiver com o processador ocupado (jogos, por exemplo), marque **Usar a placa de vídeo para transmitir** no menu da bandeja. Alivia o processador, com um pouco mais de atraso. Se a placa não servir, o LinceDesk usa o processador.
- **Nitidez para CAD** vem ligada no menu da bandeja do servidor. Para linhas perfeitas, veja a imagem em 100% ou em tela cheia e, se a tela do servidor passar de 1080p, ligue também a resolução nativa. Os dois PCs precisam do beta9 ou mais novo.
- Telas maiores que 1920x1080 são reduzidas para 1080p na transmissão. Para ver todos os detalhes, marque **Transmitir na resolução nativa** no menu da bandeja do servidor (até 4096x2304; gasta mais rede e processador).
- Em **Acessar computador**, o último PC acessado aparece pelo nome. Clique nele para reconectar; se **Lembrar senha neste computador** estiver desmarcado, o LinceDesk pede só a senha.
- Se o Wi-Fi falha muito, abra o botão de fps da janela remota e marque **Transmitir a imagem por UDP**. A escolha fica salva, e a barra de baixo mostra **UDP** quando ele está em uso. Se a rede ou o firewall bloquear o UDP, a imagem continua por TCP e um aviso aparece. Os dois PCs precisam de uma versão com essa opção.
- **Gerar nova** troca a senha na hora, sem reiniciar o servidor.
- Na janela remota: `Alt+F11` alterna tela cheia (até o beta11, `F11`), **Enviar** (ou arrastar arquivos) transfere arquivos.

## Serviço do Windows (opcional)

Sem o serviço, o LinceDesk só mostra a área de trabalho do usuário: a imagem para na tela de login e nos avisos de administrador (UAC). Para acessar o PC também nesses momentos, clique com o botão direito no ícone da bandeja e marque **Acesso também na tela de login e avisos do Windows (serviço)**. O Windows pede permissão de administrador.

- O serviço inicia junto com o Windows, antes do login. **Quem tiver a senha acessa o PC a qualquer momento em que ele estiver ligado.**
- As opções (porta, senha, tela, fps etc.) são copiadas para o serviço ao ativá-lo. Depois de mudar alguma, clique em **Aplicar ao serviço**. **Gerar nova** já aplica a senha nova.
- Ao trocar o `LinceDesk.exe` por uma versão nova, clique em **Aplicar ao serviço** para atualizá-lo também.
- Enquanto alguém está conectado, um ícone do LinceDesk aparece na bandeja com o nome do cliente.
- Arquivos recebidos vão para `Downloads\LinceDesk` do usuário logado; sem ninguém logado, são recusados.
- A regra de firewall criada vale para redes privadas. Para outras, use **Liberar firewall** com o serviço ativo.
- Com o serviço ativo ainda não funcionam: enviar arquivos a partir do PC acessado, bloquear mouse e teclado locais e encerrar a sessão pela janela.
- Para remover, desmarque a mesma opção: serviço, arquivos e regra de firewall são apagados.

## Atualizações

As atualizações são **manuais**: baixe o novo `LinceDesk.exe` na página de releases (<https://github.com/ricardohdev/LinceDesk/releases>), confira o SHA-256 publicado (`LinceDesk.exe.sha256`), feche o LinceDesk, substitua o executável e abra novamente. O LinceDesk não se auto-atualiza e não faz download de executáveis.

Atualize os dois computadores para a mesma versão, pois o protocolo pode mudar entre versões.

## Antivírus e falsos positivos

Ferramentas de acesso remoto não assinadas digitalmente são frequentemente sinalizadas por heurística de machine learning — por exemplo `Trojan:Win32/Wacatac.C!ml` no Microsoft Defender — porque capturam a tela, usam hooks de teclado/mouse e abrem conexão de rede.

- O binário é compilado diretamente deste código público; confira o SHA-256 publicado no release (`LinceDesk.exe.sha256`).
- Se o seu antivírus bloquear, verifique o hash, relate o falso positivo à Microsoft em <https://www.microsoft.com/en-us/wdsi/filesubmission> ou adicione uma exclusão apenas da pasta do LinceDesk.
- A solução definitiva é a assinatura Authenticode do executável (ainda pendente).

## Assinatura digital

Os executáveis publicados ainda **não têm assinatura digital**, e o Windows pode mostrar o aviso do SmartScreen. Para conferir se o arquivo é o original, compare o SHA-256 com o publicado no release.

Desde o beta8, os executáveis das releases são compilados pelo GitHub Actions (`.github/workflows/release.yml`) a partir deste repositório público, com o w64devkit 2.12.1 baixado com hash SHA-256 verificado.

## Privacidade

O LinceDesk não transfere nenhuma informação para outros sistemas de rede, a não ser quando o usuário solicita: a conexão é feita diretamente entre os dois computadores escolhidos pelo usuário (IP e porta informados por ele) e todo o tráfego da sessão é criptografado de ponta a ponta. Não há telemetria, contas, servidores intermediários nem atualização automática.

## Desempenho e diagnóstico

- Defina a taxa em **Opções → Taxa de quadros** (15/24/30/60). A taxa efetiva aparece na barra de status do visualizador (quadros renderizados por segundo).
- O log fica em `%APPDATA%\LinceDesk\lince.log` e registra qual backend de captura está em uso (`DXGI Desktop Duplication` ou `GDI BitBlt` com o motivo).
- **Notebooks com duas GPUs**: se a captura cair para GDI com erro de duplicação não suportada, experimente forçar o `LinceDesk.exe` para a **GPU integrada** em *Configurações → Sistema → Tela → Elementos gráficos* (ou no painel da GPU). O LinceDesk não precisa da GPU dedicada: ele só usa a GPU para capturar a saída de vídeo e copia o quadro para a memória.
- Para medir o pipeline, execute com a variável de ambiente `LINCEDESK_PROFILE=1`; o log passa a registrar `[perfil]` (host: captura, diff, codificação+envio, fps) e `[cliente]` (fps recebidos/renderizados, tempo de pintura e de escalonamento).
- Com o UDP ligado, o log do servidor mostra no fim da sessão quantos pacotes foram enviados, quantos foram reenviados por perda e quantas imagens precisaram do TCP.
- Quando a conexão cai, o log registra a causa informada pelo Windows e há quanto tempo a última mensagem chegou, nos dois computadores.
- No Wi-Fi, o LinceDesk pede ao adaptador o modo de transmissão durante a sessão, que evita as pausas causadas pela busca por outras redes. O log informa se o adaptador aceitou.
- Em redes Wi-Fi lentas, movimentos de tela inteira (pan/zoom) podem saturar o link; para uso intenso, prefira cabo Gigabit.

## Segurança

- Handshake sem chave (`LNC1`, versão 2): nonces de 32 bytes do cliente e do servidor.
- `master = PBKDF2-HMAC-SHA256(senha, "LinceDesk/v2" || nonce_cliente || nonce_servidor, 120000)`.
- Provas mútuas: `HMAC-SHA256(master, "client-proof"/"server-proof" || nonces)`.
- Chaves AES-256 independentes por direção (`c2s-key`, `s2c-key`) e prefixos de nonce de 4 bytes.
- Registro: `[len u32][tipo u16][flags u16][ciphertext][tag 16]`; nonce = prefixo(4) || sequência(8) e AAD = cabeçalho(8) || sequência(8).
- UDP opcional: só é aberto durante uma sessão já autenticada, a pedido de quem acessa, e só aceita pacotes do IP do cliente. Cada pacote é `[sequência u64][ciphertext][tag 16]` em AES-256-GCM, com chaves próprias (`udp-c2s-key`, `udp-s2c-key`); pacotes repetidos, alterados ou antigos demais são descartados.
- Senha do host e senha de cliente opcional são gravadas com DPAPI (`CryptProtectData`) em `%APPDATA%\LinceDesk\config.ini`.
- Serviço opcional: roda como SYSTEM a partir de `Arquivos de Programas\LinceDesk`, onde só administradores gravam. A configuração e o log ficam em `data`, com leitura só para administradores e SYSTEM. A senha chega ao instalador por um pipe local restrito, e arquivos recebidos são gravados com as permissões do usuário logado.
- Bloqueio de 30 s após 5 tentativas de senha erradas por IP.
- Conexões sem senha válida não ocupam a sessão, têm 9 s no total para se autenticar e são limitadas a 8 por IP.
- Na confirmação opcional, recusar é o padrão e a falta de resposta recusa após 30 s.

> As primitivas são padrão e o AES-GCM é executado pelo CNG do Windows, mas o protocolo não passou por auditoria externa. Para exposição direta à internet, use uma VPN.

## Compilar

Requisitos: Windows 10/11 x64 e MinGW-w64 com C++20 (recomendado: [w64devkit](https://github.com/skeeto/w64devkit/releases)).

```bat
build.bat
```

O executável é gerado em `dist\LinceDesk.exe`. Com GNU Make disponível:

```bash
make          # gera dist/LinceDesk.exe
make test     # núcleo/criptografia, H.264, integração ponta a ponta, agente do serviço e nitidez
```

## Estrutura

| Arquivo | Função |
|---|---|
| `src/main.cpp` | Entrada WinMain, loop de mensagens, inicialização GDI+/Winsock |
| `src/launcher.*` | Interface do host e do cliente, bandeja |
| `src/service.*` | Serviço do Windows: supervisor, agente na sessão da tela, instalação e remoção |
| `src/desktop.*` | Acompanha a área de trabalho ativa (login, UAC) e age com a identidade do usuário |
| `src/viewer.*` | Janela remota, mouse/teclado, clipboard, arquivos, tela cheia, barras em cache |
| `src/videoview.*` | Apresentação do vídeo com Direct3D 11 |
| `src/server.*` | Servidor TCP, sessão, ritmo de quadros, blocos exatos (nitidez), ajuste de bitrate, transferências |
| `src/udp.*` | Caminho UDP opcional da imagem: criptografia por pacote, reenvio, ritmo e ordem dos quadros |
| `src/client.*` | Cliente TCP, handshake, snapshots de quadro, arquivos |
| `src/capture.*` | Enumeração de monitores, captura DXGI Desktop Duplication + fallback GDI |
| `src/h264.*` | Codificação e decodificação H.264 (Media Foundation, processador ou placa de vídeo) e conversão de cores |
| `src/scaler.*` | Redimensionamento BGRA rápido (área/bilinear, AVX2/SSE4.1, até 4 threads) |
| `src/codec.*` | LZ4 block e hash de tiles |
| `src/protocol.h` | Mensagens e recursos negociados entre cliente e servidor |
| `src/lane.h`, `src/filelane.h`, `src/workpool.h` | Threads de codificação, de arquivos e de tarefas curtas por quadro |
| `src/crypto.*` | SHA-256, HMAC, PBKDF2, ChaCha20 (legado dos testes), aleatoriedade |
| `src/net.*` | Sockets, serialização, canal AES-256-GCM (CNG) |
| `src/input.*` | Injeção SendInput, SendSAS e bloqueio de entrada local |
| `src/ui_theme.*` | Tema, desenho GDI+, clipboard, diálogo de arquivo, firewall |
| `tests/` | Testes de criptografia/codec, H.264, integração fim a fim, serviço e nitidez |

## Limitações conhecidas / roadmap

### Limitações

- Uma sessão por vez em cada host, apenas IPv4 e rede local. Pela internet, use uma VPN (sem NAT traversal).
- Sem áudio, chat ou transferência de pastas.
- A tela de login e os avisos do UAC só aparecem com o serviço do Windows ativo.
- `Ctrl+Alt+Del` só é aceito se a política *SoftwareSASGeneration* do Windows permitir serviços; o LinceDesk não altera essa política e avisa quando não está disponível. Use `Ctrl+Shift+Esc` para o Gerenciador de Tarefas.

### Já entregue

- [x] Codificação H.264 pela placa de vídeo, opcional (beta7).
- [x] Apresentação por Direct3D 11 no visualizador (beta7).
- [x] Serviço do Windows para a tela de login e o UAC (beta8).
- [x] Nitidez para CAD, com imagem sem perda onde a tela está parada (beta9).
- [x] Fps ajustável por quem acessa, sem reconectar (beta10).

### Pendente

- [ ] Assinatura digital do executável.
- [ ] Duplicação DXGI por monitor para o modo *Todos os monitores*.
- [ ] Repasse de regiões sujas do DXGI (`GetFrameDirtyRects`) para evitar recalcular hash de toda a tela.

## Licença

MIT — veja [LICENSE](LICENSE).
