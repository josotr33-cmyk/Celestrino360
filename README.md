![Celestri Music: música no Xbox 360](celestrino360-banner.png)

# Celestri Music (Celestrino 360)

Música homebrew para Xbox 360, incluindo o modelo Winchester com desbloqueio por software BadUpdate e XeUnshackle. O projeto reúne o aplicativo principal e plugins DashLaunch separados.

## Downloads

Os arquivos finais estão na raiz do repositório. No celular, abra um link e toque no botão de download do GitHub.

- [Celestrino360.xex](Celestrino360.xex): aplicativo principal, versão 1.6.6 na raiz. A atualização v1.6.28 está na [Release v1.6.28](https://github.com/josotr33-cmyk/Celestrino360/releases/tag/v1.6.28), junto com o plugin.
- [Celestrino360Plugin.xex](Celestrino360Plugin.xex): plugin oficial para DashLaunch.
- [Guia do Celestrino 360](Celestrino360_LEIA-ME.txt): instalação, controles e instruções completas.
- [Celestrino360PluginTUDO_TESTE.xex](Celestrino360PluginTUDO_TESTE.xex): plugin (música local + DLNA + página web), build TESTE5 para testar.
- [Celestrino360PluginTUDO.ini](Celestrino360PluginTUDO.ini): configuração do plugin.
- [Guia de comandos do plugin](Celestrino360PluginTUDO_LEIA-ME.txt): avaliação, sequência no jogo e todos os comandos.

### Evolução das versões: antigo e novo ficam disponíveis

O novo não apaga o antigo. As duas gerações ficam publicadas para dá pra ver a evolução e, se precisar, voltar ao antigo:

- **Antigo (fallback), Release [v1.6.6](https://github.com/josotr33-cmyk/Celestrino360/releases/tag/v1.6.6):** [Celestrino360.xex](Celestrino360.xex) (app principal v1.6.6) e [Celestrino360Plugin.xex](Celestrino360Plugin.xex) (plugin oficial local leve, só música local, sem DLNA). Se você só quer ouvir MP3 local, esta é a versão para usar: é a mais leve, não conflita, já usei com três plugins juntos sem conflito nenhum. Se preferir permanecer na versão mais leve, com menos risco de conflitar, pode continuar com ela sem problema.
- **Novo, Release [plugin-tudo-teste5](https://github.com/josotr33-cmyk/Celestrino360/releases/tag/plugin-tudo-teste5):** [Celestrino360PluginTUDO_TESTE.xex](Celestrino360PluginTUDO_TESTE.xex) (música local + DLNA + página web), com [Celestrino360PluginTUDO.ini](Celestrino360PluginTUDO.ini) e o [guia de comandos](Celestrino360PluginTUDO_LEIA-ME.txt). Esta versão nova tem um pouco mais de função: além da música local, ela transmite o áudio do celular pelo Wi-Fi, com DLNA. Se você gosta dessa ideia de transmitir pelo celular, é a versão mais interessante para usar; se não precisar disso, a anterior continua lá, mais leve.

## Celestri Music (Celestrino 360)

### Atualização atual: o que mudou da v1.6.6 para a v1.6.28

Celestri Music
Sou João Vitor Celestrino, autor do Celestri Music (Celestrino 360), e testei esta versão pessoalmente no meu Xbox 360 Winchester.
Esta atualização reúne uma mudança grande de visual e navegação, mantendo as funções que o aplicativo já tinha. O projeto ainda está em desenvolvimento, não está pronto ainda e ainda tem muito o que evoluir. Algumas funções ainda precisam de melhoria e vão ser mexidas posteriormente em novas atualizações.
O que foi acrescentado
 * Tela de boas-vindas com nome de usuário na primeira abertura, onde você pode colocar o seu nome, salvo no USB ativo e podendo ser editado ou limpo nas Configurações.
 * Aba de Configurações dedicada, com BACK, separada por assunto e navegável pelo direcional, no lugar de várias opções juntas em uma tela só.
 * Aba Visualizar ao lado de Pastas, Músicas, Artistas, Ritmos e Playlists, com a música em reprodução em destaque e botões fixos embaixo, sempre com a mesma função em qualquer layout.
 * Modo CD Central com capa grande se fundindo ao fundo, luzes acompanhando as cores da capa, ondinhas coloridas no ritmo da música e anel de luz ao redor da capa central.
 * Botões visíveis para Fila, Anterior, Pausar ou Tocar, Próxima, Repetir, Capas online e Dispositivo, além do botão Reproduzir playlist no topo da biblioteca.
 * LT e RT para voltar e pular faixas também na aba Visualizar, com a fila aberta ou fechada.
 * Ícone pequeno de play verde na música que está tocando na fila, com indicação de pausado quando a reprodução está parada.
 * Scan incremental da biblioteca, que escaneia tudo na primeira vez e depois só lê música nova ou alterada, usando o cache salvo no USB.
 * Som curto ao mover o foco e trocar de aba, com cores seguindo o banner do Celestri Music.
O que melhorou
 * Navegação reversível entre barra de abas, lista, fila e botões, com Cima e Baixo nos dois sentidos e B voltando de Visualizar para Pastas sem pausar a música.
 * Fila de reprodução e menu de Configurações mais claros, com textos mais legíveis e cursor bem destacado.
 * Capa e botões organizados como um bloco único, sem sobreposição, com a capa mini alinhada e preenchida e a capa aparecendo em todos os layouts quando existe.
 * Abertura mais rápida nas vezes seguintes pelo cache da biblioteca, sem escanear todas as músicas toda hora.
O que mudou no visual
 * Layout mais limpo para a TV, com cores do banner, capa principal menor e fileira de botões mais alta e fácil de enxergar.
 * Fundo do CD em azul estelar, com a capa de fundo brilhando e tremendo leve no ritmo e as luzes acompanhando as cores da capa atual, na mesma intensidade aprovada.
O que foi tirado ou substituído
 * Nome fixo de boas-vindas substituído pelo nome de usuário salvo de cada instalação.
 * Botão Visual duplicado removido da fileira, ficando a mudança de layout só pelo LB, que cicla todos os visuais.
 * Mini player focável no meio da biblioteca substituído por uma faixa fina informativa, com os controles na aba Visualizar.
 * Scan completo repetido a cada abertura substituído pelo scan incremental com cache.
Funções preservadas
Continuam mantidos os formatos de áudio, pastas, artistas, ritmos, playlists, capas locais e online, letras, FTP, painel web, Karaokê, idioma em português e inglês e os comandos já conhecidos.


Sou João Vitor Celestrino, autor do Celestri Music (Celestrino 360), e testei esta versão pessoalmente no meu Xbox 360 Winchester. O plugin reúne, em um só arquivo, a música local do USB/HDD, o receptor DLNA do celular e a página web, sem precisar de vários plugins separados.

A parte que já está redondinha é a música local em MP3: toca estável em segundo plano enquanto você joga, com os comandos de playlist no controle, e o plugin continua leve, conflitando pouco com os outros plugins. Quando você abre a Guide para abrir outro aplicativo, a música para justamente para não brigar com o que vai abrir nem pesar na memória do Xbox.

O DLNA é a parte que ainda está em evolução. Na dashboard, em segundo plano, ele está estável e o BubbleUPnP reconheceu o "Celestrino 360 Wi-Fi" perfeitamente no meu teste. O HiCast e outros apps gratuitos de transmissão DLNA de áudio da Play Store também conseguem transmitir para o Xbox por ele. Mas durante a jogabilidade, principalmente jogando online, ele ainda precisa de ajustes: é executável e funciona, mas ainda não está estável nesse cenário. O caminho que testei foi iniciar o jogo, desligar o áudio do jogo, ligar o DLNA pelos comandos abaixo e só então conectar pelo celular. Uma observação importante: alguns aplicativos de áudio têm restrição própria e podem não deixar transmitir o áudio, isso é limitação do próprio aplicativo, não do plugin. Em compensação, no meu teste funcionaram o YouTube, os links online e também o YouTube Premium tocando em segundo plano. O áudio fluiu normal e consegui transmitir por DLNA direto para o Xbox 360 pelo plugin. Já houve melhorias e ainda há outras a fazer, esta é uma versão em evolução para testar, não a versão final. Veja o [guia de comandos](Celestrino360PluginTUDO_LEIA-ME.txt) para a sequência completa e todos os atalhos.

Abrir o DLNA em segundo plano mexendo na dash pode ser feito normalmente, ele executa de boa. O cuidado específico é na transição de sair do jogo e voltar para a dash, inclusive de um jogo online para outra dash: nessa transição, é aconselhável desligar o DLNA antes de retornar à dash oficial, voltar para a dash e depois ligar de novo se quiser continuar usando. Isso vale principalmente para o modo DLNA, porque voltar com o DLNA ativado pode gerar conflito entre dashes. No modo normal isso é bem mais raro, mas também pode acontecer. O DLNA ainda está em fase experimental e em desenvolvimento.

No DLNA em segundo plano durante o jogo, a sequência é abrir o jogo, tirar o áudio do jogo, ligar o DLNA pelos comandos já publicados e transmitir pelo celular. Ao retornar, desligue o DLNA antes de voltar para a dash, retorne à dash e só depois volte a utilizar o DLNA se quiser.

A versão sem pausa automática do plugin está na Release [plugin-tudo-teste6-sem-pausa](https://github.com/josotr33-cmyk/Celestrino360/releases/tag/plugin-tudo-teste6-sem-pausa): a única mudança em relação à TESTE5 é que a música não pausa sozinha ao entrar em jogo, aplicativo ou título e ao voltar para a dash Series 360 ou oficial. A pausa manual continua pelos comandos já existentes.

Nota: o plugin com DLNA ainda é experimental. Testei somente no meu Xbox 360 Winchester e em consoles de pessoas com quem tenho contato, e nesses testes funcionou perfeitamente, sem problemas. Não testei em outros modelos, então não sei como se comporta em todos os consoles. Se quiser testar, fique à vontade.

## Recursos

- Reprodução de músicas, navegação por pastas, playlists e equalizadores.
- Modo Karaokê com microfone pelo celular, mesa de som e letras sincronizadas.
- Painel web e controle pelo celular usando QR Code.
- Transferência por FTP e recepção DLNA na rede local.
- Seis layouts, capas e visualização de letras.
- Interface em português e inglês.

## Como começar

1. Baixe o aplicativo e o [guia principal](Celestrino360_LEIA-ME.txt).
2. Copie `Celestrino360.xex` para o USB ou HDD do Xbox e abra-o no console já preparado com BadUpdate e XeUnshackle.
3. Para o painel web, conecte o Xbox e o celular à mesma rede e use o QR Code ou o endereço exibido no aplicativo.
4. Para cantar, abra a aba **Karaokê** no painel e siga as instruções do guia para habilitar o microfone. O guia descreve uma configuração especial do Chrome para acesso pelo endereço HTTP local; ela reduz a proteção do navegador para o endereço configurado.

A versão 1.6.6 mostra avisos de calor baseados no **tempo de uso intenso**, não em uma leitura real de temperatura. O guia principal registra um desligamento durante uma sessão de karaokê na versão anterior e recomenda evitar sessões longas até identificar a causa.

## Código-fonte

- `src/`: código do aplicativo.
- `shaders/`: shaders da interface.
- `tests/`: testes para execução em computador.
- `tools/`: ferramenta de geração de fonte.
- `third_party/`: bibliotecas de terceiros incluídas no projeto.
- `Makefile`: configuração de compilação com o toolchain XSDK.

O `Makefile` original contém caminhos específicos do ambiente de compilação e precisa ser adaptado para outro ambiente. Os arquivos `.xex` finais já estão disponíveis para download; não é necessário compilar para utilizá-los.
