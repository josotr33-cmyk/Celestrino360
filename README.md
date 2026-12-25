# Celestrino 360

Reprodutor de música homebrew para Xbox 360, incluindo o modelo Winchester com desbloqueio por software BadUpdate e XeUnshackle. O projeto reúne o aplicativo principal e plugins DashLaunch separados.

## Downloads

Os arquivos finais estão na raiz do repositório. No celular, abra um link e toque no botão de download do GitHub.

- [Celestrino360.xex](Celestrino360.xex) — aplicativo principal, versão 1.6.6.
- [Celestrino360Plugin.xex](Celestrino360Plugin.xex) — plugin oficial para DashLaunch.
- [Celestrino360PluginWiFi.xex](Celestrino360PluginWiFi.xex) — plugin Wi-Fi/DLNA de teste, separado do oficial.
- [Guia do Celestrino 360](Celestrino360_LEIA-ME.txt) — instalação, controles e instruções completas.
- [Guia do plugin Wi-Fi](Celestrino360PluginWiFi_LEIA-ME.txt) — instalação e instruções de teste.

**Importante:** não carregue os dois plugins ao mesmo tempo. O plugin Wi-Fi é experimental; consulte seu guia antes de substituir o oficial.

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
