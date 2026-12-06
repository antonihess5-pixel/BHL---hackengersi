# Wersja z GPS drona (aktualna)

Beacon (`esp32-portal`) i centrala (`esp32-central`) z odczytem GPS drona, przekazywaniem między beaconami i logiem z testów w terenie, plus szkic dla ESP na dronie (`esp32-drone-gps`). Starsza wersja bez drona jest w `../esp32-portal` i `../esp32-central`. Obie wersje są zgodne radiowo przy łączności bezpośredniej: beacon i centrala z różnych wersji dalej się słyszą (pozycja drona po prostu nie dociera). Przekazywanie przez innego beacona wymaga centrali z tej wersji.

## Co robi

- ESP na dronie (to od zrzutu) podsłuchuje linię TX modułu GPS drona i co sekundę wysyła pozycję do beacona przez ESP-NOW (ramki Wi-Fi, bez łączenia z siecią). Pakiet jest podpisany kluczem sieci (`lora_key.h`).
- Beacon dokleja pozycję i wysokość nad miejscem startu do sygnału życia LoRa (w trybie lotu co 10 s).
- Dron nie zrzuca beacona: ląduje w wyznaczonym miejscu, serwo zwalnia beacon, dron wraca do bazy. Beacon rozpoznaje to sam, bez sygnału z kodu serwa: na dronie oba ESP są kilka cm od siebie i sygnał ESP-NOW jest bardzo silny (≥ -55 dBm, `ATTACHED_RSSI`). Gdy dron odlatuje, sygnał słabnie albo znika na 20 s. Beacon bierze wtedy ostatnią pozycję, w której dron stał na ziemi po locie (wysokość ±3 m od miejsca startu), jako swoje miejsce. Zapisuje ją w `/drop.txt` (przetrwa restart) i podaje w sygnale życia. Flaga „zwolniono” z kodu serwa (`droneLinkSetReleased(true)`) robi to samo od razu, ale nie jest konieczna. Silny pakiet od drona znaczy, że beacon jest znowu na dronie: nowy lot, miejsce jest kasowane.
- Panel centrali, okno „Rozstawienie dronem”:
  - w locie: prognoza zapasu sygnału po wylądowaniu („Można lecieć dalej”, „Ląduj tutaj”, „Za daleko”),
  - gdy dron stoi na ziemi (wysokość z GPS < 2 m): prawdziwy pomiar na ziemi i werdykt „Wylądował – można zostawić beacon” albo „za słaby zasięg, nie zostawiaj”,
  - po odlocie drona: „Beacon rozstawiony – zasięg OK” z pozycją,
  - odległość od centrali i wysokość lotu liczą się same z GPS drona (pola ręczne są wtedy wyszarzone),
  - „Pozycja beacona”: na dronie albo rozstawiony, ze współrzędnymi i linkiem do mapy; to samo w liście beaconów,
  - pozycja centrali: przycisk „Dron stoi przy centrali – zapisz jego pozycję” (przed startem) albo wpisanie ręczne. Centrala trzyma ją w `/home.txt`.

## Okablowanie (tylko na dronie, beacon bez zmian)

| Skąd | Dokąd |
|---|---|
| TX modułu GPS (MicoAir F10) – najłatwiej pad RX portu GPS na kontrolerze lotu | ESP32-S3 drona, **GPIO 5** |
| GND | GND (wspólna masa; jest, jeśli ESP bierze zasilanie z drona) |

- ESP tylko słucha: kontroler lotu i misja autonomiczna działają jak dotąd. Nie podłączaj niczego do linii RX modułu GPS.
- GPS nadaje w logice 3,3 V, ESP32-S3 też: bez konwertera.
- Pin zmienisz w `drone_link.h` (`GPS_RX_PIN`). GPIO 4 zajmuje serwo zrzutu.
- Prędkość i protokół GPS ustawia kontroler lotu. Szkic sam próbuje 230400, 115200, 57600, 38400, 9600, 460800 i rozumie UBX (NAV-PVT, NAV-POSLLH + NAV-SOL) oraz NMEA (GGA).

## Integracja z kodem zrzutu

W szkicu, który steruje zrzutem:

```cpp
#include "drone_link.h"      // skopiuj drone_link.h i lora_key.h obok szkicu

void setup() { /* ... */ droneLinkBegin(); }
void loop()  { /* ... */ droneLinkLoop(); }

// w miejscu, gdzie serwo otwiera zaczep:
droneLinkSetReleased(true);
```

`droneLinkLoop()` nie blokuje, wywołuj go w każdym obrocie `loop()`. Do testów na biurku jest gotowy szkic `esp32-drone-gps.ino`: wypisuje odczyt GPS na port szeregowy, `r` w monitorze udaje zrzut, `a` ponowne przyczepienie.

## Wgrywanie

Klucz `lora_key.h` nie trafia do gita. `../gen-lora-key.sh` kopiuje go do wszystkich szkiców (także tych trzech).

```bash
cd drone-gps
arduino-cli compile --fqbn esp32:esp32:esp32s3 esp32-drone-gps && arduino-cli upload -p /dev/ttyACM0 --fqbn esp32:esp32:esp32s3 esp32-drone-gps
arduino-cli compile --fqbn esp32:esp32:esp32 esp32-portal && arduino-cli upload -p /dev/ttyUSB1 --fqbn esp32:esp32:esp32 esp32-portal
arduino-cli compile --fqbn esp32:esp32:esp32 esp32-central && arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32 esp32-central
(cd esp32-central && BAUD=230400 ./upload-fs.sh /dev/ttyUSB0)   # panel; zachowuje zgłoszenia, logi i pozycję centrali
```

Porty sprawdź przez `ls /dev/ttyUSB* /dev/ttyACM*` (ESP32-S3 przez natywne USB to zwykle `/dev/ttyACM0`).

Strona beacona (formularz, certyfikat TLS): `(cd esp32-portal && ./upload-fs.sh /dev/ttyUSB1)`. Nadpisuje całą pamięć plików beacona razem z logiem z testu: najpierw pobierz log (`./get-log.py`).

## Log z testu w terenie

Beacon zapisuje przebieg testu w `/log.txt` w pamięci flash (do ok. 2 × 192 kB, starsza część w `/log.old`): start i powód restartu (np. „SPADEK NAPIECIA”), każde nadanie i odbiór LoRa z RSSI/SNR, zmiany kresek, telefony, otwarcia formularza, zgłoszenia (tylko kod, numer i liczby, bez treści, nazwisk i adresów), potwierdzenia, odpowiedzi, tryb lotu, zdarzenia drona i błędy systemu (np. brak pamięci na TLS). Co minutę (w trybie lotu co 30 s) linie `STATUS`: pamięć, kolejki, ile procent czasu nadaje radio, poziom szumu na kanale (min/śr/max dBm) i zasięg w obie strony. Czas liczy się od włączenia (`+h:mm:ss`); gdy centrala z tą wersją ma ustawiony zegar, beacon dostaje go w pakiecie `P` i dopisuje prawdziwą godzinę.

- Po powrocie, przez USB (płytka się nie restartuje): `cd esp32-portal && ./get-log.py /dev/ttyUSB0` zapisuje log w `esp32-portal/logs/` (folder nie trafia do gita).
- W terenie, z telefonu połączonego z beaconem: `http://192.168.4.1/log` (koniec logu), `http://192.168.4.1/log?all` (cały).
- W monitorze portu szeregowego: `log` wypisuje log, `logclear` go kasuje, `status` dopisuje linię STATUS od razu.
- `upload-fs.sh` beacona nadpisuje całą pamięć plików, razem z logiem: najpierw pobierz log.

Centrala zapisuje w `/radio.txt` (przycisk „Log radiowy” w panelu) dodatkowo: powód restartu i ustawienia przy starcie, obce pakiety z RSSI i co minutę `STATUS` z szumem, zajęciem radia i zasięgiem każdego beacona.

Na test Wi-Fi beacona ma moc 8,5 dBm (`WIFI_TX_POWER`, maksimum `WIFI_POWER_19_5dBm`): telefon musi być w promieniu ok. 20–30 m.

## Kilka beaconów: przekazywanie przez sąsiada

Beacon poza zasięgiem centrali sam znajduje innego beacona, który ją słyszy, i wysyła przez niego. Każdy beacon dalej działa jak zwykle: ma własną sieć Wi-Fi, formularz i limity. Nic nie trzeba ustawiać: wszystkie beacony mają ten sam program i ten sam klucz (`lora_key.h`), różnią się tylko numerem (z adresu MAC).

- Beacon zaczyna bezpośrednio. Gdy centrala nie odpowiada przez 150 s (`LINK_FRESH_MS`), wybiera najlepszego sąsiada: słychać go z zapasem SNR co najmniej 3 dB, ma trasę do centrali i nie wysyła przez nas. Mniej przeskoków i lepsze kreski sąsiada wygrywają.
- Najwyżej 3 przeskoki (`MAX_HOPS`). Co 5. sygnał życia idzie prosto do centrali. Gdy ta odpowie z zapasem 8 dB (`ROUTE_GOOD_MARGIN`), beacon wraca do łączności bezpośredniej.
- Kreski u beacona za pośrednikiem pokazują słabsze z dwóch łączy: do pośrednika i pośrednika do centrali.
- Panel centrali pokazuje przy takim beaconie „Łączność: przez beacon X”. Log beacona ma linie `TRASA` (zmiana trasy) i `SASIAD` (nowy sąsiad), a `STATUS` pokazuje trasę i sąsiadów.
- Przekazywanie zajmuje czas radia pośrednika: każdy pakiet nadaje on drugi raz. Limit 10% czasu nadawania na beacon zostaje.
- Test na stole (wszystkie beacony słyszą centralę): w monitorze portu szeregowego beacona wpisz `trasa 12345` (wysyła przez beacon 12345), `trasa centrala` (zawsze prosto) albo `trasa auto` (wybór automatyczny). Ustawienie trwa do restartu.

## Protokół (zmiany względem `esp32-portal/PROTOCOL.md`)

- Przekazywanie (beacon ↔ beacon), wszystko z tym samym podpisem HMAC:
  - `U|rodzic|nadawca|ttl|pakiet`: beacon do swojego pośrednika. Pośrednik z trasą prosto do centrali nadaje `Y|pośrednik|nadawca|pakiet`, inny przekazuje dalej `U|swój rodzic|pośrednik|ttl-1|pakiet`.
  - Na `H` od beacona pod sobą pośrednik odpowiada jak centrala: `Z|pośrednik|P|beacon|rssi|snr|czas|kreski` (centrala nie wysyła wtedy `P`).
  - Centrala do beacona za pośrednikami: `Q|pośrednik|pakiet`, zagnieżdżone raz na każdy przeskok (zewnętrzne dla pośrednika najbliżej centrali). Pośrednik nadaje dalej `Z|pośrednik|pakiet`.
  - Sygnał życia ma na końcu trasę: `0//kreski` (bezpośrednio) albo `przeskoki/rodzic/kreski`. Starsze beacony nie mają tego pola.
  - Centrala ignoruje `U`, `Z` i `Q` (ruch między beaconami), a z `Y` bierze pakiet ze środka.
- Limit loc + imię + opis w zgłoszeniu: 170 bajtów (`LIM_TOTAL`, było 190): zostaje miejsce na opakowanie `U`/`Y`.

- ESP-NOW, dron → beacon, kanał Wi-Fi 6 (kanał AP beacona), rozgłoszeniowo co 1 s, po zrzucie 5 razy co 0,2 s:
  `D|seq|fix|satelity|lat|lon|wysokośćMSL|dokładność|zrzucono` + 4 bajty podpisu HMAC-SHA256. `fix`: 0 brak, 2 = 2D, 3 = 3D.
- Sygnał życia LoRa ma na końcu 4 pola: `H|…|sekundyLotu|lat|lon|wysokośćNadStartem|F` (na dronie) albo `…|lat|lon|0|D` (zrzucony), albo `|||` gdy pozycja nieznana. Wysokość nad startem = wysokość GPS minus wysokość z pierwszego pomiaru po włączeniu beacona.
- `P|węzeł|rssi|snr|czas`: centrala dokleja czas uniksowy, gdy ma ustawiony zegar (beacon używa go w logu; starsze wersje pomijają to pole).
- `GET /api/state`: `home` ({lat, lon} albo null), a każdy beacon: `lat`, `lon`, `agl`, `pos` (`F`, `D` albo null).
  Do tego `via` (numer pośrednika albo null), `hops` (liczba przeskoków) i `routeBars` (kreski beacona, -1 nieznane).
- `POST /api/home {lat, lon}` albo `{node}` (pozycja drona tego beacona). `upload-fs.sh` centrali zachowuje `/home.txt`.
