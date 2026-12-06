# Łączność awaryjna: protokół i centrum

## Architektura

```
 telefon ──Wi-Fi "SIEĆ AWARYJNA - 12313"──> WĘZEŁ (ESP32 + SX1278, bateria)  ~~LoRa 433 MHz~~>  CENTRALA (ESP32 + SX1278)  <──Wi-Fi "SIEĆ AWARYJNA - CENTRALA"── laptop operatora
          HTTPS 192.168.4.1   esp32-portal/                                       esp32-central/               HTTP 192.168.5.1
```

- **Węzeł** (`esp32-portal/`) wystawia otwartą sieć Wi-Fi z captive portalem. Formularz działa po HTTPS, bo tylko wtedy przeglądarka udostępnia GPS. Firmware pakuje zgłoszenie w pakiet LoRa i ponawia wysyłkę bez limitu prób, dopóki centrala go nie potwierdzi.
- **Przekazywanie:** beacon poza zasięgiem centrali sam wysyła przez innego beacona, który ją słyszy (patrz „Przekazywanie przez innego beacona”).
- **Centrala** (`esp32-central/`) to drugi ESP32 z SX1278. Odbiera wszystkie zgłoszenia, od razu je potwierdza i udostępnia panel operatora we własnej sieci Wi-Fi chronionej hasłem. Zapisuje zgłoszenia w `/log.txt`, więc przetrwają restart. Każdy wysłany i odebrany pakiet zapisuje z datą i godziną w logu radiowym `/radio.txt` (patrz „Log radiowy”) i wypisuje na porcie szeregowym.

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
./get-log.py /dev/ttyUSB0        # najpierw log z testu: upload-fs.sh nadpisuje całą pamięć plików
./upload-fs.sh /dev/ttyUSB0
```

Centrala (najpierw zmień `AP_PASS` w `esp32-central.ino`):

```bash
cd esp32-central
arduino-cli compile --fqbn esp32:esp32:esp32 . && arduino-cli upload -p /dev/ttyUSB0 --fqbn esp32:esp32:esp32 .
./upload-fs.sh /dev/ttyUSB0      # zachowuje zgłoszenia i log radiowy; --wipe czyści wszystko
```

Przed pierwszą kompilacją potrzebny jest wspólny klucz sieci: `./gen-lora-key.sh` w katalogu głównym repozytorium (patrz „Bezpieczeństwo radia”).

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
- `portal.html` zawiera `%HOST%`. Firmware wstawia tam nazwę z `host.txt` (np. `siec-awaryjna.duckdns.org`), a bez niej `192.168.4.1`. Gdy okno logowania nie otworzy formularza, użytkownik wpisuje tę nazwę w przeglądarce.
- Strona szuka pozycji tak długo, jak trzeba: najpierw szybki odczyt (także z sieci Wi-Fi), potem dokładny GPS, który się restartuje po każdym przekroczeniu czasu. Przy braku zgody albo wyłączonej lokalizacji pokazuje instrukcję dla iPhone'a albo Androida.
- Gdy GPS nie działa, użytkownik może wpisać adres i opis miejsca. Strona ostrzega, że to gorsze rozwiązanie: ratownicy z innych miast mogą nie znać ulic. Firmware przyjmuje zgłoszenie bez `lat`/`lon` tylko z niepustym `loc`. Jeśli GPS złapie pozycję przed wysłaniem, idzie razem z opisem.

## API węzła (HTTPS)

`POST /api/send`

```json
{"from":"A3F1","id":4,"code":"MED","people":3,"injured":1,"lat":52.22977,"lon":21.01178,"acc":14,
 "loc":"blok B, 2 piętro","name":"Anna","text":"starsza osoba, cukrzyca"}
```

Bez GPS pola `lat`, `lon` i `acc` są pominięte, a `loc` jest wymagane (inaczej `400 missing fields or position`).

Odpowiedź: `{"ok":true,"status":"queued"}`. Ponowne wysłanie tego samego `from` + `id` nie tworzy duplikatu.

- `503 {"ok":false,"error":"node full"}`: wszystkie 24 miejsca zajmują niedostarczone zgłoszenia. Węzeł nigdy nie usuwa niedostarczonego zgłoszenia, żeby zrobić miejsce.
- `429 {"ok":false,"error":"too many open reports"}`: ten telefon (adres IP) ma już 3 niepotwierdzone przez centralę zgłoszenia. Jeden telefon nie zapełni węzła. Telefon trzyma zgłoszenie i ponawia przy kolejnym odpytaniu.

`GET /api/status?from=A3F1`

```json
{"node":{"id":"12313","lora":true,"clients":2},
 "messages":[{"id":4,"status":"ack","tries":2}],
 "replies":[{"ref":4,"seq":1,"text":"Zespół w drodze","seen":true}],
 "followups":[{"ref":4,"n":1,"status":"ack"}]}
```

Statusy: `queued` (czeka na nadanie), `sent` (nadane radiem, `tries` prób), `ack` (centrala potwierdziła). Statusu „nie dotarło” nie ma: węzeł ponawia do skutku. `seq` to numer odpowiedzi centrali, `seen` mówi, czy centrala wie już o odczycie.

`POST /api/seen {"from":"A3F1","id":4,"n":1}`: telefon pokazał odpowiedź nr 1. Węzeł przekazuje to centrali pakietem `V`.

`POST /api/followup {"from":"A3F1","id":4,"n":1,"text":"woda dalej rośnie"}`: kolejna wiadomość telefonu do zgłoszenia nr 4 („Odpisz centrum”), do 160 B. Węzeł nadaje ją pakietem `F`, dopiero gdy samo zgłoszenie ma `A`, i ponawia do `G`. `404 unknown report`: węzeł nie zna zgłoszenia (telefon wtedy najpierw wysyła je ponownie). `503`: brak miejsca (16 wiadomości). Status w `followups`: `queued`, `sent`, `ack`.

## API centrali (HTTP, tylko sieć operatora)

- `GET /api/state?since=SEQ` zwraca zgłoszenia zmienione od `SEQ` i listę węzłów.
- `POST /api/reply {key, text}` dodaje odpowiedź do kolejki i zwraca jej numer `{"ok":true,"n":3}`. Klucz zgłoszenia to `węzeł:telefon:id`. Można wysłać kilka odpowiedzi z rzędu, nie czekając na dostarczenie poprzednich. `503`: 100 odpowiedzi czeka jeszcze na dostarczenie.
- W `GET /api/state` każde zgłoszenie ma `replies` (`[{n, text, status, tries, at, ms}]`, status `sending`, `delivered` albo `seen`), `replyN` (numer ostatniej odpowiedzi) i `replyStatus` (`sending`, gdy któraś jest w drodze, inaczej status ostatniej). Panel pokazuje przy każdej odpowiedzi pasek: W kolejce, Nadane radiem, Na węźle, Odczytane.
- Zgłoszenie bez GPS ma w `GET /api/state` `lat` i `lon` równe `null`. Panel pokazuje wtedy wpisany adres z ostrzeżeniem i znacznik „bez GPS” na liście.
- `followups` zgłoszenia to wiadomości od zgłaszającego: `[{n, text, at, ms}]`. Nowa wiadomość daje na liście znacznik „nowa wiadomość” i powiadomienie.
- `POST /api/status {key, state}` zmienia status zgłoszenia: `new`, `accepted`, `progress` albo `closed`.
- `POST /api/time {ms}` ustawia zegar centrali z przeglądarki operatora. ESP32 nie ma zegara RTC.
- `GET /api/radiolog` zwraca log radiowy jako tekst. W panelu otwiera go przycisk „Log radiowy”.
- `POST /api/reset {"confirm":"RESET"}` czyści historię całego systemu (patrz „Reset historii przed prezentacją”). `GET /api/state` ma `gen`, numer ostatniego resetu: panel przeładowuje się, gdy się zmieni.
- `POST /api/flight {node, minutes}` włącza tryb lotu na węźle na tyle minut (0 = wyłącza). Węzeł dostaje polecenie w odpowiedzi na najbliższy sygnał życia.
- W `GET /api/state` jest `deployRssi` (próg alarmu „Rozstaw węzeł”, dBm), a każdy węzeł ma: `rssi`, `snr` (jak centrala go słyszy), `downRssi`, `downSnr` (jak on słyszy centralę albo pośrednika), `flightLeft` (sekundy trybu lotu), `flightPending`, `linkRssi` (mediana pomiarów w locie albo null), `deploy` (alarm włączony), `via` (numer pośrednika albo null), `hops`, `routeBars` (kreski węzła, -1 nieznane).

## Log radiowy

Centrala zapisuje każdy pakiet, który nadała albo odebrała ze swojej sieci, w pliku `/radio.txt`. Pakiety obcych sieci (bez poprawnego podpisu) mają tylko linię `RX-OBCY`, bez treści. Jedna linia to jeden pakiet:

```
2026-12-05 19:45:51 RX -56 dBm SNR 13.8 M|51376|7B41|2|MED|1|0|52.22977|21.01178|14|||
2026-12-05 19:45:51 TX A|51376|7B41|2
2026-12-05 19:46:30 TX R|51376|7B41|2|1|Zespół w drodze
2026-12-05 19:46:31 RX -57 dBm SNR 13.5 K|51376|7B41|2|1
```

- `TX-BLAD` oznacza nadawanie przerwane po 3 s, po którym radio zostało zrestartowane. `START` oznacza uruchomienie centrali (z powodem restartu), `USTAWIENIA` jej ustawienia radia.
- `RX-OBCY`: pakiet bez poprawnego podpisu (inna sieć LoRa w okolicy), tylko długość, RSSI i SNR, bez treści.
- `STATUS` co minutę: pamięć, kolejka, ile procent czasu nadaje radio, szum na kanale (min/śr/max dBm) i zasięg każdego beacona.
- `ROZSTAW`: alarm „Rozstaw węzeł” włączony albo wyłączony (patrz „Tryb lotu i rozstawianie węzła”).
- Czas jest polski. Dopóki nikt nie otworzył panelu po starcie centrali, ESP32 nie zna daty. Wtedy w logu jest czas od uruchomienia, np. `+00:05:12`.
- Po przekroczeniu 200 KB plik przechodzi do `/radio.old`, a poprzedni `/radio.old` jest usuwany. W pamięci zostaje ok. 400 KB, czyli kilka dni ruchu.
- `upload-fs.sh` centrali najpierw odczytuje z płytki `/log.txt`, `/radio.txt`, `/radio.old` i `/gen.txt` (numer resetu), a potem wgrywa je razem z nowymi plikami panelu.
- `RESET`: historia wyczyszczona z panelu, z numerem resetu.

## Pakiety LoRa

Tekst UTF-8, pola rozdzielone `|`, a na końcu 4 bajty podpisu (patrz niżej). Firmware zamienia `|` i znaki nowej linii w treści na spacje. Pakiet razem z podpisem ma najwyżej 255 bajtów. Limity pól: `loc` 120 B, `name` 30 B, `text` 160 B, ale `loc` + `name` + `text` razem najwyżej 170 B (telefon pokazuje to paskiem i nie pozwala pisać dalej). Zostaje miejsce na opakowanie `U`/`Y` przy przekazywaniu. Odpowiedź i wiadomość telefonu: 160 B.

| Typ | Kierunek | Format |
|---|---|---|
| `M` zgłoszenie | węzeł → centrala | `M\|12313\|A3F1\|4\|MED\|3\|1\|52.22977\|21.01178\|14\|blok B\|Anna\|cukrzyca` |
| `A` potwierdzenie | centrala → węzeł | `A\|12313\|A3F1\|4` |
| `R` odpowiedź nr n | centrala → węzeł | `R\|12313\|A3F1\|4\|1\|Zespół w drodze` |
| `K` węzeł ma odpowiedź n | węzeł → centrala | `K\|12313\|A3F1\|4\|1` |
| `V` telefon pokazał odpowiedź n | węzeł → centrala | `V\|12313\|A3F1\|4\|1` |
| `W` centrala wie o odczycie | centrala → węzeł | `W\|12313\|A3F1\|4\|1` |
| `F` wiadomość telefonu nr n | węzeł → centrala | `F\|12313\|A3F1\|4\|1\|woda dalej rośnie` |
| `G` centrala ma wiadomość n | centrala → węzeł | `G\|12313\|A3F1\|4\|1` |
| `H` heartbeat | węzeł → centrala | `H\|12313\|2\|42\|0\|-57\|9.5\|1184\|0\|0//4` (telefony, minuty pracy, zgłoszenia w kolejce, jak węzeł słyszy centralę albo pośrednika: RSSI i SNR, puste gdy nie słyszał; sekundy trybu lotu, 0 = zwykły; numer ostatniego resetu historii; trasa: `0//kreski` bezpośrednio albo `przeskoki/pośrednik/kreski`) |
| `P` jak centrala słyszy węzeł | centrala → węzeł | `P\|12313\|-58\|13.0\|1796558400` (odpowiedź na każdy `H` słyszany bezpośrednio: RSSI, SNR i czas uniksowy, gdy centrala ma ustawiony zegar) |
| `T` tryb lotu | centrala → węzeł | `T\|12313\|flight\|1200` (sekundy, 0 = koniec; wysyłane po każdym `H`, aż węzeł zgłosi zmianę) |
| `X` reset historii | centrala → węzeł | `X\|12313\|1796558400` (numer resetu; wysyłany po każdym `H` z mniejszym numerem) |
| `U` do pośrednika | węzeł → węzeł | `U\|51376\|12313\|3\|<pakiet>` (pośrednik, nadawca, ile przeskoków jeszcze wolno) |
| `Y` przekazane do centrali | węzeł → centrala | `Y\|51376\|12313\|<pakiet>` (pośrednik, który słyszy centralę; nadawca) |
| `Q` od centrali przez pośrednika | centrala → węzeł | `Q\|51376\|<pakiet>` (jedno opakowanie na każdy przeskok, zewnętrzne dla pośrednika najbliżej centrali) |
| `Z` od pośrednika w dół | węzeł → węzeł | `Z\|51376\|<pakiet>`, a jako odpowiedź na `H`: `Z\|51376\|P\|12313\|-61\|9.8\|czas\|kreski` |

Pola `M` po kolei: węzeł, telefon, numer zgłoszenia, kod, liczba osób, liczba rannych, szerokość, długość, dokładność w metrach, opis miejsca, kontakt, treść. Bez GPS szerokość, długość i dokładność są puste: `M|12313|A3F1|4|EVA|3|0||||ul. Wioślarska 8, szary blok|Anna|`.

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

Każda wiadomość dociera albo jest ponawiana bez końca. Żadna strona nie poddaje się po kilku próbach.

- **Zgłoszenie:** węzeł ponawia `M` po 6 s, 15 s, 30 s, a potem co 60 s, z losowym przesunięciem do 3 s, aż dostanie `A`. Centrala odsyła `A` na każdą kopię `M`, nawet na duplikat, bo poprzednie potwierdzenie mogło zginąć. Duplikaty zlicza i nie tworzy z nich nowych zgłoszeń.
- **Kilka naraz:** telefon może wysłać kolejne zgłoszenie, zanim poprzednie dotrze. Każde jest ponawiane osobno.
- **Telefon pokazuje:** po wysłaniu formularz się zwija, a na górze jest karta zgłoszenia z paskiem postępu: Wysłane, W drodze, Odebrane, Odpowiedź (bez numerów prób; „to może potrwać do minuty”). Gdy węzeł nie zna zgłoszenia (restart węzła albo brak połączenia z telefonem), strona sama wysyła je do węzła jeszcze raz.
- **Odpowiedź:** centrala numeruje odpowiedzi na dane zgłoszenie (1, 2, …) i ponawia każdą `R` osobno, w tym samym rytmie, aż dostanie `K` z jej numerem. Kilka odpowiedzi może być w drodze naraz. Węzeł przechowuje każdą (do 48) aż do odczytu na telefonie, a telefon układa je według numeru. Po restarcie centrali niedostarczone odpowiedzi są wysyłane dalej. W `/log.txt` linia `R|klucz|status|n|czas|treść`.
- **Wiadomość telefonu:** węzeł ponawia `F` w tym samym rytmie, aż dostanie `G` z tym numerem. Centrala odsyła `G` na każdą kopię i zapisuje wiadomość w `/log.txt` (linia `F|klucz|n|czas|treść`).
- **Odczyt:** gdy telefon wyświetli odpowiedzi, strona wywołuje `/api/seen` z numerem ostatniej, przed którą nie brakuje żadnej. `V n` znaczy, że odczytane są odpowiedzi 1..n. Węzeł ponawia `V`, aż centrala odpowie `W`.
- **Panel pokazuje** przy każdej odpowiedzi: „Czeka na nadanie radiem”, „W drodze · nadano N×”, „Dotarło do węzła · czeka, aż telefon je pokaże”, „Odczytane na telefonie”.
- Gdy węzeł dostanie `R` do zgłoszenia, którego nie zna (restart węzła), i tak zapisuje odpowiedź, żeby telefon mógł ją zobaczyć.
- Ustawienia radia: 434,5 MHz, SF10, BW 125 kHz, CR 4/5, sync word `0xB5`, CRC włączone.
- Pasmo 433,05–434,79 MHz w UE (ERC 70-03) pozwala bez licencji na 10 mW e.r.p. i 10% czasu nadawania. Projekt nadaje z mocą 20 dBm (`LORA_TX_DBM`) na licencji krótkofalarskiej operatora zespołu (pasmo 70 cm); bez licencji ustaw 10. Po każdej transmisji trwającej t urządzenie odczekuje 9·t, więc nigdy nie przekracza 10% czasu nadawania.

## Bezpieczeństwo radia

W okolicy działa wiele innych modułów LoRa. Węzły i centrala rozmawiają tylko ze sobą dzięki trzem zabezpieczeniom:

- **Częstotliwość 434,5 MHz:** to wciąż pasmo 433,05–434,79 MHz, ale z dala od domyślnych 433,0–433,2 MHz, na których nadaje większość zestawów.
- **Własny sync word `0xB5`:** zamiast domyślnego `0x12` i LoRaWAN-owego `0x34`. Moduł odrzuca wtedy część obcych pakietów już w radiu, choć nie wszystkie.
- **Podpis każdego pakietu:** na końcu pakietu są 4 bajty skróconego HMAC-SHA256 liczonego wspólnym kluczem sieci. Pakiet bez poprawnego podpisu jest odrzucany przed jakąkolwiek obróbką. Dzięki temu nikt bez klucza nie wstrzyknie fałszywego zgłoszenia, potwierdzenia ani odpowiedzi. Linie `STATUS` w logach pokazują, ile obcych pakietów odrzucono.

Klucz:
- Generuje go `./gen-lora-key.sh`. Zapisuje `lora_key.h` w `esp32-portal/` i `esp32-central/`. Plik nie trafia do gita.
- Wszystkie płytki jednej sieci muszą być skompilowane z tym samym plikiem. Przekaż go zespołowi prywatnie, nie przez repozytorium. Bez niego kompilacja kończy się czytelnym błędem.
- Nowy klucz (`--force`) to nowa sieć: trzeba ponownie wgrać wszystkie płytki.

Treść zgłoszeń, w tym pozycja GPS, nie jest szyfrowana. Podpis chroni przed podszywaniem się, ale nie przed podsłuchem.

## Zasięg, tryb lotu i rozstawianie węzła

- Węzeł mierzy łącze w obie strony: każdy pakiet od centrali daje pomiar „centrala → węzeł”, a odpowiedź `P` na sygnał życia daje „węzeł → centrala”. Telefon pokazuje 0–4 kreski z gorszego kierunku (zapas SNR ponad próg odbioru: ≥17 dB 4 kreski, ≥11 dB 3, ≥5 dB 2, mniej 1, brak pomiaru przez 150 s: 0).
- Tryb lotu: po włączeniu węzeł przez 20 minut wysyła sygnał życia co 10 s zamiast co minutę. Panel może go przedłużyć albo wyłączyć (`POST /api/flight`).
- Dron zanosi włączony węzeł w teren. Centrala po każdym sygnale życia bierze gorszy kierunek łącza (jak centrala słyszy węzeł i jak węzeł słyszy centralę; za pośrednikiem: jak węzeł słyszy pośrednika) i medianę 3 ostatnich pomiarów. Gdy mediana spadnie do **-90 dBm** (`DEPLOY_RSSI` w `esp32-central.ino`), panel pokazuje czerwony pasek „ROZSTAW WĘZEŁ” z dźwiękiem, a log radiowy linię `ROZSTAW`. Alarm gaśnie, gdy sygnał wróci powyżej -86 dBm (dron zawrócił) albo operator kliknie „Węzeł rozstawiony – wyłącz tryb lotu”.
- Dlaczego -90 dBm: pomiar jest w powietrzu, a węzeł położony na ziemi traci jeszcze ok. 20–30 dB. Granica odbioru przy SF10 to SNR -15 dB, czyli ok. -123 dBm przy szumie -108 dBm zmierzonym w mieście. -90 dBm w powietrzu daje na ziemi ok. -110…-120 dBm, z zapasem na zaniki.
- Okno „Rozstawienie węzła” w panelu pokazuje sygnał teraz, wykres ostatnich pomiarów z progiem i przyciski trybu lotu.

## Reset historii przed prezentacją

Ukryty przycisk w panelu centrali: **5 szybkich kliknięć w czerwone „SOS”** w lewym górnym rogu, potem potwierdzenie. Tego nie da się cofnąć.

- Centrala kasuje wszystkie zgłoszenia, odpowiedzi i wiadomości, `/log.txt` i log radiowy. Lista beaconów zostaje. Numer resetu rośnie (czas uniksowy, zapisany w `/gen.txt`), otwarte panele same się przeładowują.
- Każdy beacon dostaje `X|beacon|numer`: kasuje zgłoszenia, odpowiedzi i wiadomości, zapisuje numer w `/gen.txt` i podaje go w sygnale życia. Beacon, który był wyłączony albo poza zasięgiem, dostaje `X` po swoim najbliższym sygnale życia z niższym numerem. Log z testu w terenie (`/log.txt` beacona) zostaje, z linią `RESET`.
- Telefon widzi nowy numer w `/api/status` (`gen`) i kasuje swoją historię, zanim cokolwiek wyśle ponownie. Telefon z historią sprzed tej funkcji (bez numeru) też zostaje wyczyszczony.

## Przekazywanie przez innego beacona

Beacon poza zasięgiem centrali sam znajduje innego beacona, który ją słyszy, i wysyła przez niego. Każdy beacon dalej działa jak zwykle: ma własną sieć Wi-Fi, formularz i limity. Nic nie trzeba ustawiać: wszystkie beacony mają ten sam program i ten sam klucz (`lora_key.h`), różnią się tylko numerem.

- Beacon zaczyna bezpośrednio. Gdy centrala nie odpowiada przez 150 s (`LINK_FRESH_MS`), wybiera najlepszego sąsiada: słychać go z zapasem SNR co najmniej 3 dB, ma trasę do centrali i nie wysyła przez nas. Mniej przeskoków i lepsze kreski sąsiada wygrywają.
- Najwyżej 3 przeskoki (`MAX_HOPS`). Co 5. sygnał życia idzie prosto do centrali. Gdy ta odpowie z zapasem 8 dB (`ROUTE_GOOD_MARGIN`), beacon wraca do łączności bezpośredniej.
- Kreski u beacona za pośrednikiem pokazują słabsze z dwóch łączy: do pośrednika i pośrednika do centrali.
- Pakiety: `U` w górę do pośrednika, `Y` od pośrednika do centrali, `Q` od centrali w dół, `Z` od pośrednika do beaconów pod nim (tabela „Pakiety LoRa”). Na `H` od beacona pod sobą pośrednik odpowiada jak centrala (`Z|…|P|…`); centrala odpowiada `P` tylko na `H` słyszane bezpośrednio. Centrala ignoruje `U`, `Z` i `Q`.
- Panel centrali pokazuje przy takim beaconie „Łączność: przez beacon X”.
- Przekazywanie zajmuje czas radia pośrednika: każdy pakiet nadaje on drugi raz. Limit 10% czasu nadawania na beacon zostaje.
- Test na stole (wszystkie beacony słyszą centralę): w monitorze portu szeregowego beacona wpisz `trasa 12345` (wysyła przez beacon 12345), `trasa centrala` (zawsze prosto) albo `trasa auto` (wybór automatyczny). Ustawienie trwa do restartu.

## Log z testu w terenie (beacon)

Beacon zapisuje przebieg testu w `/log.txt` w pamięci flash (do ok. 2 × 192 kB, starsza część w `/log.old`): start i powód restartu (np. „SPADEK NAPIECIA”), każde nadanie i odbiór LoRa z RSSI/SNR, zmiany kresek i trasy, telefony, otwarcia formularza, zgłoszenia (tylko kod, numer i liczby, bez treści, nazwisk i adresów), potwierdzenia, odpowiedzi, tryb lotu i błędy systemu. Co minutę (w trybie lotu co 30 s) linie `STATUS`: pamięć, kolejki, ile procent czasu nadaje radio, szum na kanale i zasięg w obie strony. Czas liczy się od włączenia (`+h:mm:ss`), a po pierwszym `P` z czasem także prawdziwa godzina.

- Przez USB (płytka się nie restartuje): `./get-log.py /dev/ttyUSB0` zapisuje log w `logs/` (folder nie trafia do gita).
- Z telefonu połączonego z beaconem: `http://192.168.4.1/log` (koniec logu), `http://192.168.4.1/log?all` (cały).
- W monitorze portu szeregowego: `log` wypisuje log, `logclear` go kasuje, `status` dopisuje linię STATUS od razu.
- `upload-fs.sh` beacona nadpisuje całą pamięć plików, razem z logiem: najpierw pobierz log.
- Wi-Fi beacona ma moc 8,5 dBm (`WIFI_TX_POWER`, maksimum `WIFI_POWER_19_5dBm`): telefon musi być w promieniu ok. 20–30 m.
