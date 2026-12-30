#pragma once
// Fata lui Chip pe un OLED SSD1306 128x64 (I2C): ochi care clipesc si se uita in jur,
// gura care se misca dupa sunetul redat si emotii trimise de PC.
// Ruleaza in task-ul ei (nucleul 0), ~30 de cadre pe secunda.

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#define OLED_SDA  39
#define OLED_SCL  40
#define OLED_ADDR 0x3C

// emotii (acelasi cod ca in bridge/server.py)
enum Mood : uint8_t {
  M_NORMAL, M_LISTEN, M_THINK, M_HAPPY, M_SAD, M_SURPRISED, M_ANGRY, M_LOVE, M_SLEEPY, M_COLD, M_CONFUSED, M_COUNT
};

static Adafruit_SSD1306 oled(128, 64, &Wire, -1);
static bool oledOk = false;
static volatile float faceLevel = 0;  // volumul sunetului redat acum, 0..1 (din playTask)
static QueueHandle_t moodQueue;        // emotii programate sa apara cand se aude propozitia lor

struct MoodEvent { uint8_t mood; uint32_t at; };

// apelat din playTask pentru fiecare bucata redata
static void faceAudio(const int16_t *s, size_t n) {
  uint32_t sum = 0;
  for (size_t i = 0; i < n; i++) sum += abs(s[i]);
  faceLevel = n ? min(1.0f, 3.0f * sum / n / 32768.0f) : 0;
}

// apelat din netTask: emotia apare peste delayMs (cand ajunge la difuzor audio-ul deja primit)
static void faceMood(uint8_t mood, uint32_t delayMs) {
  if (mood >= M_COUNT || !moodQueue) return;
  MoodEvent e{mood, millis() + delayMs};
  xQueueSend(moodQueue, &e, 0);
}

// ---------------------------------------------------------------- desen

static void drawHeart(int cx, int cy, float s) {
  int r = 7 * s;
  oled.fillCircle(cx - r, cy - r / 2, r, WHITE);
  oled.fillCircle(cx + r, cy - r / 2, r, WHITE);
  oled.fillTriangle(cx - 2 * r, cy - r / 4, cx + 2 * r, cy - r / 4, cx, cy + 2 * r, WHITE);
}

// un ochi: (cx, cy) centrul, left = ochiul din stanga ecranului
static void drawEye(int cx, int cy, int w, int h, uint8_t mood, bool left, float t) {
  if (mood == M_LOVE) {
    drawHeart(cx, cy, 1.0f + 0.12f * sinf(t * 8));
    return;
  }
  int x = cx - w / 2, y = cy - h / 2;
  oled.fillRoundRect(x, y, w, h, min(9, min(w, h) / 2), WHITE);
  switch (mood) {
    case M_HAPPY:  // ochi "zambitori": jumatatea de jos taiata de un arc
      oled.fillCircle(cx, y + h + h / 3, w / 2 + 6, BLACK);
      break;
    case M_SAD:  // pleoapa coboara spre exterior
      if (left) oled.fillTriangle(x - 1, y - 1, x + w + 1, y - 1, x - 1, y + h / 2, BLACK);
      else      oled.fillTriangle(x - 1, y - 1, x + w + 1, y - 1, x + w + 1, y + h / 2, BLACK);
      break;
    case M_ANGRY:  // pleoapa coboara spre interior
      if (left) oled.fillTriangle(x - 1, y - 1, x + w + 1, y - 1, x + w + 1, y + h / 2 + 2, BLACK);
      else      oled.fillTriangle(x - 1, y - 1, x + w + 1, y - 1, x - 1, y + h / 2 + 2, BLACK);
      break;
    case M_COLD:  // privire rece, pleoape drepte pe jumatate inchise
      oled.fillRect(x - 1, y - 1, w + 2, h * 45 / 100, BLACK);
      break;
  }
}

static void drawMouth(uint8_t mood, float level, float t) {
  const int cx = 64;
  if (level > 0.04f) {  // vorbeste: gura se deschide dupa volum
    int h = 3 + level * 14, w = 24 - level * 6;
    oled.fillRoundRect(cx - w / 2, 55 - h / 2, w, h, min(h / 2, 6), WHITE);
    return;
  }
  switch (mood) {
    case M_HAPPY:
    case M_LOVE:
      oled.drawCircleHelper(cx, 46, 12, 4 | 8, WHITE);
      oled.drawCircleHelper(cx, 47, 12, 4 | 8, WHITE);
      break;
    case M_SAD:
      oled.drawCircleHelper(cx, 62, 9, 1 | 2, WHITE);
      break;
    case M_SURPRISED:
      oled.drawCircle(cx, 55, 5, WHITE);
      break;
    case M_ANGRY:
    case M_COLD:
      oled.drawFastHLine(cx - 10, 56, 20, WHITE);
      break;
    case M_CONFUSED:
      for (int i = 0; i < 4; i++) oled.drawLine(cx - 10 + i * 5, 56 + (i % 2) * 2, cx - 5 + i * 5, 56 + ((i + 1) % 2) * 2, WHITE);
      break;
    case M_THINK:  // trei puncte care se aprind pe rand
      for (int i = 0; i < 3; i++)
        if ((int)(t * 3) % 4 > i) oled.fillCircle(cx - 8 + i * 8, 56, 2, WHITE);
      break;
    case M_SLEEPY:
      oled.drawFastHLine(cx - 5, 56, 10, WHITE);
      break;
    default:
      oled.drawCircleHelper(cx, 48, 8, 4 | 8, WHITE);
  }
}

static void faceTask(void *) {
  uint8_t mood = M_NORMAL;
  uint32_t moodSince = 0;
  float lookX = 0, lookY = 0, targetX = 0, targetY = 0, mouth = 0;
  uint32_t nextLook = 0, nextBlink = millis() + 2000, blinkStart = 0;
  MoodEvent pending{0, 0};
  bool hasPending = false;

  for (;;) {
    uint32_t now = millis();
    float t = now / 1000.0f;

    // emotii programate
    if (!hasPending && xQueueReceive(moodQueue, &pending, 0) == pdTRUE) hasPending = true;
    if (hasPending && (int32_t)(now - pending.at) >= 0) {
      // o emotie ramane macar 2 s, ca sa apuci sa o vezi, inainte sa revina la normal
      if (!(pending.mood == M_NORMAL && mood >= M_HAPPY && now - moodSince < 2000)) {
        mood = pending.mood;
        moodSince = now;
        hasPending = false;
      }
    }

    // privirea: se uita in jur cand sta degeaba, in sus cand se gandeste
    if (mood == M_THINK) {
      targetX = 8;
      targetY = -6;
    } else if (mood == M_LISTEN) {
      targetX = targetY = 0;
    } else if (now > nextLook) {
      targetX = random(-8, 9);
      targetY = random(-4, 5);
      nextLook = now + random(1200, 4000);
    }
    lookX += (targetX - lookX) * 0.25f;
    lookY += (targetY - lookY) * 0.25f;
    mouth += (faceLevel - mouth) * 0.5f;

    // clipit
    float open = 1;
    if (now > nextBlink) {
      blinkStart = now;
      nextBlink = now + random(2000, 5500);
    }
    uint32_t sinceBlink = now - blinkStart;
    if (sinceBlink < 160) open = fabsf(sinceBlink - 80) / 80.0f;

    int w = 30, h = 32;
    if (mood == M_SURPRISED) { w = 34; h = 38; }
    if (mood == M_LISTEN) { w = 32; h = 36 + 2 * sinf(t * 6); }
    if (mood == M_SLEEPY) h = 6;
    h = max(3, (int)(h * open));
    int ex = lookX, ey = lookY;

    oled.clearDisplay();
    drawEye(38 + ex, 25 + ey, w, h, mood, true, t);
    drawEye(90 + ex, 25 + ey, mood == M_CONFUSED ? w - 8 : w, mood == M_CONFUSED ? h * 2 / 3 : h, mood, false, t);
    drawMouth(mood, mouth, t);
    if (mood == M_SLEEPY) {
      oled.setTextColor(WHITE);
      oled.setTextSize(1);
      oled.setCursor(112, 6 + (int)(t * 4) % 6);
      oled.print("z");
    }
    if (mood == M_CONFUSED) {
      oled.setTextColor(WHITE);
      oled.setTextSize(2);
      oled.setCursor(114, 0);
      oled.print("?");
    }
    oled.display();
    vTaskDelay(pdMS_TO_TICKS(30));
  }
}

static bool faceBegin() {
  Wire.begin(OLED_SDA, OLED_SCL);
  Wire.setClock(800000);  // un cadru intreg (1 KB) in ~12 ms
  oledOk = oled.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  if (!oledOk) return false;
  moodQueue = xQueueCreate(8, sizeof(MoodEvent));
  xTaskCreatePinnedToCore(faceTask, "face", 4096, NULL, 2, NULL, 0);
  return true;
}
