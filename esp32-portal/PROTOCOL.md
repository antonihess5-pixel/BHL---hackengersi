# Łączność awaryjna: protokół i centrum

## Architektura

```
 telefon ──Wi-Fi "SIEĆ AWARYJNA - 12313"──> WĘZEŁ (ESP32 + SX1278, bateria)  ~~LoRa 433 MHz~~>  CENTRALA (ESP32 + SX1278)  <──Wi-Fi "BHL-Centrum"── laptop operatora
          HTTPS 192.168.4.1   esp32-portal/                                       esp32-central/               HTTP 192.168.5.1
```

- **Węzeł** (`esp32-portal/`) wystawia otwartą sieć Wi-Fi z captive portalem. Formularz działa po HTTPS, bo tylko wtedy przeglądarka udostępnia GPS. Firmware pakuje zgłoszenie w pakiet LoRa i ponawia wysyłkę, dopóki centrala go nie potwierdzi.
- **Centrala** (`esp32-central/`) to drugi ESP32 z SX1278. Odbiera wszystkie zgłoszenia, od razu je potwierdza i udostępnia panel operatora we własnej sieci Wi-Fi chronionej hasłem. Zapisuje zgłoszenia w `/log.txt`, więc przetrwają restart. Każdy pakiet wypisuje też na porcie szeregowym.

## Numer beacona

Każdy węzeł sam ustala 5-cyfrowy numer beacona (10000–99999) z adresu MAC swojego ESP32. Numer się nie zmienia po restarcie ani po ponownym wgraniu. Ten sam numer:
- jest w nazwie sieci Wi-Fi: `SIEĆ AWARYJNA - 12313`,
- identyfikuje węzeł w pakietach LoRa i w panelu centrali.

Dwie płytki mogą trafić na ten sam numer, ale przy 20 węzłach szansa wynosi ok. 0,2%. Gdy tak się stanie, wpisz inny numer do `data/beacon.txt` jednej z płytek i wgraj `upload-fs.sh`.

## Wgrywanie

Węzeł:

```bash
cd esp32-portal
arduino-cli compile --fqbn esp32:esp32:esp32 . && arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32 .
./get-cert.sh                    # certyfikat zaufany, patrz niżej (bez niego: samopodpisany)
./upload-fs.sh /dev/ttyUSB0
```

Centrala (najpierw zmień `AP_PASS` w `esp32-central.ino`):

```bash
cd esp32-central
arduino-cli compile --fqbn esp32:esp32:esp32 . && arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32 .
./upload-fs.sh /dev/ttyUSB0      # UWAGA: kasuje zapisane zgłoszenia (/log.txt)
```

Biblioteki: `LoRa` (Sandeep Mistry) i `ArduinoJson` 7. Płytka: `ESP32 Dev Module`. Okablowanie SX1278 w obu urządzeniach jest takie samo: SCK 18, MISO 19, MOSI 23, NSS 5, RST 14, DIO0 26, zasilanie 3V3.

## HTTPS i GPS

- Przeglądarki dają dostęp do `navigator.geolocation` tylko stronom HTTPS. Port 80 obsługuje wyłącznie captive portal i przekierowania do formularza HTTPS.
- **Certyfikat zaufany (docelowo):** `get-cert.sh` pobiera certyfikat Let's Encrypt dla darmowej subdomeny DuckDNS, np. `bhl-sos.duckdns.org`. Telefon otwiera wtedy formularz bez żadnego ostrzeżenia.
  1. Zainstaluj certbot: `sudo apt install certbot`.
  2. Na https://www.duckdns.org utwórz subdomenę i skopiuj token.
  3. Utwórz plik `duckdns.env` z liniami `DUCKDNS_DOMAIN=bhl-sos` i `DUCKDNS_TOKEN=...`. Plik nie trafia do gita, a token trzymaj w tajemnicy.
  4. Uruchom `./get-cert.sh`, a potem `./upload-fs.sh /dev/ttyUSB0`.
  - Skrypt ustawia rekord A domeny na `192.168.4.1`, więc nazwa trafia do węzła także przez publiczny DNS. Serwer DNS węzła i tak kieruje każdą nazwę na siebie.
  - Własność domeny potwierdza rekordem TXT (DNS-01), więc węzeł nie musi być dostępny z internetu.
  - Zapisuje `data/tls/cert.pem` (pełny łańcuch), `key.pem` i `host.txt`. Firmware czyta `host.txt` i przekierowuje na `https://<domena>/`.
  - **Certyfikat jest ważny 90 dni.** Przed wygaśnięciem uruchom ponownie oba skrypty.
  - Klucz prywatny leży na każdym węźle, więc kto zdobędzie płytkę, może podszyć się pod tę subdomenę. Używaj jej tylko do tego projektu.
- **Certyfikat samopodpisany (awaryjnie):** `gen-cert.sh` tworzy certyfikat dla `192.168.4.1`. `upload-fs.sh` uruchamia go sam, gdy w `data/tls/` nie ma żadnego certyfikatu. Telefon pokaże wtedy ostrzeżenie: trzeba wybrać „Zaawansowane”, a potem „Przejdź”.
- Firmware nigdy nie serwuje plików z `/tls`.
- Przebieg na telefonie:
  1. Telefon łączy się z siecią.
  2. System pokazuje okno logowania do sieci z `portal.html`.
  3. Przycisk prowadzi przez `/go`, który od tej chwili odpowiada systemowi „jest internet”, żeby okno nie wracało.
  4. Przeglądarka otwiera formularz HTTPS.
  5. Użytkownik zezwala na lokalizację.
- GPS jest obowiązkowy: bez pozycji formularz nie pozwala wysłać zgłoszenia, a firmware odrzuca je bez `lat`/`lon`.

## API węzła (HTTPS)

`POST /api/send`

```json
{"from":"A3F1","id":4,"code":"MED","people":3,"injured":1,"lat":52.22977,"lon":21.01178,"acc":14,
 "loc":"blok B, 2 piętro","name":"Anna","text":"starsza osoba, cukrzyca"}
```

Odpowiedź: `{"ok":true,"status":"queued"}`. Ponowne wysłanie tego samego `from` + `id` nie tworzy duplikatu. Jeśli zgłoszenie miało status `failed`, wysyłka rusza od nowa.

`GET /api/status?from=A3F1`

```json
{"node":{"id":"12313","lora":true,"clients":2},
 "messages":[{"id":4,"status":"ack"}],
 "replies":[{"ref":4,"seq":1,"text":"Zespół w drodze"}]}
```

Statusy: `queued` (w kolejce), `sent` (nadane radiem), `ack` (centrala potwierdziła), `failed` (brak potwierdzenia po 4 próbach).

## API centrali (HTTP, tylko sieć operatora)

- `GET /api/state?since=SEQ` zwraca zgłoszenia zmienione od `SEQ` i listę węzłów.
- `POST /api/reply {key, text}` wysyła odpowiedź. Klucz zgłoszenia to `węzeł:telefon:id`.
- `POST /api/status {key, state}` zmienia status zgłoszenia: `new`, `accepted`, `progress` albo `closed`.
- `POST /api/time {ms}` ustawia zegar centrali z przeglądarki operatora. ESP32 nie ma zegara RTC.

## Pakiety LoRa

Tekst UTF-8, pola rozdzielone `|`. Firmware zamienia `|` i znaki nowej linii w treści na spacje. Pakiet ma najwyżej 255 bajtów. Limity pól: `loc` 60 B, `name` 30 B, `text` 100 B, odpowiedź 160 B.

| Typ | Kierunek | Format |
|---|---|---|
| `M` zgłoszenie | węzeł → centrala | `M\|12313\|A3F1\|4\|MED\|3\|1\|52.22977\|21.01178\|14\|blok B\|Anna\|cukrzyca` |
| `A` potwierdzenie | centrala → węzeł | `A\|12313\|A3F1\|4` |
| `R` odpowiedź | centrala → węzeł | `R\|12313\|A3F1\|4\|Zespół w drodze` |
| `K` odebrano odpowiedź | węzeł → centrala | `K\|12313\|A3F1\|4` |
| `H` heartbeat | węzeł → centrala | `H\|12313\|2\|42\|0` (telefony, minuty pracy, zgłoszenia w kolejce) |

Pola `M` po kolei: węzeł, telefon, numer zgłoszenia, kod, liczba osób, liczba rannych, szerokość, długość, dokładność w metrach, opis miejsca, kontakt, treść.

Kody zgłoszeń:

| Kod | Treść | Priorytet |
|---|---|---|
| `MED` | Potrzebna pomoc medyczna | krytyczny |
| `UNC` | Osoba nieprzytomna | krytyczny |
| `TRP` | Osoba uwięziona | krytyczny |
| `FIR` | Pożar | krytyczny |
| `FLD` | Zalanie | pilny |
| `EVA` | Potrzebna ewakuacja | pilny |
| `SUP` | Brak wody, jedzenia, leków | pilny |
| `MIS` | Zaginiona osoba | pilny |
| `SAFE` | Jestem bezpieczny | informacja |
| `OTH` | Inne | informacja |

## Niezawodność i regulacje

- Węzeł ponawia `M` po ok. 6 s, 15 s i 40 s, z losowym przesunięciem do 3 s. Po 4 próbach bez `A` ustawia `failed`, a telefon pokazuje przycisk „Wyślij ponownie”.
- Centrala odsyła `A` na każdą kopię `M`, nawet na duplikat, bo poprzednie potwierdzenie mogło zginąć. Duplikaty zlicza i nie tworzy z nich nowych zgłoszeń.
- Centrala ponawia `R` w tym samym rytmie co węzeł `M`, aż dostanie `K`. Panel pokazuje, czy odpowiedź dotarła.
- Ustawienia radia: 433 MHz, SF9, BW 125 kHz, CR 4/5, sync word `0x42`, CRC włączone.
- Pasmo 433,05–434,79 MHz w UE (ERC 70-03) pozwala na 10 mW e.r.p. i 10% czasu nadawania. Oba urządzenia nadają z mocą 10 dBm (`LORA_TX_DBM`). Po każdej transmisji trwającej t odczekują 9·t, więc nigdy nie przekraczają 10% czasu nadawania.
