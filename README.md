# MOST – Mobilny Odporny System Telekomunikacyjny

Awaryjna sieć łączności, gdy nie działa sieć komórkowa. Ludzie w terenie łączą się telefonem z otwartym Wi-Fi beacona i wysyłają zgłoszenie przez formularz w przeglądarce. Beacon przesyła je przez LoRa (434,5 MHz) do centrali kryzysowej. Operator widzi zgłoszenia w panelu i odpisuje, a odpowiedź wraca tą samą drogą na telefon. Beacon może zanieść w teren dron: panel centrali mówi operatorowi, kiedy go rozstawić.

```
telefon ──Wi-Fi──> BEACON (ESP32 + SX1278) ~~LoRa~~> [inny BEACON] ~~LoRa~~> CENTRALA (ESP32 + SX1278) <──Wi-Fi── laptop operatora
          HTTPS                                    przekazywanie, gdy                          HTTP 192.168.5.1
                                                   centrala jest za daleko
```

## Zawartość repozytorium

| Folder / plik | Co to jest |
|---|---|
| `esp32-portal/` | Beacon: Wi-Fi dla telefonów, formularz HTTPS, LoRa, przekazywanie przez innych beaconów, tryb lotu, log z testu w terenie. |
| `esp32-portal/PROTOCOL.md` | Dokumentacja techniczna: pakiety LoRa, API beacona i centrali, niezawodność, bezpieczeństwo radia, rozstawianie, przekazywanie, logi. |
| `esp32-central/` | Centrala: odbiór zgłoszeń, panel operatora, odpowiedzi, alarm „Rozstaw węzeł”, log radiowy. |
| `zrzut_serwo_mavlink/` | ESP32-S3 na dronie: czyta kanał zrzutu (CH8) z kontrolera lotu ArduPilot przez MAVLink i otwiera serwo, które zwalnia beacon. Opis podłączeń i parametrów w nagłówku pliku. |
| `gen-lora-key.sh` | Tworzy wspólny klucz sieci `lora_key.h` i kopiuje go do obu szkiców. |

## Jak to działa

- **Zgłoszenie:** telefon łączy się z siecią „SIEĆ AWARYJNA - <numer beacona>”, system otwiera stronę logowania, a ona prowadzi do formularza HTTPS (tylko tam przeglądarka daje pozycję GPS telefonu). Beacon wysyła zgłoszenie przez LoRa i ponawia, aż centrala potwierdzi.
- **Odpowiedź:** operator odpisuje w panelu, centrala ponawia odpowiedź, aż beacon ją potwierdzi, a beacon pokazuje ją na telefonie. Panel widzi, czy odpowiedź dotarła i czy została odczytana.
- **Przekazywanie:** beacon, który nie słyszy centrali, sam wysyła przez innego beacona (do 3 przeskoków). Każdy beacon dalej ma własne Wi-Fi i formularz.
- **Czysta karta:** 5 szybkich kliknięć w „SOS” w panelu centrali czyści historię w centrali, w beaconach i na telefonach (np. przed prezentacją).
- **Rozstawianie dronem:** po włączeniu beacon przez 20 minut jest w trybie lotu i wysyła sygnał życia co 10 s. Dron niesie go od centrali. Gdy sygnał w powietrzu spadnie do -90 dBm (gorszy kierunek, mediana 3 pomiarów), panel pokazuje czerwony pasek „ROZSTAW WĘZEŁ” z dźwiękiem. Próg ma zapas na spadek sygnału o 20–30 dB po położeniu beacona na ziemi. Pilot zwalnia beacon przyciskiem na aparaturze (kanał 8), a ESP32-S3 na dronie otwiera serwo. Szczegóły w `PROTOCOL.md`.

## Sprzęt

- Beacon i centrala: ESP32 (płytka „ESP32 Dev Module”) + moduł LoRa SX1278, antena 433 MHz. Beacon na baterii.
- Podłączenie SX1278 (to samo w beaconie i centrali): NSS → GPIO 5, RST → GPIO 14, DIO0 → GPIO 26, SCK → GPIO 18, MISO → GPIO 19, MOSI → GPIO 23, zasilanie 3,3 V.
- Dron: kontroler lotu MicoAir405 Mini (ArduPilot), ESP32-S3-DevKit (N8R8) na UART4 (według kodu: Tx4 kontrolera → GPIO 17, Rx4 ← GPIO 18, wspólna masa), serwo zrzutu na GPIO 4. Biblioteki: MAVLink (Oleg Kalachev), ESP32Servo; płytka „ESP32S3 Dev Module”.

Radio: 434,5 MHz, SF10, 125 kHz, CR 4/5, 20 dBm (licencja krótkofalarska; bez niej 10 mW), najwyżej 10% czasu nadawania. Każdy pakiet ma 4-bajtowy podpis HMAC-SHA256: pakiety spoza sieci są odrzucane.

## Budowanie i wgrywanie

Wymagane: `arduino-cli` z rdzeniem `esp32:esp32` 4.0.0 oraz biblioteki LoRa (Sandeep Mistry) 0.8.0 i ArduinoJson 7.

1. Klucz sieci (raz na sieć, potem przekaż plik zespołowi prywatnie): `./gen-lora-key.sh`
2. Certyfikat HTTPS beacona: `esp32-portal/get-cert.sh` (Let's Encrypt przez DuckDNS) albo, bez internetu, `esp32-portal/gen-cert.sh` (certyfikat samopodpisany, telefon pokaże ostrzeżenie).
3. Program i pliki stron (port sprawdź przez `ls /dev/ttyUSB*`):

```bash
arduino-cli compile --fqbn esp32:esp32:esp32 esp32-portal && arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32 esp32-portal
(cd esp32-portal && ./get-log.py /dev/ttyUSB0 && ./upload-fs.sh /dev/ttyUSB0)   # formularz; upload-fs.sh kasuje log, więc najpierw go pobierz
arduino-cli compile --fqbn esp32:esp32:esp32 esp32-central && arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32 esp32-central
(cd esp32-central && ./upload-fs.sh /dev/ttyUSB0)   # panel; zachowuje zgłoszenia i log radiowy
```

Nie trafiają do gita i są przekazywane tylko prywatnie: `lora_key.h`, `esp32-portal/data/tls/` (klucz prywatny certyfikatu), `esp32-portal/duckdns.env` (token DuckDNS).
