# EInkDisplay

Firmware do painel e-ink (**TRMNL 7.5" OG DIY Kit**: XIAO ESP32-S3 Plus, tela 800×480 P&B, UC8179/GDEY075T7)
e a página para gravá-lo pelo navegador. O servidor fica em [EInkServer](https://github.com/PontusXK/EInkServer).

> ⚠️ **Ainda não testado na placa.** Compila no GitHub Actions; o desenho na tela só vamos confirmar quando você gravar.

## Gravar

1. Uma vez: **Settings → Pages → Source: GitHub Actions**.
2. Cada push em `main` compila e publica em **https://pontusxk.github.io/EInkDisplay/**.
3. Abra essa página no Chrome/Edge com a placa no USB-C e clique em **Gravar no painel**.
4. A tela pede para conectar no Wi-Fi **Painel-eink** pelo celular e preencher: Wi-Fi da casa,
   endereço do servidor (ex.: `https://einkserver.onrender.com`) e o `DEVICE_TOKEN`.

A rede de configuração tem senha: ela aparece na tela e é diferente em cada placa.
Se ninguém configurar em 10 min, a placa dorme até você apertar um botão.

**Atualização pelo Wi-Fi (OTA) está desligada** por segurança: a conexão ainda não confere o
certificado do servidor. Novas versões: grave de novo pela página acima, pelo USB.

## O que o firmware faz

Acorda → Wi-Fi → `GET /api/display` → aplica o retângulo recebido (total ou parcial) → desliga a tela → dorme.
Protocolo V1 em [docs/PROTOCOLO.md](docs/PROTOCOLO.md).

- Guarda a tela atual na flash, para o servidor mandar só o retângulo que mudou.
- Só formas de onda de fábrica (OTP), nenhuma LUT própria. Total com o sensor de temperatura do controlador.
- Parcial só entre 5 e 40 °C (temperatura aproximada do chip); fora disso faz total.
- Toda total zera a contagem de parciais e o relógio de 24 h.

## Botões

| Botão | Ação |
|---|---|
| KEY1 (GPIO2) | busca no servidor agora |
| KEY2 (GPIO3) | próximo modo (volta ao primeiro depois do último) |
| KEY3 (GPIO5) | atualização total agora, só na placa (sem rede; redesenha o que já está na tela) |
| qualquer um segurado 5 s | reabre a configuração de Wi-Fi/servidor |

A ordem física dos botões ainda precisa ser conferida na placa.

## Pinos (da definição oficial da placa no CircuitPython)

SCK 7, MOSI 9, CS 44, DC 10, RST 38, BUSY 4, alimentação da tela 43, bateria 1 (÷2, habilita no 6), LED 21.

## Licença e componentes de terceiros

O firmware usa a biblioteca [GxEPD2](https://github.com/ZinggJM/GxEPD2) (GPL-3.0), então o firmware
inteiro é distribuído sob **GPL-3.0** ([LICENSE](LICENSE)); o código-fonte é este repositório.
Também usa [WiFiManager](https://github.com/tzapu/WiFiManager) (MIT), o núcleo Arduino para ESP32
da Espressif (LGPL-2.1/Apache-2.0) e, na página de gravação, [ESP Web Tools](https://github.com/esphome/esp-web-tools) (Apache-2.0).
Este projeto não usa nenhum serviço, firmware ou marca do TRMNL; o nome aparece só para identificar o kit.
