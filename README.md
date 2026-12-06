# MOST – Mobilny Odporny System Telekomunikacyjny

Awaryjna sieć łączności, gdy nie działa sieć komórkowa. Ludzie w terenie łączą się telefonem z otwartym Wi-Fi beacona i wysyłają zgłoszenie przez formularz w przeglądarce. Beacon przesyła je przez LoRa (434,5 MHz) do centrali kryzysowej. Operator widzi zgłoszenia w panelu i odpisuje, a odpowiedź wraca tą samą drogą na telefon. Beacon może przywieźć i zostawić dron.

```
telefon ──Wi-Fi──> BEACON (ESP32 + SX1278) ~~LoRa~~> [inny BEACON] ~~LoRa~~> CENTRALA (ESP32 + SX1278) <──Wi-Fi── laptop operatora
          HTTPS                                    przekazywanie, gdy                          HTTP 192.168.5.1
                                                   centrala jest za daleko
```

## Zawartość repozytorium

| Folder | Co to jest |
|---|---|
| `drone-gps/` | **Wersja aktualna.** Opis w [drone-gps/README.md](drone-gps/README.md). |
| `drone-gps/esp32-portal/` | Beacon: Wi-Fi dla telefonów, formularz HTTPS, LoRa, przekazywanie przez innych beaconów, pozycja z GPS drona, log z testu w terenie. |
| `drone-gps/esp32-central/` | Centrala: odbiór zgłoszeń, panel operatora, odpowiedzi, okno „Rozstawienie dronem”. |
| `drone-gps/esp32-drone-gps/` | ESP32-S3 na dronie: czyta GPS drona i wysyła pozycję do beacona przez ESP-NOW. |
| `drone-gps/esp32-portal/PROTOCOL.md` | Protokół LoRa i API (zmiany tej wersji: w `drone-gps/README.md`). |
| `esp32-portal/`, `esp32-central/` | Starsza wersja bez drona i bez przekazywania. |
| `gen-lora-key.sh` | Tworzy wspólny klucz sieci `lora_key.h` i kopiuje go do wszystkich szkiców. |

## Sprzęt

- Beacon i centrala: ESP32 (płytka „ESP32 Dev Module”) + moduł LoRa SX1278, antena 433 MHz. Beacon na baterii.
- Podłączenie SX1278 (to samo w beaconie i centrali): NSS → GPIO 5, RST → GPIO 14, DIO0 → GPIO 26, SCK → GPIO 18, MISO → GPIO 19, MOSI → GPIO 23, zasilanie 3,3 V.
- Dron: ESP32-S3; TX modułu GPS → GPIO 5 (szczegóły w `drone-gps/README.md`).

Radio: 434,5 MHz, SF10, 125 kHz, CR 4/5, 20 dBm (licencja krótkofalarska; bez niej 10 mW), najwyżej 10% czasu nadawania. Każdy pakiet ma 4-bajtowy podpis HMAC-SHA256: pakiety spoza sieci są odrzucane.

## Budowanie i wgrywanie

Wymagane: `arduino-cli` z rdzeniem `esp32:esp32` 4.0.0 oraz biblioteki LoRa (Sandeep Mistry) 0.8.0 i ArduinoJson 7.

1. Klucz sieci (raz na sieć, potem przekaż plik zespołowi prywatnie): `./gen-lora-key.sh`
2. Certyfikat HTTPS beacona: `drone-gps/esp32-portal/get-cert.sh` (Let's Encrypt przez DuckDNS) albo, bez internetu, `gen-cert.sh` (certyfikat samopodpisany, telefon pokaże ostrzeżenie).
3. Program i pliki stron: polecenia w [drone-gps/README.md](drone-gps/README.md#wgrywanie).

Nie trafiają do gita i są przekazywane tylko prywatnie: `lora_key.h`, `data/tls/` (klucz prywatny certyfikatu), `duckdns.env` (token DuckDNS).
