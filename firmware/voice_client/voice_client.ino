// Terminal audio pentru asistentul vocal (ESP32-S3)
//   INMP441 (I2S_NUM_1) --20 ms PCM--> TCP --> server local pe laptop (STT -> LLM -> TTS)
//   MAX98357A (I2S_NUM_0) <--PCM 22.05 kHz in streaming-- TCP <-- server
//
// Serverul se gaseste singur: anunta "CHIP <port>" pe UDP broadcast (portul 8766) la fiecare secunda,
// iar placa se conecteaza la IP-ul de la care vine anuntul. SERVER_HOST din secrets.h e doar rezerva.
//
// Protocol: cadre [tip 1 octet][lungime 2 octeti LE][date]
//   ESP -> PC: 'A' = 20 ms microfon, 'P' = am terminat de redat, 'L' = mesaj text pentru log
//   PC -> ESP: 'A' = audio de redat (lungime 0 = sfarsitul raspunsului), 'X' = opreste redarea,
//              'E' = emotie pentru fata (1 octet, vezi face.h), afisata cand se aude audio-ul primit inaintea ei
//
// Placa: esp32:esp32:esp32s3 cu CDCOnBoot=cdc, FARA PSRAM (cu PSRAM activat, trimiterea pe WiFi
// scadea la cativa KB/s, masurat).

#include <WiFi.h>
#include <WiFiUdp.h>
#include "driver/i2s_std.h"
#include "freertos/stream_buffer.h"
#include "secrets.h"  // WIFI_SSID, WIFI_PASS, SERVER_HOST
#include "face.h"     // fata pe OLED (SDA 39, SCL 40)

#define SERVER_PORT 8765
#define DISCOVERY_PORT 8766
#define SAMPLE_RATE 16000         // microfon
#define SPK_RATE    22050         // difuzor: rata nativa a vocii Piper (16 kHz taia s/ș/ț peste 8 kHz)
#define FRAME       320          // 20 ms la 16 kHz
#define MIC_SHIFT   13           // 32 biti -> 16 biti cu amplificare x8
#define VOLUME      1.0f         // limitarea se face pe server
#define PLAY_BUF    (64 * 1024)  // ~1.5 s de audio in asteptare

// pinii din conexiuni.md
#define AMP_BCLK 14
#define AMP_LRC  21
#define AMP_DIN  1
#define MIC_SCK 41
#define MIC_WS  42
#define MIC_SD  2

static i2s_chan_handle_t spk, mic;
static WiFiClient client;
static WiFiUDP udp;
static IPAddress serverIp;      // ultimul server care s-a anuntat (sau SERVER_HOST)
static uint16_t serverPort = SERVER_PORT;
static StreamBufferHandle_t playBuf, micBuf;
static volatile bool endOfReply = false;  // am primit tot raspunsul, astept sa se termine redarea
static volatile bool sendIdle = false;    // trebuie trimis 'P' la PC
static volatile bool flushPlay = false;   // PC-ul a cerut oprirea redarii

// mesaj text catre server, apare in log-ul de pe PC
static void sendLog(const char *msg) {
  size_t n = strlen(msg);
  uint8_t h[3] = {'L', (uint8_t)(n & 0xFF), (uint8_t)(n >> 8)};
  client.write(h, 3);
  client.write((const uint8_t *)msg, n);
}

// citeste anunturile serverului ("CHIP 8765") si retine de unde au venit
static void discoverServer() {
  while (udp.parsePacket() > 0) {
    char b[16] = {0};
    udp.read(b, sizeof(b) - 1);
    if (strncmp(b, "CHIP", 4) != 0) continue;
    serverIp = udp.remoteIP();
    int p = atoi(b + 4);
    if (p > 0) serverPort = p;
  }
}

// ---------------------------------------------------------------- I2S

static void setupI2S() {
  i2s_chan_config_t sc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
  sc.auto_clear = true;
  sc.dma_desc_num = 4;
  sc.dma_frame_num = 256;  // buffer DMA mic = latenta mica la redare
  ESP_ERROR_CHECK(i2s_new_channel(&sc, &spk, NULL));
  i2s_std_config_t s = {
    .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SPK_RATE),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
    .gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED, .bclk = (gpio_num_t)AMP_BCLK, .ws = (gpio_num_t)AMP_LRC,
      .dout = (gpio_num_t)AMP_DIN, .din = I2S_GPIO_UNUSED, .invert_flags = {},
    },
  };
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(spk, &s));
  ESP_ERROR_CHECK(i2s_channel_enable(spk));

  i2s_chan_config_t mc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_1, I2S_ROLE_MASTER);
  ESP_ERROR_CHECK(i2s_new_channel(&mc, NULL, &mic));
  i2s_std_config_t m = {
    .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(SAMPLE_RATE),
    .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
    .gpio_cfg = {
      .mclk = I2S_GPIO_UNUSED, .bclk = (gpio_num_t)MIC_SCK, .ws = (gpio_num_t)MIC_WS,
      .dout = I2S_GPIO_UNUSED, .din = (gpio_num_t)MIC_SD, .invert_flags = {},
    },
  };
  ESP_ERROR_CHECK(i2s_channel_init_std_mode(mic, &m));
  ESP_ERROR_CHECK(i2s_channel_enable(mic));
}

// ---------------------------------------------------------------- task-uri

// microfon -> micBuf (nu atinge socket-ul; daca reteaua intarzie, cadrele vechi se pierd)
static void micTask(void *) {
  static int32_t raw[FRAME * 2];
  static int16_t pcm[FRAME];
  float prevX = 0, prevY = 0;
  for (;;) {
    size_t got;
    i2s_channel_read(mic, raw, sizeof(raw), &got, portMAX_DELAY);
    for (int i = 0; i < FRAME; i++) {
      float x = (float)(raw[i * 2] >> MIC_SHIFT);  // INMP441 cu L/R la GND = canalul stang
      float y = x - prevX + 0.995f * prevY;       // scoate componenta continua
      prevX = x;
      prevY = y;
      pcm[i] = y > 32767 ? 32767 : y < -32768 ? -32768 : (int16_t)y;
    }
    xStreamBufferSend(micBuf, pcm, sizeof(pcm), 0);
  }
}

// singurul task care foloseste socket-ul: conectare, trimitere microfon, primire audio.
// Citeste de pe socket doar cat loc are in playBuf, deci TCP face controlul fluxului.
static void netTask(void *) {
  static uint8_t pkt[3 + FRAME * 2] = {'A', (FRAME * 2) & 0xFF, (FRAME * 2) >> 8};
  static uint8_t buf[1024];
  uint8_t hdr[3];
  size_t hdrGot = 0, remaining = 0;

  for (;;) {
    if (!client.connected()) {
      discoverServer();
      Serial.printf("Ma conectez la server %s:%u... ", serverIp.toString().c_str(), serverPort);
      if (client.connect(serverIp, serverPort, 2000)) {
        client.setNoDelay(true);
        hdrGot = remaining = 0;
        endOfReply = false;
        xStreamBufferReset(micBuf);
        Serial.println("conectat. Vorbeste!");
        static const char *reasons[] = {"necunoscut", "alimentare", "pin extern", "software", "crash (panic)",
                                        "watchdog intrerupere", "watchdog task", "watchdog", "deep sleep",
                                        "cadere de tensiune (brownout)", "SDIO", "USB", "JTAG"};
        int r = esp_reset_reason();
        char msg[80];
        snprintf(msg, sizeof(msg), "pornit dupa: %s | memorie libera %u KB | ecran: %s",
                 r < 13 ? reasons[r] : "?", (unsigned)(ESP.getFreeHeap() / 1024),
                 oledOk ? "OK" : "negasit (verifica SDA 39, SCL 40, 3.3V)");
        sendLog(msg);
      } else {
        Serial.println("nu raspunde (porneste server/server.py pe laptop)");
        vTaskDelay(pdMS_TO_TICKS(1000));
      }
      continue;
    }
    bool busy = false;

    // trimite microfonul
    while (xStreamBufferBytesAvailable(micBuf) >= FRAME * 2) {
      xStreamBufferReceive(micBuf, pkt + 3, FRAME * 2, 0);
      if (client.write(pkt, sizeof(pkt)) != sizeof(pkt)) break;
      busy = true;
    }
    if (sendIdle) {
      sendIdle = false;
      const uint8_t p[3] = {'P', 0, 0};
      client.write(p, 3);
    }

    // primeste cadre de la PC, fara sa blocheze
    int avail = client.available();
    while (avail > 0) {
      if (hdrGot < 3) {
        int r = client.read(hdr + hdrGot, 3 - hdrGot);
        if (r <= 0) break;
        hdrGot += r;
        avail -= r;
        busy = true;
        if (hdrGot < 3) continue;
        remaining = hdr[1] | (hdr[2] << 8);
        if (hdr[0] == 'X') flushPlay = true;
        if (hdr[0] == 'A' && remaining == 0) endOfReply = true;
        if (remaining == 0) hdrGot = 0;
        continue;
      }
      size_t space = hdr[0] == 'A' ? xStreamBufferSpacesAvailable(playBuf) : sizeof(buf);
      size_t n = min(min(remaining, sizeof(buf)), min(space, (size_t)avail));
      if (n == 0) break;  // buffer de redare plin: datele raman in TCP
      int r = client.read(buf, n);
      if (r <= 0) break;
      if (hdr[0] == 'A') {
        endOfReply = false;
        xStreamBufferSend(playBuf, buf, r, 0);
      }
      if (hdr[0] == 'E') faceMood(buf[0], xStreamBufferBytesAvailable(playBuf) / (SPK_RATE * 2 / 1000));  // octeti -> ms
      remaining -= r;
      avail -= r;
      busy = true;
      if (remaining == 0) hdrGot = 0;
    }

    if (!busy) vTaskDelay(1);
  }
}

// buffer de redare -> amplificator.
// Cand nu e nimic de redat, opresc ceasul I2S: MAX98357A intra singur in shutdown fara ceas,
// deci difuzorul e complet mut intre replici.
static void playTask(void *) {
  static uint8_t bytes[514];
  static int16_t stereo[512];
  size_t carry = 0;  // un octet ramas din esantionul precedent
  bool running = true;
  uint32_t lastAudio = millis();
  for (;;) {
    if (flushPlay) {
      while (xStreamBufferReceive(playBuf, bytes, 512, 0) > 0) {}
      carry = 0;
      flushPlay = false;
    }
    size_t n = xStreamBufferReceive(playBuf, bytes + carry, 512, pdMS_TO_TICKS(20));
    if (n && !running) {
      i2s_channel_enable(spk);
      running = true;
    }
    if (n) lastAudio = millis();
    if (!n && running && !endOfReply && millis() - lastAudio > 300) {
      i2s_channel_disable(spk);
      running = false;
    }
    size_t total = carry + n;
    size_t samples = total / 2;
    if (!samples) faceAudio(NULL, 0);
    if (samples && running) {
      const int16_t *mono = (const int16_t *)bytes;
      faceAudio(mono, samples);
      for (size_t i = 0; i < samples; i++) stereo[i * 2] = stereo[i * 2 + 1] = mono[i] * VOLUME;
      size_t w;
      i2s_channel_write(spk, stereo, samples * 4, &w, portMAX_DELAY);
    }
    carry = total & 1;
    if (carry) bytes[0] = bytes[total - 1];
    if (!n && endOfReply && xStreamBufferIsEmpty(playBuf)) {
      vTaskDelay(pdMS_TO_TICKS(80));  // lasa DMA-ul sa termine ultimele esantioane
      endOfReply = false;
      sendIdle = true;
    }
  }
}

// ---------------------------------------------------------------- main

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== Asistent vocal ESP32-S3 ===");
  faceBegin();
  setupI2S();
  playBuf = xStreamBufferCreate(PLAY_BUF, 1);
  micBuf = xStreamBufferCreate(FRAME * 2 * 16, FRAME * 2);  // 320 ms de microfon

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);  // fara economie de energie: altfel latenta WiFi sare la 100+ ms
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("Ma conectez la WiFi '%s'", WIFI_SSID);
  while (WiFi.status() != WL_CONNECTED) { delay(250); Serial.print("."); }
  Serial.printf(" OK, IP %s\n", WiFi.localIP().toString().c_str());
  serverIp.fromString(SERVER_HOST);
  udp.begin(DISCOVERY_PORT);

  xTaskCreatePinnedToCore(playTask, "play", 4096, NULL, 6, NULL, 1);
  xTaskCreatePinnedToCore(micTask, "mic", 4096, NULL, 5, NULL, 1);
  xTaskCreatePinnedToCore(netTask, "net", 6144, NULL, 4, NULL, 1);
}

void loop() {
  delay(1000);
}
