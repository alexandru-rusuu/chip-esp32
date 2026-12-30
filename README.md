# Chip - asistent vocal pe ESP32-S3

Firmware pentru un asistent vocal cu față pe OLED. Placa trimite sunetul de la microfon la un server de pe PC, prin WiFi, și redă răspunsul primit. AI-ul rulează pe PC, nu pe ESP32.

> **Repo-ul conține doar firmware-ul.** Serverul Python nu este inclus. Ca să meargă cap-coadă, ai nevoie de un server care vorbește protocolul de mai jos. Mesajul „porneste server/server.py” din cod se referă la acel server.

## Ce face firmware-ul

- trimite microfonul în timp real (16 kHz, cadre de 20 ms) și redă răspunsul pe măsură ce vine (22,05 kHz)
- găsește singur serverul din rețea
- are față pe OLED: clipește, se uită în jur, mișcă gura după sunet și arată 11 stări
- oprește ceasul amplificatorului între replici, ca difuzorul să fie mut

## Componente

| Piesă | Rol |
|---|---|
| ESP32-S3 (testat pe Freenove ESP32-S3 WROOM CAM) | placa |
| INMP441 | microfon I2S |
| MAX98357A + difuzor | amplificator I2S |
| OLED SSD1306 128x64, I2C, adresa `0x3C` | fața |

## Conexiuni

| Modul | Pin modul | GPIO |
|---|---|---|
| INMP441 | SCK | 41 |
| INMP441 | WS | 42 |
| INMP441 | SD | 2 |
| INMP441 | L/R | GND |
| MAX98357A | BCLK | 14 |
| MAX98357A | LRC | 21 |
| MAX98357A | DIN | 1 |
| OLED | SDA | 39 |
| OLED | SCL | 40 |

Microfonul și ecranul se alimentează la 3,3 V. Toate modulele au GND comun cu placa.

## Instalare

1. În Arduino IDE instalează pachetul de plăci **esp32** de la Espressif (compilat cu 3.3.12).
2. Instalează bibliotecile **Adafruit SSD1306** și **Adafruit GFX**.
3. În `firmware/voice_client`, copiază `secrets.example.h` ca `secrets.h` și pune datele rețelei tale (doar WiFi de 2,4 GHz).
4. Deschide `firmware/voice_client/voice_client.ino` și alege:
   - Board: **ESP32S3 Dev Module**
   - USB CDC On Boot: **Enabled**
   - PSRAM: **Disabled**
5. Încarcă pe placă.

Din linia de comandă:

```
arduino-cli compile --fqbn esp32:esp32:esp32s3:CDCOnBoot=cdc firmware/voice_client
```

## Protocolul cu serverul

Serverul anunță `CHIP <port>` prin UDP broadcast pe portul **8766**, o dată pe secundă. Placa se conectează prin TCP la adresa de la care vine anunțul (portul obișnuit este 8765). Dacă nu vine niciun anunț, încearcă `SERVER_HOST` din `secrets.h`.

Fiecare cadru TCP are forma `[tip: 1 octet][lungime: 2 octeți, little-endian][date]`.

| Direcție | Tip | Conținut |
|---|---|---|
| ESP → PC | `A` | 20 ms de microfon: PCM 16 biți, mono, 16 kHz |
| ESP → PC | `P` | a terminat de redat răspunsul |
| ESP → PC | `L` | mesaj text pentru log |
| PC → ESP | `A` | sunet de redat: PCM 16 biți, mono, 22050 Hz; lungime 0 = sfârșitul răspunsului |
| PC → ESP | `X` | oprește redarea |
| PC → ESP | `E` | starea feței, 1 octet |

Stările feței: 0 normal, 1 ascultă, 2 gândește, 3 fericit, 4 trist, 5 surprins, 6 supărat, 7 îndrăgostit, 8 somnoros, 9 rece, 10 confuz.

Pe PC, serverul trebuie să facă trei lucruri: vorbire → text, răspuns de la un model de limbaj, text → vorbire. Versiunea locală originală folosea Canary 1B v2, Gemma 3 4B și Piper cu o voce românească.

## Probleme întâlnite

- **Cu PSRAM activat**, trimiterea pe WiFi se bloca până la 3 secunde pe placa testată. Lasă-l dezactivat.
- **Camera pornită pe aceeași placă** făcea zgomot puternic în difuzor și strica sunetul de la microfon. Dacă vrei cameră, pune-o pe alt ESP32.
