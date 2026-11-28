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

Depois disso, as novas versões chegam pelo Wi-Fi se o servidor tiver
`FIRMWARE_BASE_URL=https://pontusxk.github.io/EInkDisplay`.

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
| 1 (GPIO2) | próxima tela |
| 2 (GPIO3) | tela anterior |
| 3 (GPIO5) | atualização total agora |
| qualquer um segurado 5 s | reabre a configuração de Wi-Fi/servidor |

A ordem física dos botões ainda precisa ser conferida na placa.

## Pinos (da definição oficial da placa no CircuitPython)

SCK 7, MOSI 9, CS 44, DC 10, RST 38, BUSY 4, alimentação da tela 43, bateria 1 (÷2, habilita no 6), LED 21.
