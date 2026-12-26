# LEGO Dimensions Recomp — Xbox UWP port

Projeto experimental de adaptação do runtime ReXGlue para UWP e Xbox Dev Mode.

## Estado

O código neste repositório veio do snapshot local de desenvolvimento **v53** disponível em 26/12/2026. É uma base de investigação, não um lançamento validado. O teste do jogo completo no Xbox não foi concluído, então este projeto não promete que o jogo funcione.

A pasta local da v50 contém um pacote compilado e diagnósticos, mas não uma árvore de fontes v50. Este repositório publica a fonte disponível da v53 e não apresenta esse código como fonte da v50.

## Conteúdo

- `sdk-port/`: fontes C/C++ e testes do SDK/runtime, incluindo as alterações experimentais para UWP/Xbox.
- `LICENSE-ReXGlue.txt`: avisos e condições de redistribuição do código ReXGlue.
- `sdk-port/LICENSE`: licença mantida na árvore de origem.

O SDK e suas dependências upstream mantêm seus próprios avisos de licença. Consulte os arquivos de licença antes de redistribuir ou criar derivados.

## Dados do jogo e arquivos de build

Este repositório **não inclui** ROM, ISO/XISO, executável original, dados extraídos, Title Update 23, áudio, vídeos, outros assets do jogo, MSIX, dependências empacotadas, certificados, chaves privadas ou logs de execução. Para compilar ou testar, use arquivos obtidos legalmente e configure os caminhos localmente.

Os scripts e dependências de compilação recuperados no PC contêm caminhos e estado específicos daquela máquina. Eles não foram publicados como configuração genérica de build.

## Compilação

A árvore usa CMake e depende do toolchain e das bibliotecas do ReXGlue, além do Windows SDK e componentes UWP adequados ao destino. O projeto ainda não possui um processo de build reproduzível e verificado em outra máquina. Consulte `sdk-port/CMakeLists.txt` e os avisos de licença para entender a base técnica.

## Avisos

Este é um projeto comunitário experimental, sem afiliação oficial com LEGO, Warner Bros. ou Microsoft. Compatibilidade, estabilidade e desempenho não estão garantidos.
