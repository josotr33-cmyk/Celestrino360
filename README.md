![Celestri Music — música no Xbox 360](celestrino360-banner.png)

# Celestri Music

Música homebrew para Xbox 360, incluindo o modelo Winchester com desbloqueio por software BadUpdate e XeUnshackle. O projeto reúne o aplicativo principal e plugins DashLaunch separados.

## Downloads

Os arquivos finais estão na raiz do repositório. No celular, abra um link e toque no botão de download do GitHub.

- [Celestrino360.xex](Celestrino360.xex) — aplicativo principal, versão 1.6.6.

> O app homebrew `Celestrino360.xex` vai ser mexido em breve.
- [Celestrino360Plugin.xex](Celestrino360Plugin.xex) — plugin oficial para DashLaunch.
- [Guia do Celestrino 360](Celestrino360_LEIA-ME.txt) — instalação, controles e instruções completas.
- [Celestrino360PluginTUDO_TESTE.xex](Celestrino360PluginTUDO_TESTE.xex) — plugin (música local + DLNA + página web), build TESTE5 para testar.
- [Celestrino360PluginTUDO.ini](Celestrino360PluginTUDO.ini) — configuração do plugin.
- [Guia de comandos do plugin](Celestrino360PluginTUDO_LEIA-ME.txt) — avaliação, sequência no jogo e todos os comandos.

### Evolução das versões — antigo e novo ficam disponíveis

O novo não apaga o antigo. As duas gerações ficam publicadas para dá pra ver a evolução e, se precisar, voltar ao antigo:

- **Antigo (fallback) — Release [v1.6.6](https://github.com/josotr33-cmyk/Celestrino360/releases/tag/v1.6.6):** [Celestrino360.xex](Celestrino360.xex) (app principal v1.6.6) e [Celestrino360Plugin.xex](Celestrino360Plugin.xex) (plugin oficial local leve, só música local, sem DLNA). Se você só quer ouvir MP3 local, esta é a versão para usar: é a mais leve, não conflita — já usei com três plugins juntos sem conflito nenhum. Se preferir permanecer na versão mais leve, com menos risco de conflitar, pode continuar com ela sem problema.
- **Novo — Release [plugin-tudo-teste5](https://github.com/josotr33-cmyk/Celestrino360/releases/tag/plugin-tudo-teste5):** [Celestrino360PluginTUDO_TESTE.xex](Celestrino360PluginTUDO_TESTE.xex) (música local + DLNA + página web), com [Celestrino360PluginTUDO.ini](Celestrino360PluginTUDO.ini) e o [guia de comandos](Celestrino360PluginTUDO_LEIA-ME.txt). Esta versão nova tem um pouco mais de função: além da música local, ela transmite o áudio do celular pelo Wi-Fi, com DLNA. Se você gosta dessa ideia de transmitir pelo celular, é a versão mais interessante para usar; se não precisar disso, a anterior continua lá, mais leve.

## Celestri Music

Sou João Victor Celestrino, autor do Celestri Music (Celestrino 360), e testei esta versão pessoalmente no meu Xbox 360 Winchester. O plugin reúne, em um só arquivo, a música local do USB/HDD, o receptor DLNA do celular e a página web — sem precisar de vários plugins separados.

A parte que já está redondinha é a música local em MP3: toca estável em segundo plano enquanto você joga, com os comandos de playlist no controle, e o plugin continua leve, conflitando pouco com os outros plugins. Quando você abre a Guide para abrir outro aplicativo, a música para justamente para não brigar com o que vai abrir nem pesar na memória do Xbox.

O DLNA é a parte que ainda está em evolução. Na dashboard, em segundo plano, ele está estável e o BubbleUPnP reconheceu o "Celestrino 360 Wi-Fi" perfeitamente no meu teste — o HiCast e outros apps gratuitos de transmissão DLNA de áudio da Play Store também conseguem transmitir para o Xbox por ele. Mas durante a jogabilidade, principalmente jogando online, ele ainda precisa de ajustes: é executável e funciona, mas ainda não está estável nesse cenário. O caminho que testei foi iniciar o jogo, desligar o áudio do jogo, ligar o DLNA pelos comandos abaixo e só então conectar pelo celular. Uma observação importante: alguns aplicativos de áudio têm restrição própria e podem não deixar transmitir o áudio — isso é limitação do próprio aplicativo, não do plugin. Em compensação, os links online que testei funcionaram e o áudio fluiu normal; e, no meu teste, usei o YouTube Premium tocando em segundo plano e consegui transmitir o áudio por DLNA direto para o Xbox 360 pelo plugin. Já houve melhorias e ainda há outras a fazer — esta é uma versão em evolução para testar, não a versão final. Veja o [guia de comandos](Celestrino360PluginTUDO_LEIA-ME.txt) para a sequência completa e todos os atalhos.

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
