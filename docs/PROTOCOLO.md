# Protocolo placa ↔ servidor

A placa acorda, faz **uma** requisição e volta a dormir.

## Requisição

`GET {servidor}/api/display?fw=VERSAO&bat=MV&rssi=DBM&btn=B&partials=N&since_full=S&temp=C`

| Cabeçalho | Conteúdo |
|---|---|
| `X-Token` | igual à variável `DEVICE_TOKEN` do servidor |
| `X-Device` | MAC da placa |
| `X-Frame` | id da tela que a placa tem guardada (vazio após ligar) |

`btn`: 0 acordou pelo timer, 1 próxima tela, 2 tela anterior, 3 forçar atualização total.
`partials`: quantas atualizações parciais desde a última total.
`since_full`: segundos (aprox.) desde a última total. `temp`: temperatura aproximada medida no chip ESP32.

## Resposta

**204**: nada mudou. Cabeçalhos `X-Sleep` (segundos até a próxima consulta, 60 a 3600) e talvez `X-OTA` (URL de firmware novo; o firmware atual ignora, OTA está desligado).

**Opcional, nas duas respostas:** `X-Anim: bolinha,segundos,intervalo_ms,total_a_cada[,janela]` pede um teste de parciais que a placa roda sozinha, com o Wi-Fi desligado: uma bolinha branca em fundo preto que anda a cada `intervalo_ms`. O tempo de cada quadro sai no log serial. Com `janela=1` a parcial só atinge o retângulo da bolinha (janela parcial do controlador); com 0 o controlador passa pela tela toda. Faz uma total a cada `total_a_cada` quadros e outra no fim. O máximo é 120 s, e não roda fora de 5 a 40 °C. O servidor só manda isso quando um botão foi apertado.

**200**: cabeçalhos `X-Sleep`, `X-Frame` (id da tela nova; a placa devolve na próxima vez), `X-OTA` opcional,
e o corpo **V1**:

| Bytes | Campo |
|---|---|
| 0–1 | `"EI"` |
| 2 | versão do protocolo = 1 |
| 3 | flags: bit 0 = **total** (1) ou parcial (0) |
| 4 | bits por pixel = 1 (reservado para a V2) |
| 5 | reservado (0) |
| 6–7, 8–9 | canto 1: `x0`, `y0` (uint16 little-endian) |
| 10–11, 12–13 | canto 2: `x1`, `y1` (excluídos) |
| 14… | pixels do retângulo, linha por linha, 1 bit por pixel, bit mais significativo à esquerda, **1 = branco, 0 = preto** |

`x0` e `x1` são múltiplos de 8 (cada byte = 8 pixels). Tamanho dos pixels: `(x1−x0)/8 × (y1−y0)` bytes.

## O que a placa faz

1. Guarda na flash a tela inteira que está aparecendo (48 KB).
2. Copia o retângulo recebido por cima dela.
3. Escreve o "antes" e o "depois" no controlador da tela e manda atualizar:
   parcial (só o retângulo, sem piscar) ou total (tela toda pisca e limpa o fantasma).

Por que guardar a tela: o controlador (UC8179) precisa do "antes" para a atualização parcial,
mas esquece tudo quando a placa dorme. Com a cópia na flash, o servidor manda só o que mudou.

## Quem decide

O servidor: qual tela, o retângulo (o que mudou), total ou parcial e quanto tempo dormir.

Total quando: a placa não tem tela conhecida, o retângulo passa de 60% da tela, o botão 3 foi
apertado, ou por **manutenção da tela**: depois de `FULL_REFRESH_EVERY` parciais (padrão 10) e
pelo menos a cada `FULL_REFRESH_MAX_HOURS` horas (padrão 24), mesmo que nada tenha mudado.

## Cuidados com a tela no firmware

- Só formas de onda gravadas de fábrica no painel (OTP). Nenhuma LUT própria.
- Total: modo normal do fabricante, com o sensor de temperatura interno do controlador.
- Parcial: modo parcial do fabricante. A placa recusa parcial (e faz total) se a temperatura
  medida no chip estiver fora de 5–40 °C.
- Depois de cada atualização a tela é desligada (sem tensão parada nos pixels).

## V2 (planejada): tons de cinza

O byte 4 passa a valer 4 ou 8 (16 ou 256 tons) e a placa transforma em preto e branco,
com efeitos escolhidos pelo servidor (ex.: pontilhado ou o sorteio por probabilidade a cada atualização).
Um firmware V1 recusa mensagens com bpp ≠ 1, então as duas versões convivem.
