/*
  zrzut_serwo_mavlink.ino - BHL 2026, dron, WARIANT UART (MAVLink, ArduPilot)
  Przycisk na aparaturze -> ELRS -> FC MicoAir405 Mini (ArduPilot) -> UART4 (MAVLink) -> ESP32 -> serwo

  Plytka: "ESP32S3 Dev Module" (ESP32-S3-DevKit, modul ESP32-S3-WROOM-1 N8R8)
  Biblioteki z Library Managera:
    "MAVLink"    (Oleg Kalachev)
    "ESP32Servo" (Kevin Harrington)

  POLACZENIA
    FC, zlacze UART4 (Rx4, Tx4, 5V, GND):
      Tx4 -> GPIO17 ESP32-S3 (RX Serial1, PIN_FC_RX)
      Rx4 <- GPIO18 ESP32-S3 (TX Serial1, PIN_FC_TX)
      GND -> G ESP32-S3         <- wspolna masa, bez niej nie zadziala
      5V  -> NIE PODLACZAC      (ESP32 jest zasilany z przetwornicy)
    serwo: sygnal (pomaranczowy) -> GPIO4, + (czerwony) -> 5 V z przetwornicy, - (brazowy) -> GND
    ESP32-S3: pin 5V -> 5 V z przetwornicy, G -> GND
    Na ESP32-S3 NIE uzywac: 0, 3, 45, 46 (piny startowe), 19, 20 (USB), 43, 44 (TX/RX),
    35, 36, 37 (pamiec PSRAM w module N8R8), 38/48 (dioda RGB).

  PARAMETRY ARDUPILOT (Mission Planner -> Config -> Full Parameter List, potem restart FC)
    SERIAL4_PROTOCOL = 2     MAVLink2 (na tej plytce domyslnie)
    SERIAL4_BAUD     = 115   115200 - musi sie zgadzac z FC_BAUD ponizej
    RC8_OPTION       = 0     FC nic nie robi z kanalem 8, czyta go tylko ESP32
    ELRS na UART1:   SERIAL1_PROTOCOL = 23, SERIAL6_PROTOCOL rozny od 23
    Strumieni SRx_... nie trzeba ustawiac: ESP32 sam prosi FC o RC_CHANNELS
    i GLOBAL_POSITION_INT komenda MAV_CMD_SET_MESSAGE_INTERVAL.

  DZIALANIE
    - ESP32 czyta z FC: HEARTBEAT (czy jest lacze, czy dron uzbrojony),
      RC_CHANNELS (kanal zrzutu), GLOBAL_POSITION_INT (pozycja i wysokosc przy zrzucie)
    - kanal zrzutu przechodzi z "puszczony" (< PROG_PUSZCZONY) na "wcisniety"
      (> PROG_WCISNIETY) = ZRZUT; przytrzymanie nie powtarza zrzutu
    - przycisk wcisniety przy starcie albo po powrocie lacza NIE zrzuca
      (trzeba go puscic i nacisnac jeszcze raz)
    - brak HEARTBEAT z FC przez 2 s albo brak RC przez 1 s = nic sie nie zrzuca
    - ESP32 co 1 s wysyla wlasny HEARTBEAT (komponent 191) - widac go w
      Mission Planner: Ctrl+F -> MAVLink Inspector
    - po kazdym zrzucie wywolywana jest poZrzucie(): wypisuje pozycje,
      tam mozna dopisac wyslanie pozycji zrzutu przez LoRa

  DIODA RGB na plytce: miga = brak lacza z FC, swieci = lacze OK, gasnie = przycisk wcisniety

  SERIAL MONITOR 115200, koniec linii "Newline":
    o      - otworz
    z      - zamknij
    u1500  - ustaw serwo na 1500 us (kalibracja pozycji)
    s      - stan (lacze, uzbrojenie, kanal, pozycja)
*/

#include <MAVLink.h>
#include <ESP32Servo.h>

// --- UART do FC ---
const int PIN_FC_RX = 17; // <- Tx4 FC
const int PIN_FC_TX = 18; // -> Rx4 FC
const uint32_t FC_BAUD = 115200;   // = SERIAL4_BAUD 115

// --- serwo i dioda ---
const int PIN_SERWO = 4;
const int US_ZAMKNIETE = 1100;     // dobierzcie komenda uXXXX i wpiszcie tutaj
const int US_OTWARTE   = 1900;
const unsigned long CZAS_OTWARCIA_MS = 2000;   // 0 = kazde nacisniecie przelacza otwarte/zamkniete

// --- kanal zrzutu ---
const int KANAL_ZRZUTU = 8;              // CH8 na aparaturze
const uint16_t PROG_WCISNIETY = 1700;    // us
const uint16_t PROG_PUSZCZONY = 1300;    // us (histereza)
const bool WYMAGAJ_UZBROJENIA = false;   // true = zrzut tylko gdy dron uzbrojony

// --- MAVLink ---
const uint8_t MOJ_SYSID  = 1;                              // ten sam system co dron
const uint8_t MOJ_COMPID = MAV_COMP_ID_ONBOARD_COMPUTER;   // 191
const unsigned long TIMEOUT_HEARTBEAT_MS = 2000;
const unsigned long TIMEOUT_RC_MS        = 1000;
const unsigned long TIMEOUT_POZYCJI_MS   = 3000;
const unsigned long ODSTEP_PROSB_MS      = 2000;
const float RC_HZ      = 20;
const float POZYCJA_HZ = 2;

Servo serwo;

#ifdef RGB_BUILTIN
const int PIN_LED = RGB_BUILTIN;   // dioda RGB na plytce (GPIO48 albo GPIO38 - zalezy od wersji plytki)
#else
const int PIN_LED = -1;            // brak diody w definicji plytki - kod dziala bez niej
#endif

void dioda(bool wlaczona) {        // zapis tylko przy zmianie (dioda RGB jest sterowana protokolem)
  static int ostatni = -1;
  if (PIN_LED < 0 || ostatni == (int)wlaczona) return;
  digitalWrite(PIN_LED, wlaczona ? HIGH : LOW);
  ostatni = wlaczona;
}

bool lacze = false;
uint8_t fcSysid = 0, fcCompid = 0;
unsigned long czasHeartbeat = 0, czasRc = 0, czasPozycji = 0;
unsigned long czasProsby = 0, czasMojegoHeartbeat = 0;
bool dronUzbrojony = false;

uint16_t kanalUs = 0;
int32_t lat = 0, lon = 0, wysRelMm = 0;
bool maPozycje = false;

enum StanPrzycisku { NIEZNANY, PUSZCZONY, WCISNIETY };
StanPrzycisku przycisk = NIEZNANY;

bool otwarte = false;
unsigned long czasOtwarcia = 0;
unsigned long licznikZrzutow = 0;

// ---------------- MAVLink: wysylanie ----------------

void wyslij(mavlink_message_t& msg) {
  uint8_t buf[MAVLINK_MAX_PACKET_LEN];
  uint16_t len = mavlink_msg_to_send_buffer(buf, &msg);
  Serial1.write(buf, len);
}

void wyslijHeartbeat() {
  mavlink_message_t msg;
  mavlink_msg_heartbeat_pack(MOJ_SYSID, MOJ_COMPID, &msg,
                             MAV_TYPE_ONBOARD_CONTROLLER, MAV_AUTOPILOT_INVALID,
                             0, 0, MAV_STATE_ACTIVE);
  wyslij(msg);
}

void poprosOWiadomosc(uint32_t idWiadomosci, float hz) {
  mavlink_message_t msg;
  mavlink_msg_command_long_pack(MOJ_SYSID, MOJ_COMPID, &msg,
                                fcSysid, fcCompid,
                                MAV_CMD_SET_MESSAGE_INTERVAL, 0,
                                (float)idWiadomosci, 1000000.0f / hz,
                                0, 0, 0, 0, 0);
  wyslij(msg);
}

// ---------------- serwo ----------------

void ustawSerwo(int us) {
  serwo.writeMicroseconds(constrain(us, 500, 2500));
}

void poZrzucie() {
  if (maPozycje) {
    Serial.printf("  pozycja: %.7f, %.7f, wys. %.1f m nad startem\n",
                  lat / 1e7, lon / 1e7, wysRelMm / 1000.0);
  } else if (czasPozycji > 0) {
    Serial.printf("  pozycja: brak GPS, wys. %.1f m nad startem\n", wysRelMm / 1000.0);
  } else {
    Serial.println("  pozycja: brak danych z FC");
  }
  // TU mozna dopisac np. wyslanie pozycji zrzutu przez LoRa do terminala
}

void otworz(const char* zrodlo) {
  ustawSerwo(US_OTWARTE);
  otwarte = true;
  czasOtwarcia = millis();
  licznikZrzutow++;
  Serial.printf("[ZRZUT #%lu] OTWARTE (%s)\n", licznikZrzutow, zrodlo);
  poZrzucie();
}

void zamknij(const char* zrodlo) {
  ustawSerwo(US_ZAMKNIETE);
  otwarte = false;
  Serial.printf("[ZRZUT] zamkniete (%s)\n", zrodlo);
}

// ---------------- MAVLink: odbior ----------------

uint16_t kanal(const mavlink_rc_channels_t& rc, int n) {
  const uint16_t k[18] = {
    rc.chan1_raw,  rc.chan2_raw,  rc.chan3_raw,  rc.chan4_raw,  rc.chan5_raw,  rc.chan6_raw,
    rc.chan7_raw,  rc.chan8_raw,  rc.chan9_raw,  rc.chan10_raw, rc.chan11_raw, rc.chan12_raw,
    rc.chan13_raw, rc.chan14_raw, rc.chan15_raw, rc.chan16_raw, rc.chan17_raw, rc.chan18_raw
  };
  return (n >= 1 && n <= 18) ? k[n - 1] : 0;
}

void obsluzKanal(uint16_t us) {
  if (us == 0 || us == UINT16_MAX) {       // kanal nieuzywany / brak danych
    przycisk = NIEZNANY;
    return;
  }
  kanalUs = us;

  StanPrzycisku nowy;
  if (us >= PROG_WCISNIETY)      nowy = WCISNIETY;
  else if (us <= PROG_PUSZCZONY) nowy = PUSZCZONY;
  else return;                             // strefa histerezy - bez zmian

  if (nowy == WCISNIETY && przycisk == PUSZCZONY) {
    if (WYMAGAJ_UZBROJENIA && !dronUzbrojony) {
      Serial.println("Przycisk wcisniety, ale dron nie jest uzbrojony - brak zrzutu");
    } else if (CZAS_OTWARCIA_MS == 0 && otwarte) {
      zamknij("FC");
    } else {
      otworz("FC");
    }
  } else if (nowy == WCISNIETY && przycisk == NIEZNANY) {
    Serial.println("Przycisk zrzutu wcisniety przy starcie/po utracie lacza - pusc go, zeby odblokowac");
  }
  przycisk = nowy;
}

void obsluzWiadomosc(const mavlink_message_t& msg) {
  switch (msg.msgid) {
    case MAVLINK_MSG_ID_HEARTBEAT: {
      mavlink_heartbeat_t hb;
      mavlink_msg_heartbeat_decode(&msg, &hb);
      // tylko autopilot; pomijamy HEARTBEAT z Mission Plannera (GCS) i innych urzadzen
      if (hb.autopilot == MAV_AUTOPILOT_INVALID || hb.type == MAV_TYPE_GCS) break;
      if (!lacze) {
        Serial.printf("Lacze z FC OK (sysid %d, compid %d)\n", msg.sysid, msg.compid);
        czasProsby = millis() - ODSTEP_PROSB_MS;   // od razu popros o dane
      }
      fcSysid = msg.sysid;
      fcCompid = msg.compid;
      lacze = true;
      czasHeartbeat = millis();
      bool uzb = (hb.base_mode & MAV_MODE_FLAG_SAFETY_ARMED) != 0;
      if (uzb != dronUzbrojony) Serial.println(uzb ? "Dron UZBROJONY" : "Dron rozbrojony");
      dronUzbrojony = uzb;
      break;
    }
    case MAVLINK_MSG_ID_RC_CHANNELS: {
      if (!lacze || msg.sysid != fcSysid || msg.compid != fcCompid) break;
      mavlink_rc_channels_t rc;
      mavlink_msg_rc_channels_decode(&msg, &rc);
      czasRc = millis();
      if (rc.chancount < KANAL_ZRZUTU) {   // brak sygnalu RC albo za malo kanalow
        przycisk = NIEZNANY;
        break;
      }
      obsluzKanal(kanal(rc, KANAL_ZRZUTU));
      break;
    }
    case MAVLINK_MSG_ID_GLOBAL_POSITION_INT: {
      if (!lacze || msg.sysid != fcSysid || msg.compid != fcCompid) break;
      mavlink_global_position_int_t p;
      mavlink_msg_global_position_int_decode(&msg, &p);
      lat = p.lat;
      lon = p.lon;
      wysRelMm = p.relative_alt;
      maPozycje = (lat != 0 || lon != 0);
      czasPozycji = millis();
      break;
    }
  }
}

// ---------------- Serial Monitor ----------------

const char* nazwaStanu(int s) {  // int, nie enum: Arduino IDE wstawia prototyp przed enumem
  return s == WCISNIETY ? "wcisniety" : (s == PUSZCZONY ? "puszczony" : "nieznany");
}

void obsluzSerial() {
  if (!Serial.available()) return;
  String cmd = Serial.readStringUntil('\n');
  cmd.trim();
  if (cmd.length() == 0) return;

  switch (cmd.charAt(0)) {
    case 'o':
      otworz("serial");
      break;
    case 'z':
      zamknij("serial");
      break;
    case 'u': {
      int us = cmd.substring(1).toInt();
      if (us >= 500 && us <= 2500) {
        ustawSerwo(us);
        Serial.printf("serwo = %d us\n", us);
      } else {
        Serial.println("podaj 500..2500, np. u1500");
      }
      break;
    }
    case 's':
      Serial.printf("lacze=%d uzbrojony=%d CH%d=%u (%s) otwarte=%d zrzutow=%lu\n",
                    (int)lacze, (int)dronUzbrojony, KANAL_ZRZUTU, (unsigned)kanalUs,
                    nazwaStanu(przycisk), (int)otwarte, licznikZrzutow);
      poZrzucie();
      break;
    default:
      Serial.println("komendy: o, z, u1500, s");
  }
}

// ---------------- setup / loop ----------------

void setup() {
  Serial.begin(115200);
  Serial.setTimeout(50);
  Serial1.begin(FC_BAUD, SERIAL_8N1, PIN_FC_RX, PIN_FC_TX);

  serwo.setPeriodHertz(50);
  serwo.attach(PIN_SERWO, 500, 2500);
  ustawSerwo(US_ZAMKNIETE);          // od razu pozycja bezpieczna

  Serial.println("Zrzut (MAVLink): start, czekam na HEARTBEAT z FC na UART4...");
}

void loop() {
  static mavlink_message_t msg;
  static mavlink_status_t status;
  unsigned long teraz;

  // 1. odbior bajtow z FC
  while (Serial1.available()) {
    uint8_t c = Serial1.read();
    if (mavlink_parse_char(MAVLINK_COMM_0, c, &msg, &status)) {
      obsluzWiadomosc(msg);
    }
  }
  teraz = millis();

  // 2. kontrola lacza
  if (lacze && teraz - czasHeartbeat > TIMEOUT_HEARTBEAT_MS) {
    lacze = false;
    dronUzbrojony = false;
    przycisk = NIEZNANY;
    Serial.println("BRAK LACZA z FC (brak HEARTBEAT) - zrzut zablokowany");
  }
  if (lacze && przycisk != NIEZNANY && teraz - czasRc > TIMEOUT_RC_MS) {
    przycisk = NIEZNANY;
    Serial.println("Brak RC_CHANNELS z FC - zrzut zablokowany do powrotu danych");
  }

  // 3. prosby o dane (ponawiane, dopoki dane nie plyna)
  if (lacze && teraz - czasProsby >= ODSTEP_PROSB_MS &&
      (czasRc == 0 || teraz - czasRc > TIMEOUT_RC_MS ||
       czasPozycji == 0 || teraz - czasPozycji > TIMEOUT_POZYCJI_MS)) {
    poprosOWiadomosc(MAVLINK_MSG_ID_RC_CHANNELS, RC_HZ);
    poprosOWiadomosc(MAVLINK_MSG_ID_GLOBAL_POSITION_INT, POZYCJA_HZ);
    czasProsby = teraz;
  }

  // 4. wlasny HEARTBEAT co 1 s
  if (teraz - czasMojegoHeartbeat >= 1000) {
    wyslijHeartbeat();
    czasMojegoHeartbeat = teraz;
  }

  // 5. automatyczny powrot serwa
  if (otwarte && CZAS_OTWARCIA_MS > 0 && teraz - czasOtwarcia >= CZAS_OTWARCIA_MS) {
    zamknij("auto");
  }

  // 6. dioda
  if (!lacze) dioda((teraz / 250) % 2);
  else        dioda(przycisk != WCISNIETY);

  obsluzSerial();
  delay(1);
}
