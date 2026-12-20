# mShaNET

**Off-grid / wilderness realtime chat na ESP8266.** ESP otvori WiFi mrežu, mobitel se spoji i preko WebSocket-a komunicira uživo — bez interneta, bez clouda, bez instalirane aplikacije.

[![PlatformIO](https://img.shields.io/badge/PlatformIO-ESP8266-orange?logo=platformio&logoColor=white)](https://platformio.org/)
[![ESP8266](https://img.shields.io/badge/MCU-ESP8266-4da3ff)](#hardver)
[![WebSocket](https://img.shields.io/badge/WebSocket-RFC6455-45d39a)](#websocket-protokol-json)
[![Release](https://img.shields.io/github/v/release/xnet-ba/mShaNET?color=45d39a)](https://github.com/xnet-ba/mShaNET/releases)
[![License](https://img.shields.io/github/license/xnet-ba/mShaNET?color=8fa3b8)](LICENSE)
[![Stars](https://img.shields.io/github/stars/xnet-ba/mShaNET?style=flat&color=f5b041)](https://github.com/xnet-ba/mShaNET/stargazers)
[![Last commit](https://img.shields.io/github/last-commit/xnet-ba/mShaNET?color=4da3ff)](https://github.com/xnet-ba/mShaNET/commits/main)

<p align="center"><img src="docs/screenshot.png" width="330" alt="mShaNET chat sa SOS bannerom"></p>

```
Mobitel ──WiFi (mShaNET)──▶ ESP8266 AP (192.168.4.1) ──▶ WebSocket :81 ──▶ svi klijenti
                                    │
                                    └── HTTP :80 (web UI, /api/status, OTA /update)
```

---

## Sadržaj

- [Zašto mShaNET](#zašto-mshanet)
- [Funkcije](#funkcije)
- [Hardver](#hardver)
- [Brzi početak](#brzi-početak)
- [Build i flash](#build-i-flash-platformio)
- [OTA update](#ota-update-preko-wifi-a)
- [Konfiguracija](#konfiguracija)
- [WebSocket protokol](#websocket-protokol-json)
- [Struktura projekta](#struktura-projekta)
- [Memorija i ograničenja](#memorija-i-ograničenja)
- [Rješavanje problema](#rješavanje-problema)
- [Plan razvoja](#plan-razvoja)
- [Licenca](#licenca)

---

## Zašto mShaNET

Kad nema signala (planina, šuma, podrum, festival, teren), obični chat i SOS ne rade. mShaNET pravi malu lokalnu mrežu na bateriju i daje timu:

- **jasan SOS kanal** koji se ne može ignorisati (sirena + crveni banner dok neko ne preuzme),
- **prozivku** kad se grupa razdvoji,
- **status "ko je gdje"**,
- **tačke i orijentaciju** (kamp, izvor, auto) sa distancom i azimutom,
- **istoriju poruka na uređaju** koja preživi restart.

Sve stane u jedan ESP8266 i otvara se u browseru telefona.

## Funkcije

### Komunikacija
- **Realtime chat** preko WebSocket-a (bez pollinga), sobe: `Opšti` · `Teren` · `Hitno` · `Privatno`
- **DM (privatne poruke)** do korisnika iz liste online korisnika
- **Odgovor / citat** na bilo koju poruku
- **Brze fraze** (Krećem, Stigao, Čekaj, Sve OK, Trebam pomoć, Vraćam se) i **@all**
- **@mention** highlight + poseban ton

### Sigurnost tima
- **SOS 2.0** — tipovi 🆘 Pomoć · 🩹 Ozlijeđen · 🔥 Vatra · 🧭 Izgubljen, sirena i vibracija na svim uređajima, banner u svim sobama, *Preuzimam* / *Zatvori SOS*
- **Prozivka (roll call)** — "Jesi li OK?" sa countdownom i rezultatom (OK / Pomoć / Bez odgovora)
- **Status tabla** — U kampu, U šetnji, Na izvoru, Spavam, Vraćam se…

### Navigacija
- **Waypointi** sa nazivom (Kamp, Izvor, Auto…) i koordinatama
- **Distanca, azimut i kompas smjer** do svakog waypointa
- **Cilj (navigacija)** — stalna traka sa strelicom i distancom do odabrane tačke
- Unos koordinata: ručno, **paste** (`geo:`, DMS `44°48'44.4"N`, decimalno `44.81234, 17.12345`) ili **GPS dugme** (ako browser dozvoli)

### Uređaj
- **Istorija na flešu** (LittleFS) do 400 poruka, preživi restart, "učitaj starije", **izvoz u `.txt`**
- **Admin PIN** u web UI: obriši chat, panic wipe, restart, promjena PIN-a i **promjena WiFi (AP) šifre**
- **OTA update preko WiFi-a** (upload `.bin` sa telefona)
- **Noćni (crveni) režim**, pretraga poruka, kopiranje lokacije
- **LED signalizacija** (poruka / prozivka / SOS) i **battery monitor** (opciono, `A0`)
- PWA: manifest + ikona, može se dodati na home screen

## Hardver

| Dio | Minimum | Napomena |
|---|---|---|
| ESP8266 ploča | NodeMCU / LoLin / Wemos D1 mini | 4 MB fleša, CH340 ili CP2102 USB-serial |
| USB kabl | data kabl | mnogi kablovi su samo za punjenje |
| Napajanje | USB / power bank | za teren 18650 + TP4056 |
| Baterija (opciono) | razdjelnik napona na `A0` | uključi `BATTERY_ENABLED` u `main.cpp` |

## Brzi početak

1. Flešuj firmware (vidi ispod) ili koristi gotov `.bin` iz [Releases](https://github.com/xnet-ba/mShaNET/releases).
2. Spoji telefon na WiFi **`mShaNET`**, šifra **`mShaN3T2026`**.
3. Otvori **http://192.168.4.1**.
4. Upiši nadimak → uđi. Za drugi uređaj ponovi isto.
5. Prvi PIN za Admin je `1234` → promijeni ga u ⋯ Više → Admin.

> Android/iOS može javiti "nema interneta" — to je normalno za lokalni AP, izaberi *Stay connected / Zadrži vezu*.

## Build i flash (PlatformIO)

```bash
pip install platformio        # ako nije instaliran
pio run                       # build
pio run -t upload             # upload (podesi upload_port u platformio.ini)
pio run -t monitor            # serijski monitor (115200)
```

Zavisnosti (PlatformIO ih sam preuzme): [`links2004/WebSockets`](https://github.com/Links2004/arduinoWebSockets), [`bblanchon/ArduinoJson`](https://github.com/bblanchon/ArduinoJson). Filesystem: **LittleFS**.

## OTA update preko WiFi-a

1. Build: `pio run` → `mShaChat/.pio/build/esp8266/firmware.bin`
2. Telefon/laptop spoji na `mShaNET`, otvori `http://192.168.4.1`
3. ⋯ Više → Admin PIN → *Otključaj*
4. Izaberi `firmware.bin` → **Upload firmware (.bin)**
5. Uređaj se restartuje, stranica se osvježi

> Ne prekidaj napajanje tokom uploada. Aktivne chat sesije se prekidaju tokom OTA; klijenti se sami reconnectuju.

## Konfiguracija

U `src/main.cpp`:

| Postavka | Default | Opis |
|---|---|---|
| `AP_SSID` / `AP_PASS` | `mShaNET` / `mShaN3T2026` | WiFi mreža (`""` = otvoren AP); šifra se mijenja i u Admin panelu |
| `AP_CHANNEL` | `1` | kanal AP-a |
| `AP_MAX_CLIENTS` | `6` | max spojenih uređaja |
| `HTTP_PORT` / `WS_PORT` | `80` / `81` | HTTP UI / WebSocket |
| `MAX_MSGS` | `40` | poruka u RAM-u |
| `MAX_STORE` | `400` | poruka na flešu (`/chat.dat`) |
| `DEFAULT_ADMIN_PIN` | `1234` | samo prvi put; čuva se u `/config.dat` |
| `BATTERY_ENABLED` | `false` | uključi uz razdjelnik na `A0` |

Podaci na LittleFS: `/chat.dat` (poruke), `/status.dat`, `/wp.dat`, `/config.dat` (PIN + AP šifra).

> Admin može promijeniti AP šifru iz web UI-a (⋯ Više → Admin → *Promijeni AP*). Sve uređaje to odspaja; spoji ih ponovo sa novom šifrom. Ako se šifra zaboravi, obriši `/config.dat` na LittleFS-u (npr. `pio run -t erase` pa ponovni upload) — sam reflash aplikacije ne resetuje sačuvanu šifru.

## WebSocket protokol (JSON)

`ws://192.168.4.1:81/`

**Klijent → server**

| Tip | Polja | Opis |
|---|---|---|
| `hello` | `nick`, `room`, `now` | prijava; `now` (ms epoch) sinhronizuje sat |
| `room` | `room` | promjena sobe |
| `msg` | `text`, `sos`, `sosType`, `to`, `replyTo` | poruka / SOS / DM / citat |
| `ping` | `t`, `now` | keep-alive + sinhronizacija sata |
| `status` | `text` | status na tabli (`""` briše) |
| `wp_add` / `wp_del` | `name`, `lat`, `lon` / `id` | waypointi |
| `older` | `beforeId` | učitaj starije poruke |
| `sos_ack` / `sos_clear` | `id` | preuzimanje / zatvaranje SOS-a |
| `roll_start` / `roll_answer` / `roll_end` | `minutes` / `ok` | prozivka |
| `admin_auth` / `admin_cmd` | `pin` / `cmd` (`clear`, `panic`, `restart`, `setpin`) | admin |

**Server → klijent:** `welcome`, `msg`, `presence`, `board`, `waypoints`, `sos`, `roll`, `hello`, `room`, `pong`, `admin`, `cleared`, `older_done`, `error`

**HTTP:** `GET /` (UI), `GET /manifest.webmanifest`, `GET /icon.svg`, `GET /api/status`, `POST /update?pin=…` (OTA multipart)

## Struktura projekta

```
mShaChat/
├── platformio.ini        # esp8266 / nodemcuv2, lib_deps
├── src/main.cpp          # firmware + ugrađeni web UI (PWA)
├── docs/screenshot.png   # prikaz UI-a
└── README.md
```

## Memorija i ograničenja

Izmjereno na LoLin NodeMCU (ESP8266EX, 4 MB flash, ~82 KB RAM):

| Resurs | Zauzeće |
|---|---|
| RAM | ~47 KB / 82 KB (57%) |
| Heap na bootu | ~31 KB |
| App flash | ~457 KB / 1.044 KB (43%) |
| LittleFS | 1 MB (poruke, statusi, tačke, PIN) |

- Svaki WebSocket klijent troši ~2–3 KB heapa; 6 klijenata je praktičan maksimum.
- U RAM-u je zadnjih 40 poruka, na flešu do 400.
- Domet: ~20–50 m na otvorenom (više uz dobru antenu i bez zidova).
- **Browser ograničenja:** GPS preko `http://` je blokiran (osim ako se origin doda u secure context), a zvuk alarma radi samo dok je stranica otvorena. Savjet: dodaj na home screen i ostavi otvoreno.
- **DM nije enkripcija** — vidljivost je po nadimku; nije za nepovjerljve mreže.

## Rješavanje problema

| Problem | Rješenje |
|---|---|
| Telefon ne vidi `mShaNET` | provjeri da ESP svijetli i da je firmware flešovan; obriši stari WiFi profil za mrežu istog imena |
| `A device attached to the system is not functioning` (Windows upload) | zamijeni CH340 drajver (WCH), drugi USB kabl/port, pa restart |
| Stranica se ne otvara | provjeri da si spojen na `mShaNET` i idi na `http://192.168.4.1` (ne https) |
| Nema zvuka alarma | dodirni ekran jednom (browser traži interakciju), provjeri 🔊 ikonicu |
| Stara stranica u browseru | pull-to-refresh ili zatvori tab i otvori ponovo |

## Plan razvoja

- [x] v1–v2: chat, presence, SOS, istorija
- [x] v3: SOS 2.0, prozivka, status tabla, waypointi, brze fraze
- [x] v4: DM, reply, OTA, admin PIN, pretraga, noćni režim, navigacija
- [ ] v5: ESP-NOW repeater / multi-node domet
- [ ] v5: safe-return alarm, reakcije na SOS, bolji battery UI

## Licenca

MIT © 2026 Kolektiv — vidi [LICENSE](LICENSE).
