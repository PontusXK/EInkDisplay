// Firmware do painel e-ink (TRMNL 7.5" OG DIY Kit: XIAO ESP32-S3 Plus + driver board + painel 800x480 UC8179).
//
// Ciclo: acorda -> Wi-Fi -> GET {servidor}/api/display -> desenha (completa ou parcial) -> dorme.
// Sessão (pedida pelo celular, ou com USB): fica acordada consultando a cada ~0,5 s até o servidor encerrar.
// A placa não decide nada sobre o conteúdo: o servidor manda a tela pronta (ver docs/PROTOCOLO.md).
//
// NÃO TESTADO EM HARDWARE ainda. Pinos tirados da definição da placa no CircuitPython
// (seeed_xiao_esp32_s3_trmnl_diy_kit) e do wiki da Seeed.

#include <Arduino.h>
#include <SPI.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <HTTPUpdate.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <WiFiManager.h>
#include <GxEPD2_BW.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <Fonts/FreeSans12pt7b.h>
#include <esp_sleep.h>
#include <driver/rtc_io.h>
#include <driver/gpio.h>
#include <soc/usb_serial_jtag_struct.h>

// Versão gravada pelo GitHub Actions (variável FW_VERSION); compilado à mão vira "dev"
#ifndef FW_VERSION
#define FW_VERSION ""
#endif
static const char* FW = sizeof(FW_VERSION) > 1 ? FW_VERSION : "dev";

// ---------- Pinos (GPIO) ----------
static const int PIN_EPD_SCK = 7;
static const int PIN_EPD_MOSI = 9;
static const int PIN_EPD_CS = 44;
static const int PIN_EPD_DC = 10;
static const int PIN_EPD_RST = 38;
static const int PIN_EPD_BUSY = 4;
static const int PIN_PWR_EN = 43;   // liga a alimentação do painel
static const int PIN_BAT_ADC = 1;   // divisor 1:2
static const int PIN_ADC_EN = 6;    // liga o divisor só na hora de medir
static const int PIN_BTN[3] = {2, 3, 5};  // botões (LOW = apertado)

static const int W = 800, H = 480;
static const size_t FRAME_BYTES = W * H / 8;

// ---------- Driver da tela: só formas de onda de fábrica (OTP), nenhuma LUT própria ----------
// GxEPD2_750_GDEY075T7 já usa a forma de onda parcial gravada pelo fabricante no painel.
// Única mudança: a atualização TOTAL usa o modo normal do fabricante, que lê o sensor de
// temperatura interno do controlador (o padrão da biblioteca força o modo "rápido",
// que tem faixa de temperatura menor). É o mesmo caminho da biblioteca com useFastFullUpdate=false.
class Panel : public GxEPD2_750_GDEY075T7 {
 public:
  using GxEPD2_750_GDEY075T7::GxEPD2_750_GDEY075T7;
  using GxEPD2_750_GDEY075T7::refresh;
  void refresh(bool partial_update_mode = false) {
    if (partial_update_mode) return GxEPD2_750_GDEY075T7::refresh(true);
    if (!_power_is_on) {
      _writeCommand(0x04);  // power on
      _waitWhileBusy("PowerOn", power_on_time);
      _power_is_on = true;
    }
    _writeCommand(0xE0);  // Cascade Setting: sem temperatura fixa
    _writeData(0x00);
    _writeCommand(0x41);  // usa o sensor de temperatura interno
    _writeData(0x00);
    _writeCommand(0x12);  // display refresh (forma de onda total do OTP)
    _waitWhileBusy("FullRefresh", 5000);
    _using_partial_mode = false;  // a próxima parcial reconfigura tudo
    _initial_refresh = false;
  }
  // Parcial só dentro de uma janela (comandos 0x91/0x90/0x92 do controlador, como no exemplo
  // do fabricante): os pixels fora do retângulo não recebem nenhum pulso. Mesma forma de onda
  // OTP da parcial normal; a biblioteca deixa isso desligado por padrão (usePartialUpdateWindow).
  // Desliga as tensões do painel entre atualizações (a memória do controlador continua);
  // a próxima escrita reconfigura o modo parcial e religa.
  void powerOffKeepRam() {
    powerOff();
    _using_partial_mode = false;
  }
  // Chamar depois de writeImagePart (que já deixa o controlador no modo parcial e ligado).
  // x e w múltiplos de 8, retângulo dentro da tela.
  void refreshWindow(uint16_t x, uint16_t y, uint16_t w, uint16_t h) {
    if (!_using_partial_mode || !_power_is_on) return refresh(int16_t(x), int16_t(y), int16_t(w), int16_t(h));
    uint16_t xe = (x + w - 1) | 7, ye = y + h - 1;
    x &= 0xFFF8;
    _writeCommand(0x91);  // partial in
    _writeCommand(0x90);  // janela: x, x final, y, y final
    _writeData(x >> 8);
    _writeData(x & 0xFF);
    _writeData(xe >> 8);
    _writeData(xe & 0xFF);
    _writeData(y >> 8);
    _writeData(y & 0xFF);
    _writeData(ye >> 8);
    _writeData(ye & 0xFF);
    _writeData(0x01);
    _writeCommand(0x12);  // display refresh
    _waitWhileBusy("parcial janela", partial_refresh_time);
    _writeCommand(0x92);  // partial out
  }
};

// O buffer de 48 KB do GxEPD2 só é usado para as telas de aviso (configuração/erro).
GxEPD2_BW<Panel, Panel::HEIGHT> display(Panel(PIN_EPD_CS, PIN_EPD_DC, PIN_EPD_RST, PIN_EPD_BUSY));

// A atualização parcial só é feita nesta faixa (temperatura aproximada, medida no chip ESP32,
// que fica alguns graus acima do ambiente). Fora dela, a placa faz total.
static const float PARTIAL_MIN_C = 5, PARTIAL_MAX_C = 40;

// ---------- Memória que sobrevive ao deep sleep ----------
RTC_DATA_ATTR char rtcFrame[24] = "";   // id da tela que está aparecendo
RTC_DATA_ATTR uint16_t rtcPartials = 0;  // parciais desde a última completa
RTC_DATA_ATTR uint8_t rtcFails = 0;      // falhas seguidas de rede
RTC_DATA_ATTR uint8_t rtcOtaFails = 0;
RTC_DATA_ATTR uint32_t rtcLastSleep = 60;  // último sono pedido pelo servidor (s)
RTC_DATA_ATTR uint32_t rtcSinceFull = 0;  // segundos (aprox.) desde a última total, até o início deste ciclo
static uint32_t fullBaseMs = 0;            // millis() de quando rtcSinceFull foi zerado neste ciclo

static void markFull() {
  rtcPartials = 0;
  rtcSinceFull = 0;
  fullBaseMs = millis();
}
static uint32_t sinceFullNow() {
  return rtcSinceFull + (millis() - fullBaseMs) / 1000;
}

Preferences prefs;
String serverUrl, deviceToken;

// ---------- Utilidades ----------
static void dbg(const char* fmt, ...) {
  char buf[256];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  Serial.println(buf);
}

static uint32_t readBatteryMv() {
  pinMode(PIN_ADC_EN, OUTPUT);
  digitalWrite(PIN_ADC_EN, HIGH);
  delay(10);
  analogSetPinAttenuation(PIN_BAT_ADC, ADC_11db);
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(PIN_BAT_ADC);
  digitalWrite(PIN_ADC_EN, LOW);
  return (sum / 16) * 2;  // divisor 1:2
}

static void panelPower(bool on) {
  gpio_hold_dis((gpio_num_t)PIN_PWR_EN);
  pinMode(PIN_PWR_EN, OUTPUT);
  digitalWrite(PIN_PWR_EN, on ? HIGH : LOW);
  if (on) delay(100);  // dá tempo da alimentação da tela estabilizar
}

static bool displayOn = false;  // controlador acordado (entre displayBegin e displayEnd)
static bool ctlSync = false;    // memória do controlador ("antes" e "depois") == screen

static void displayBegin() {
  displayOn = true;
  ctlSync = false;
  panelPower(true);
  SPI.begin(PIN_EPD_SCK, -1, PIN_EPD_MOSI, PIN_EPD_CS);
  // initial=false: não limpa a tela ao iniciar, nós mesmos escrevemos as duas memórias
  // Pulso de reset de 20 ms e 150 ms de espera, os mesmos tempos da biblioteca oficial da Seeed
  display.init(115200, false, 20, false);
  delay(150);
  dbg("tela: BUSY=%d (1 = pronta)", digitalRead(PIN_EPD_BUSY));
}

static void displayEnd() {
  display.hibernate();  // dormir apaga a memória do controlador
  displayOn = false;
  ctlSync = false;
}

// Tela de aviso desenhada na própria placa (usada sem servidor)
static void showMessage(const char* title, const String& body) {
  displayBegin();
  display.setRotation(0);
  display.setFullWindow();
  display.firstPage();
  do {
    display.fillScreen(GxEPD_WHITE);
    display.setTextColor(GxEPD_BLACK);
    display.setFont(&FreeSansBold18pt7b);
    display.setCursor(40, 80);
    display.print(title);
    display.setFont(&FreeSans12pt7b);
    int y = 140;
    int start = 0;
    while (start <= (int)body.length()) {
      int nl = body.indexOf('\n', start);
      if (nl < 0) nl = body.length();
      display.setCursor(40, y);
      display.print(body.substring(start, nl));
      y += 36;
      start = nl + 1;
    }
    display.setCursor(40, H - 30);
    display.print(String("firmware ") + FW);
  } while (display.nextPage());
  displayEnd();
  rtcFrame[0] = 0;  // a tela não é mais a que o servidor conhece
  markFull();
}

// ---------- Configuração (portal Wi-Fi) ----------
static void loadConfig() {
  prefs.begin("painel", true);
  serverUrl = prefs.getString("server", "");
  deviceToken = prefs.getString("token", "");
  prefs.end();
}

static void deepSleep(uint32_t seconds);

static void runConfigPortal() {
  // Senha da rede de configuração: diferente em cada placa (vem do MAC) e só aparece na tela,
  // então só quem está olhando a placa consegue configurar.
  char apPass[9];
  snprintf(apPass, sizeof(apPass), "%08lx", (unsigned long)(ESP.getEfuseMac() >> 16));
  showMessage("Configurar o painel",
              String("1. No celular, conecte na rede Wi-Fi \"Painel-eink\"\n"
                     "   senha: ") + apPass + "\n"
              "2. Abra a pagina que aparecer (ou 192.168.4.1).\n"
              "3. Escolha seu Wi-Fi e preencha o endereco do servidor\n"
              "   (ex.: https://einkserver.onrender.com) e o token.\n"
              "Para voltar aqui depois: segure um botao por 5 s.");
  WiFiManager wm;
  WiFiManagerParameter pServer("server", "Endereco do servidor", serverUrl.c_str(), 120);
  WiFiManagerParameter pToken("token", "DEVICE_TOKEN", deviceToken.c_str(), 64);
  wm.addParameter(&pServer);
  wm.addParameter(&pToken);
  wm.setConfigPortalTimeout(600);
  wm.setBreakAfterConfig(true);
  bool ok = wm.startConfigPortal("Painel-eink", apPass);
  String s = pServer.getValue();
  s.trim();
  while (s.endsWith("/")) s.remove(s.length() - 1);
  if (s.length()) {
    prefs.begin("painel", false);
    prefs.putString("server", s);
    prefs.putString("token", pToken.getValue());
    prefs.end();
  }
  dbg("portal terminou ok=%d server=%s", ok, s.c_str());
  if (!s.length() && serverUrl.isEmpty()) {
    // Ninguém configurou em 10 min: dorme até apertarem um botão, sem gastar bateria com o Wi-Fi ligado
    showMessage("Configuracao nao concluida", "Aperte qualquer botao para tentar de novo.");
    deepSleep(0);
  }
  ESP.restart();
}

// ---------- Rede ----------
static bool connectWifi() {
  WiFi.mode(WIFI_STA);
  WiFi.begin();  // usa a rede salva pelo portal
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) delay(100);
  dbg("wifi %s em %lu ms", WiFi.status() == WL_CONNECTED ? "ok" : "FALHOU", millis() - t0);
  return WiFi.status() == WL_CONNECTED;
}

static size_t readExactly(Stream* s, uint8_t* buf, size_t len, uint32_t timeoutMs) {
  size_t got = 0;
  uint32_t last = millis();
  while (got < len && millis() - last < timeoutMs) {
    int avail = s->available();
    if (avail > 0) {
      int n = s->readBytes(buf + got, min((size_t)avail, len - got));
      if (n > 0) {
        got += n;
        last = millis();
      }
    } else {
      delay(2);
    }
  }
  return got;
}

// seconds = 0: só acorda por botão
static void deepSleep(uint32_t seconds) {
  if (seconds) rtcLastSleep = seconds;
  dbg("dormindo %lu s", seconds);
  rtcSinceFull = sinceFullNow() + seconds;
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  // Painel desligado durante o sono (a imagem continua na tela)
  digitalWrite(PIN_PWR_EN, LOW);
  gpio_hold_en((gpio_num_t)PIN_PWR_EN);
  gpio_deep_sleep_hold_en();

  uint64_t mask = 0;
  for (int i = 0; i < 3; i++) {
    rtc_gpio_pullup_en((gpio_num_t)PIN_BTN[i]);
    rtc_gpio_pulldown_dis((gpio_num_t)PIN_BTN[i]);
    mask |= 1ULL << PIN_BTN[i];
  }
  esp_sleep_pd_config(ESP_PD_DOMAIN_RTC_PERIPH, ESP_PD_OPTION_ON);
  esp_sleep_enable_ext1_wakeup(mask, ESP_EXT1_WAKEUP_ANY_LOW);
  if (seconds) esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
  Serial.flush();
  esp_deep_sleep_start();
}

// Qual botão acordou a placa: 0 nenhum, 1..3
static int wakeButton() {
  if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_EXT1) return 0;
  uint64_t st = esp_sleep_get_ext1_wakeup_status();
  for (int i = 0; i < 3; i++)
    if (st & (1ULL << PIN_BTN[i])) return i + 1;
  return 0;
}

static bool buttonHeld(int idx, uint32_t ms) {
  pinMode(PIN_BTN[idx], INPUT_PULLUP);
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    if (digitalRead(PIN_BTN[idx]) == HIGH) return false;
    delay(20);
  }
  return true;
}

// ---------- Tela guardada na flash ----------
// A placa guarda a tela inteira que está aparecendo (48 KB). Assim o servidor só
// precisa mandar o retângulo que mudou, e a placa remonta o "antes" e o "depois"
// que o controlador precisa para a atualização parcial (ele esquece tudo ao dormir).
static const char* SCREEN_FILE = "/tela.bin";

static bool loadScreen(uint8_t* buf) {
  memset(buf, 0xFF, FRAME_BYTES);  // branco
  if (!rtcFrame[0] || !LittleFS.begin(true)) return false;
  File f = LittleFS.open(SCREEN_FILE, "r");
  if (!f) return false;
  size_t n = f.read(buf, FRAME_BYTES);
  f.close();
  if (n != FRAME_BYTES) {
    memset(buf, 0xFF, FRAME_BYTES);
    return false;
  }
  return true;
}

static void saveScreen(const uint8_t* buf) {
  if (!LittleFS.begin(true)) return;
  File f = LittleFS.open(SCREEN_FILE, "w");
  if (!f) return;
  f.write(buf, FRAME_BYTES);
  f.close();
}

// ---------- Mensagem V1 do servidor (docs/PROTOCOLO.md) ----------
// 14 bytes: "EI", versão=1, flags (bit0 = total), bpp=1, reservado,
//           x0, y0, x1, y1 (uint16 little-endian; x0/x1 múltiplos de 8; x1/y1 exclusivos)
// depois: pixels do retângulo, 1 bit por pixel, 1 = branco.
// keep = true (sessão): o controlador continua acordado e a tela só é salva na flash no fim.
static bool applyUpdate(Stream* s, uint8_t* screen, uint8_t* prev, bool keep) {
  uint8_t h[14];
  if (readExactly(s, h, sizeof(h), 20000) != sizeof(h)) return false;
  uint16_t x0 = h[6] | h[7] << 8, y0 = h[8] | h[9] << 8, x1 = h[10] | h[11] << 8, y1 = h[12] | h[13] << 8;
  bool full = h[3] & 1;
  bool window = h[3] & 2;  // parcial só dentro do retângulo
  uint8_t bpp = h[4];
  if (h[0] != 'E' || h[1] != 'I' || h[2] != 1 || bpp != 1 || x0 % 8 || x1 % 8 || x0 >= x1 || y0 >= y1 || x1 > W || y1 > H) {
    dbg("cabecalho invalido");
    return false;
  }
  memcpy(prev, screen, FRAME_BYTES);  // "antes"
  size_t rowBytes = (x1 - x0) / 8;
  for (uint16_t y = y0; y < y1; y++) {
    if (readExactly(s, screen + (size_t)y * (W / 8) + x0 / 8, rowBytes, 20000) != rowBytes) {
      dbg("corpo incompleto na linha %u", y);
      ctlSync = false;  // a tela na memória ficou pela metade
      return false;
    }
  }

  float t = temperatureRead();
  if (!full && (t < PARTIAL_MIN_C || t > PARTIAL_MAX_C)) {
    dbg("temperatura %.1f C fora da faixa da parcial: fazendo total", t);
    full = true;
  }
  if (!displayOn) displayBegin();
  uint16_t w = x1 - x0, hh = y1 - y0;
  if (full) {
    memset(prev, 0xFF, FRAME_BYTES);  // "antes" = branco, como numa tela recém-ligada
    display.epd2.writeImageToPrevious(prev, 0, 0, W, H);
    display.epd2.writeImage(screen, 0, 0, W, H);
    display.epd2.refresh(false);
    markFull();
  } else {
    // Fora do retângulo "antes" == "depois", então só o retângulo muda.
    if (ctlSync) {
      // Sessão: o controlador já tem a tela anterior nas duas memórias (ele copia "depois" para
      // "antes" a cada atualização), então basta mandar o retângulo novo.
      display.epd2.writeImagePart(screen, x0, y0, W, H, x0, y0, w, hh);
    } else {
      display.epd2.writeImageToPrevious(prev, 0, 0, W, H);
      display.epd2.writeImage(screen, 0, 0, W, H);
    }
    if (window) display.epd2.refreshWindow(x0, y0, w, hh);
    else display.epd2.refresh(x0, y0, w, hh);
    rtcPartials++;
  }
  if (keep) {
    display.epd2.powerOffKeepRam();
    ctlSync = true;
  } else {
    displayEnd();
    saveScreen(screen);
  }
  dbg("desenhado %s%s (%u,%u)-(%u,%u)", full ? "total" : "parcial", window && !full ? " (janela)" : "", x0, y0, x1, y1);
  return true;
}

// ---------- KEY3: atualização total só na placa ----------
// Redesenha a tela que já está guardada com uma total (limpa o fantasma). Não usa a rede
// nem muda o conteúdo. keep = true: na sessão, o controlador continua acordado.
static void localFullRefresh(uint8_t* screen, uint8_t* prev, bool keep) {
  uint32_t t0 = millis();
  if (!displayOn) displayBegin();
  memset(prev, 0xFF, FRAME_BYTES);  // "antes" = branco, como em toda total
  display.epd2.writeImageToPrevious(prev, 0, 0, W, H);
  display.epd2.writeImage(screen, 0, 0, W, H);
  display.epd2.refresh(false);
  markFull();
  if (keep) {
    display.epd2.powerOffKeepRam();
    ctlSync = true;
  } else {
    displayEnd();
  }
  dbg("total local (KEY3) em %lu ms", millis() - t0);
}

// Acordou pelo KEY3: total local e volta a dormir. Devolve false se não há tela guardada.
static bool key3FromSleep() {
  uint8_t* screen = (uint8_t*)(psramFound() ? ps_malloc(FRAME_BYTES * 2) : malloc(FRAME_BYTES * 2));
  if (!screen) return false;
  bool ok = loadScreen(screen);
  if (ok) localFullRefresh(screen, screen + FRAME_BYTES, false);
  free(screen);
  return ok;
}

// ---------- Conversa com o servidor ----------
// USB: não há um fio que diga "cabo ligado" nesta placa, então a placa estima:
// computador conectado (a USB recebe um sinal a cada 1 ms) ou bateria acima de 4,15 V
// (o carregador segura a bateria em ~4,2 V). Um carregador de tomada com a bateria já
// cheia e descansada pode não ser percebido.
static bool usbHost() {
  uint32_t a = USB_SERIAL_JTAG.fram_num.sof_frame_index;
  delay(3);
  return USB_SERIAL_JTAG.fram_num.sof_frame_index != a;
}

static bool usbPowered(uint32_t batMv) {
  return usbHost() || batMv >= 4150;
}

struct Resp {
  int code = 0;
  uint32_t sleepS = 300;
  long sessMs = -1;  // -1: sem cabeçalho X-Sessao
  String ota;
};

static WiFiClientSecure secureClient;
static WiFiClient plainClient;
static HTTPClient http;

// Uma consulta ao servidor. frame = id da tela que está aparecendo (atualizado aqui).
// Devolve false se a rede/servidor falhou ou a resposta veio quebrada.
static bool requestDisplay(int btn, bool inSession, bool usb, uint32_t batMv, uint8_t* screen, uint8_t* prev,
                           char* frame, size_t frameLen, bool keep, Resp& r) {
  String url = serverUrl + "/api/display?fw=" + FW + "&bat=" + String(batMv) + "&rssi=" + String(WiFi.RSSI()) +
               "&btn=" + String(btn) + "&partials=" + String(rtcPartials) +
               "&since_full=" + String(sinceFullNow()) + "&temp=" + String(temperatureRead(), 1) +
               "&usb=" + String(usb ? 1 : 0) + "&sessao=" + String(inSession ? 1 : 0);
  bool https = serverUrl.startsWith("https");
  if (https) secureClient.setInsecure();  // simplificação: não valida o certificado do servidor
  http.setReuse(true);  // na sessão, reaproveita a conexão (sem refazer o TLS a cada 0,5 s)
  http.setTimeout(inSession ? 15000 : 60000);  // o Render grátis pode levar ~1 min para acordar
  http.setConnectTimeout(inSession ? 15000 : 60000);
  if (!http.begin(https ? (WiFiClient&)secureClient : plainClient, url)) return false;
  const char* keys[] = {"X-Sleep", "X-Frame", "X-OTA", "X-Sessao"};
  http.collectHeaders(keys, 4);
  http.addHeader("X-Token", deviceToken);
  http.addHeader("X-Device", WiFi.macAddress());
  http.addHeader("X-Frame", frame);
  r.code = http.GET();
  if (!inSession || r.code != 204) dbg("GET %s -> %d", url.c_str(), r.code);

  r.sleepS = http.header("X-Sleep").toInt();
  if (r.sleepS < 60 || r.sleepS > 3600) r.sleepS = 300;
  r.ota = http.header("X-OTA");
  r.sessMs = http.hasHeader("X-Sessao") ? http.header("X-Sessao").toInt() : -1;

  if (r.code == 200) {
    String newId = http.header("X-Frame");
    bool ok = applyUpdate(http.getStreamPtr(), screen, prev, keep);
    if (!ok) {
      frame[0] = 0;  // na dúvida, pede tela inteira na próxima
      http.end();
      return false;
    }
    strlcpy(frame, newId.c_str(), frameLen);
    http.end();
    return true;
  }
  http.end();
  return r.code == 204;
}

// ---------- Sessão: acordada, consultando rápido ----------
static volatile uint8_t pressedBtn = 0;
static void IRAM_ATTR onBtn0() { pressedBtn = 1; }
static void IRAM_ATTR onBtn1() { pressedBtn = 2; }
static void IRAM_ATTR onBtn2() { pressedBtn = 3; }

// Devolve os segundos de sono depois que a sessão acaba.
static uint32_t runSession(uint32_t pollMs, uint8_t* screen, uint8_t* prev, uint32_t batMv, uint32_t sleepS) {
  char frame[sizeof(rtcFrame)];
  strlcpy(frame, rtcFrame, sizeof(frame));
  attachInterrupt(PIN_BTN[0], onBtn0, FALLING);
  attachInterrupt(PIN_BTN[1], onBtn1, FALLING);
  attachInterrupt(PIN_BTN[2], onBtn2, FALLING);
  pressedBtn = 0;
  bool usb = usbPowered(batMv);
  uint32_t lastBat = millis(), started = millis();
  unsigned fails = 0, polls = 0;
  dbg("sessao aberta: consultando a cada %lu ms", pollMs);

  while (true) {
    uint32_t t0 = millis();
    int btn = pressedBtn;
    pressedBtn = 0;
    if (btn == 3) {  // KEY3: total na hora, sem esperar o servidor
      localFullRefresh(screen, prev, true);
      btn = 0;
    }
    if (millis() - lastBat > 30000) {
      batMv = readBatteryMv();
      usb = usbPowered(batMv);
      lastBat = millis();
    }
    if (WiFi.status() != WL_CONNECTED && !connectWifi()) break;

    Resp r;
    bool ok = requestDisplay(btn, true, usb, batMv, screen, prev, frame, sizeof(frame), true, r);
    polls++;
    if (!ok) {
      if (++fails >= 20) {  // ~20 falhas seguidas: desiste e volta a dormir
        dbg("sessao: servidor nao responde, encerrando");
        break;
      }
      if (btn) pressedBtn = btn;  // tenta mandar o botão de novo
      delay(1000);
      continue;
    }
    fails = 0;
    sleepS = r.sleepS;
    if (r.sessMs <= 0) break;  // o servidor encerrou a sessão
    pollMs = constrain((uint32_t)r.sessMs, 200u, 10000u);
    uint32_t dt = millis() - t0;
    if (dt < pollMs) delay(pollMs - dt);
  }

  for (int i = 0; i < 3; i++) detachInterrupt(PIN_BTN[i]);
  if (displayOn) {
    displayEnd();
    saveScreen(screen);  // salva na flash só no fim (poupa a memória flash)
  }
  strlcpy(rtcFrame, frame, sizeof(rtcFrame));
  dbg("sessao encerrada depois de %lu s e %u consultas", (millis() - started) / 1000, polls);
  return sleepS;
}

// ---------- Ciclo principal ----------
static uint32_t cycle(int btn) {
  uint32_t batMv = readBatteryMv();
  bool usb = usbPowered(batMv);
  if (!connectWifi()) {
    rtcFails++;
    if (rtcFails == 3) showMessage("Sem Wi-Fi", "Nao consegui conectar na rede salva.\nVou continuar tentando.\nPara trocar a rede: segure um botao por 5 s.");
    return min(60UL << min((int)rtcFails, 5), 1800UL);
  }

  // Buffers: a tela inteira atual (guardada na flash) e uma cópia para o "antes"
  uint8_t* screen = (uint8_t*)(psramFound() ? ps_malloc(FRAME_BYTES * 2) : malloc(FRAME_BYTES * 2));
  if (!screen) return 300;
  uint8_t* prev = screen + FRAME_BYTES;
  if (!loadScreen(screen)) rtcFrame[0] = 0;  // sem a tela guardada, o servidor manda a inteira

  Resp r;
  bool ok = requestDisplay(btn, false, usb, batMv, screen, prev, rtcFrame, sizeof(rtcFrame), false, r);
  if (!ok) {
    free(screen);
    if (r.code == 200) return 120;  // resposta quebrada: tenta logo
    rtcFails++;
    if (rtcFails == 3) {
      String msg = "O servidor respondeu " + String(r.code) + ".\n" + serverUrl +
                   (r.code == 401 ? "\nToken errado? Segure um botao por 5 s para corrigir." : "\nVou continuar tentando.");
      showMessage("Servidor com problema", msg);
    }
    return min(60UL << min((int)rtcFails, 5), 1800UL);
  }
  rtcFails = 0;
  uint32_t sleepS = r.sleepS;

  if (r.sessMs > 0) sleepS = runSession(r.sessMs, screen, prev, batMv, sleepS);
  free(screen);

#ifdef ENABLE_OTA
  // Atualização pelo Wi-Fi DESLIGADA por padrão: a conexão ainda não valida o certificado
  // do servidor, então alguém na mesma rede poderia mandar um firmware falso. Gravar pelo
  // USB (página do GitHub Pages) é o caminho seguro até isso ser resolvido.
  if (r.ota.length() && rtcOtaFails < 3 && WiFi.status() == WL_CONNECTED) {
    dbg("atualizando firmware: %s", r.ota.c_str());
    WiFiClientSecure otaClient;
    otaClient.setInsecure();
    httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
    httpUpdate.rebootOnUpdate(true);
    t_httpUpdate_return u = httpUpdate.update(otaClient, r.ota);
    if (u != HTTP_UPDATE_OK) {
      rtcOtaFails++;
      dbg("OTA falhou: %s", httpUpdate.getLastErrorString().c_str());
    }
  }
#endif
  return sleepS;
}

void setup() {
  Serial.begin(115200);
  dbg("painel firmware %s, acordou por %d", FW, (int)esp_sleep_get_wakeup_cause());
  gpio_deep_sleep_hold_dis();
  for (int i = 0; i < 3; i++) {
    rtc_gpio_deinit((gpio_num_t)PIN_BTN[i]);
    pinMode(PIN_BTN[i], INPUT_PULLUP);
  }

  loadConfig();
  int btn = wakeButton();
  bool holdForPortal = btn && buttonHeld(btn - 1, 5000);
  if (serverUrl.isEmpty() || holdForPortal) runConfigPortal();  // reinicia no fim

  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_UNDEFINED) {
    // Ligou agora (ou botão reset): esquece a tela anterior e pede uma completa
    rtcFrame[0] = 0;
    rtcPartials = 0;
    rtcFails = 0;
    rtcOtaFails = 0;
    rtcSinceFull = 0;
  }
  // KEY3 não precisa do servidor: total com a tela guardada e volta a dormir
  if (btn == 3 && key3FromSleep()) deepSleep(rtcLastSleep);
  deepSleep(cycle(btn));
}

void loop() {}
