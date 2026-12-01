# Vorhangsteuerung – Dokumentation

Nov 29, 2026 · @Michi

## Überblick

Ein ESP32 steuert zwei Vorhangmotoren (links, rechts) über vier Relais und schaltet zusätzlich Fritz!DECT-Steckdosen über die Fritz!Box. Bedient wird er über vier Wandtaster, über Alexa und über eine Weboberfläche unter `http://<IP>/`.

- **Vorhang:** pro Seite ein Ein-Relais und ein Richtungsrelais, Auto-Stopp nach 60 s.
- **Fritz!Box-Geräte:** Schalten und Abfragen per TR-064 (`X_AVM-DE_Homeauto`), Alexa-Anbindung über fauxmoESP (Hue-Emulation).
- **Weboberfläche:** Vorhang, Geräte, Fritz!Box-Status, Log und Firmware-Update auf einer Seite.
- **Bluetooth LE:** vorhanden, aber abgeschaltet (`USE_BLE 0`), weil die Weboberfläche damit nicht stabil lief.

## Hardware und Pinbelegung

Basis ist ein klassischer ESP32 mit 8-fach-Relaisboard ([Werner Rothschopf](https://werner.rothschopf.net/microcontroller/202208_esp32_relay_x8_en.htm)). Relais schalten bei HIGH, das Richtungsrelais steht bei HIGH auf „Auf“.

| GPIO | Funktion | Bemerkung |
| --- | --- | --- |
| 32 | Relais 1 – Links Ein | Motor links an/aus |
| 33 | Relais 2 – Links Richtung | HIGH = Auf, LOW = Ab |
| 25 | Relais 3 – Rechts Ein | Motor rechts an/aus |
| 26 | Relais 4 – Rechts Richtung | HIGH = Auf, LOW = Ab |
| 23 | Status-LED | blinkt im 1-s-Takt |
| 22 | Taster Links Auf | PinButton |
| 21 | Taster Links Ab | PinButton |
| 19 | Taster Rechts Auf | PinButton |
| 18 | Taster Rechts Ab | PinButton |

Das Richtungsrelais wird nur stromlos geschaltet: erst Ein-Relais aus, 50 ms Pause, dann Richtung. Bei Richtungswechsel während der Fahrt wartet die Steuerung 500 ms, bis der Motor ausgelaufen ist.

## Software und Konfiguration

Der Sketch besteht aus zwei Dateien im Ordner `Vorhang/` und wird mit ESP32-Core 3.3.x in der Arduino IDE gebaut.

| Datei | Inhalt |
| --- | --- |
| `Vorhang.ino` | gesamte Logik |
| `index_html.h` | Weboberfläche (HTML/JS, Icons als Base64). Liegt separat, weil der Arduino-Präprozessor JS-`function` in der .ino für C-Funktionen hält. |
| icon\_png.h | Vorhang-Icon 192/512 px für den Android-Startbildschirm |
| tr064\_local.h / tr064\_local.cpp | Lokale Kopie der TR064-Bibliothek 1.2.2 (MIT), erweitert um lastError für den Fehlergrund im Log; Änderungen mit // VORHANG markiert |

**Bibliotheken:** ESPAsyncWebServer (ESP32Async), AsyncTCP, fauxmoESP, PinButton. TR-064 liegt als lokale Kopie im Sketch. `Update.h`, `WiFi.h` und BLE sind im Core enthalten.

**Board-Einstellung:** Partitionsschema mit zwei OTA-Slots, z. B. „Minimal SPIFFS (1.9MB APP with OTA)“.

**Konstanten am Anfang von `Vorhang.ino`:**

| Konstante | Wert | Bedeutung |
| --- | --- | --- |
| `USE_BLE` | 0 | Bluetooth LE an (1) / aus (0) |
| `SSID`, `PASSWORD` | – | WLAN-Zugang |
| `USER`, `USER_PASSWORD`, `FRITZBOX_IP` | – | Fritz!Box-Benutzer für TR-064 |
| `MOTOR_MAX_MS` | 60000 | Auto-Stopp je Motor |
| `RELAIS_PAUSE_MS` / `REVERSE_PAUSE_MS` | 50 / 500 | Pausen beim Schalten / Richtungswechsel |
| `ALEXA_DEBOUNCE_MS` | 2000 | Sperre gegen doppelte Alexa-Befehle, pro Gerät |
| `POLL_INTERVAL_MS` | 30000 | Abstand der zyklischen Geräteabfrage |
| `RESTART_HOUR` | 4 | täglicher Neustart um 4:00 Uhr (NTP), -1 = aus |
| `LOG_LINES` | 60 | Zeilen im Log-Ringpuffer |
| WDT\_TIMEOUT\_MS | 60000 | Watchdog: loop() hängt länger → Neustart |
| HEAP\_MIN | 20000 | freier Heap in Byte darunter → Neustart |
| WIFI\_LOST\_MAX\_MS | 120000 | so lange ohne WLAN → Neustart |
| FRITZ\_ERR\_REINIT | 3 | Fritz!Box-Fehler in Folge → TR-064 neu initialisieren |

**Geräteliste `unit[]`:** Index 0 ist der Vorhang (Dummy-AIN), ab Index 1 folgen die Fritz!DECT-Geräte mit AIN und Alexa-Namen (Computer, Sound, Projektor, Poollicht, Pool, Garten, Robby, Test). Die Reihenfolge ist zugleich die Alexa-Geräte-ID.

## Bedienung

Alle Wege landen in denselben Text-Kommandos und werden mit Quelle im Log vermerkt (Taster, Alexa, Web, BLE).

**Wandtaster** arbeiten als Umschalter: steht der Motor, fährt er in die Richtung des Tasters; läuft er, stoppt er.

**Alexa** („Alexa, Vorhang an/aus“, „Alexa, Computer an“):

- Vorhang *an* = beide Seiten fahren ab, *aus* = beide fahren auf. Läuft der Vorhang, stoppt jeder Vorhang-Befehl ihn nur; erst der nächste Befehl fährt wieder. So lässt er sich auf halber Höhe anhalten. Befehle innerhalb von 2 s nach dem letzten werden verworfen.
- Andere Geräte werden über die Fritz!Box geschaltet; der Zustand wird an Alexa zurückgemeldet.
- Nach Änderungen am Webserver ggf. „Alexa, suche Geräte“.

**Weboberfläche** `http://<IP>/`, von oben nach unten:

1. Micha's Vorhang: Verbindungs-Daumen und vier Tasten mit Icons, links (rot) Öffnen/Schließen für den linken Vorhang, rechts (blau) für den rechten. Jede Taste stoppt einen laufenden Motor. Die Taste der aktuellen Fahrtrichtung blinkt grün, darunter steht „fährt auf · 7 s“ oder „steht“.
2. Fritz!Box: Verbindungsstatus, Zähler OK/Fehler, Knopf „Verbindungstest“
3. Geräte: Ein/Aus je Gerät mit Zustand, Leistung, Temperatur, DECT-Erreichbarkeit, Antwortzeit. „Ein“ ist grün, wenn das Gerät an ist, „Aus“ orange, wenn es aus ist. Während ein Schaltbefehl läuft, blinkt der gedrückte Knopf orange und darunter steht „schaltet EIN/AUS …“
4. Log: letzte 60 Einträge, „Log leeren“
5. Firmware-Update

**Verbindungs-Daumen** (Abfrage alle 3 s, Timeout 4 s):

| Daumen | Bedeutung |
| --- | --- |
| grün, nach oben | ESP erreichbar, Fritz!Box antwortet |
| gelborange, nach unten | ESP erreichbar, Fritz!Box antwortet nicht |
| rot, nach unten | ESP nicht erreichbar |

**Startbildschirm (Android):** In Chrome ⋮ → „Zum Startbildschirm hinzufügen“. Die Seite liefert Manifest und Vorhang-Icon (192/512 px) mit; sie öffnet sich dann ohne Adressleiste. Eine alte Verknüpfung vorher löschen.

**Kommandos** (Web `/cmd?c=…`, BLE):

| Kommando | Wirkung |
| --- | --- |
| `Links_Auf`, `Links_Ab`, `Rechts_Auf`, `Rechts_Ab` | Umschalten wie Taster |
| `Links_Stop`, `Rechts_Stop` | Seite stoppen |
| `Alle_Auf`, `Alle_Ab` | beide Seiten fahren (wie Alexa) |
| `Stop`, `Reset` | beide Seiten stoppen |
| `Test` | alle Geräte bei der Fritz!Box abfragen |
| `Restart` | ESP neu starten |

## Fritz!Box-Anbindung und Log

Die Verbindung zur Fritz!Box wird laufend geprüft: alle 30 s wird reihum ein Gerät mit `GetSpecificDeviceInfos` abgefragt, jedes Gerät also etwa alle 4 Minuten.

- **Schalten:** `SetSwitch`. Bei Erfolg gilt der neue Zustand sofort; 3 s lang hat er Vorrang vor Antworten der Fritz!Box, die oft noch den alten Zustand melden. Nach 3,5 s folgt eine Kontrollabfrage, die nur bei Abweichung ins Log schreibt.
- **Abfrage liefert:** DECT-Erreichbarkeit (`NewPresent`), Schaltzustand, Leistung in W, Temperatur in °C und die Antwortzeit in ms.
- **Als Fehler zählt** keine Antwort oder eine leere Antwort.
- **Beim Start** wird jedes Gerät einmal abgefragt und protokolliert.

**Was ins Log geht:** Manuelle Tests und Schaltbefehle immer. Fehlgeschlagene Anfragen immer, mit Grund. Erfolgreiche zyklische Abfragen nur bei Änderungen: Verbindung verloren oder wieder da, DECT-Gerät nicht erreichbar, Schaltzustand geändert.

Das Log ist ein Ringpuffer mit 60 Zeilen im RAM. Zeitstempel kommen per NTP (Fritz!Box, Fallback pool.ntp.org), vor der Synchronisation steht die Laufzeit in Sekunden. Ausgegeben wird auf Serial (115200 Baud) und im Web. Nach einem Neustart ist das Log leer; die erste Zeile nennt Firmware-Datum, IP, RSSI und den Reset-Grund.

**Fehlergründe im Log** (z. B. `Computer: Abfrage FEHLER (5012 ms): Verbindung: read Timeout (-11)`). Die Zähler „Fehler“ in der Fritz!Box-Zeile und je Gerät laufen seit dem letzten Neustart.

| Eintrag | Bedeutung |
| --- | --- |
| `Verbindung: read Timeout (-11)` | Fritz!Box hat nicht rechtzeitig geantwortet |
| `Verbindung: connection refused (-1)` | Port 49000 nicht erreichbar, TR-064 prüfen |
| `SOAP 606 keine Berechtigung` | Benutzer ohne Recht „Smart Home“ |
| `SOAP 714 Eintrag nicht gefunden (AIN?)` | AIN falsch oder Gerät nicht mehr angelegt |
| `SOAP 820 interner Fehler` | Fehler in der Fritz!Box, Ereignisse dort ansehen |
| `Anmeldung fehlgeschlagen (kein Nonce/Realm)` | Anmeldung abgelehnt oder gesperrt |
| `HTTP 401`, `HTTP 503` … | andere HTTP-Antwort |
| `Dienst unbekannt (TR-064 nicht initialisiert)` | `init()` fehlgeschlagen |
| `WLAN getrennt` | ESP hatte kein WLAN |
| `leere Antwort` / `Antwort nicht lesbar` | Antwort ohne Gerätedaten |

## Firmware-Update (OTA)

Das Update läuft über die eigene Webseite ohne ESP2SOTA, über `Update.h` auf dem Webserver.

1. In der Arduino IDE **Sketch → Kompilierte Binärdatei exportieren**.
2. Auf der Webseite unter „Firmware-Update“ die `.bin` wählen und „Update starten“.
3. Die Seite ruft zuerst `/otaprep` auf: Motoren aus, Alexa (fauxmo) aus, BLE aus, WLAN ohne Modem-Sleep.
4. Upload mit Fortschrittsbalken nach `/update`.
5. Danach startet der ESP neu; die Seite wartet und zeigt „Wieder online – Firmware: \<Build-Datum>“.

**Sicherungen:**

- Der ESP startet nach Erfolg, Fehler und Abbruch neu, damit Alexa und BLE wieder laufen.
- 20 s ohne Daten beenden den Upload.
- Nach erfolgreichem Update steht im Log „OTA: Neustart nach Update erfolgreich“ (Merker in `RTC_NOINIT`).

Die erste Version mit dieser Seite muss per USB oder über die alte Methode aufgespielt werden.

## Web-API

Alle Endpunkte laufen auf Port 80. Was dort nicht registriert ist (z. B. `/description.xml`, `/api/...`), geht an fauxmo für Alexa.

| Pfad | Methode | Parameter | Antwort / Wirkung |
| --- | --- | --- | --- |
| `/` | GET | – | Weboberfläche |
| `/status` | GET | – | JSON: IP, RSSI, freier Heap (kB), Laufzeit, Uhrzeit, Firmware, Fritz!Box-Status, Motoren, Geräte (Feld pend: -1 = nichts, 0/1 = Schaltbefehl unterwegs) |
| `/log` | GET | – | Log als Text, älteste Zeile zuerst |
| `/logclear` | GET | – | Log leeren |
| `/cmd` | GET | `c` = Kommando | Kommando ausführen (siehe Bedienung) |
| `/dev` | GET | `id` = 1…8, `s` = 0/1 | Fritz!Box-Gerät aus/ein |
| `/refresh` | GET | – | Verbindungstest, alle Geräte abfragen |
| `/otaprep` | GET | – | OTA vorbereiten |
| `/update` | POST | Datei (multipart) | Firmware flashen |
| /manifest.json | GET | – | Web-App-Manifest für den Startbildschirm |
| /icon192.png, /icon512.png | GET | – | Vorhang-Icon |

## Interner Aufbau

Alles Blockierende läuft in `loop()`. Alexa-, Web- und BLE-Callbacks legen nur Aufträge in eine FreeRTOS-Queue (16 Einträge), weil sie in fremden Tasks laufen (AsyncTCP, BT) und dort weder Relais-Pausen noch TR-064-Aufrufe vertragen.

| Auftrag | Quelle | Ausführung in `loop()` |
| --- | --- | --- |
| `JOB_CURTAIN` | Alexa „Vorhang“ | `Alle_Ab` / `Alle_Auf` |
| `JOB_SWITCH` | Alexa, Web | `SetSwitch` + Rückmeldung |
| `JOB_INFO` | Start, Poll, Verbindungstest | `GetSpecificDeviceInfos` |
| `JOB_CMD` | Web, BLE | `Aktion()` mit Text-Kommando |

**Ablauf pro `loop()`-Durchlauf:** OTA-Vorbereitung prüfen, Taster lesen, `fauxmo.handle()`, Taster auswerten, OTA-Modus (dann Abbruch des Durchlaufs), einen Auftrag abarbeiten, Motor-Timeout prüfen, Poll anstoßen, LED. Ganz am Anfang laufen Watchdog-Reset und Selbstüberwachung (checkHealth).

**Sicherheitsfunktionen:**

- Relais-Pins werden als Erstes in `setup()` auf LOW gesetzt, noch vor dem WLAN-Aufbau.
- Auto-Stopp je Seite nach 60 s Fahrt. Die Prüfung liest ein frisches `millis()`; mit einem vorher gelesenen Wert lief die Differenz über und stoppte den Motor sofort.
- WLAN-Verlust (z. B. Fritz!Box-Neustart): kein sofortiger Neustart, der WiFi-Stack verbindet selbst wieder. Danach meldet der ESP fauxmo (Alexa-Multicast) und TR-064 neu an. Erst nach 2 min ohne WLAN folgt ein Neustart.
- Fritz!Box antwortet 3-mal in Folge nicht: TR-064 wird mit connection.init() neu initialisiert. Task-Watchdog: läuft loop() 60 s nicht durch, startet der ESP neu. Freier Heap unter 20 kB: kontrollierter Neustart. Täglicher Neustart um 4:00 Uhr als letzte Reserve. Alle Neustarts nur bei stehendem Vorhang (außer Watchdog), mit Grund im Log.
- Das Log ist per Mutex geschützt, weil es aus `loop()` und dem AsyncTCP-Task beschrieben wird.

## Bluetooth LE und App (abgeschaltet)

BLE ist im Code fertig, aber mit `USE_BLE 0` aus dem Build genommen: mit BLE war die Weboberfläche nach dem Flashen nicht mehr erreichbar. Wahrscheinliche Ursache ist der RAM-Bedarf des Bluedroid-Stacks (über 100 kB) zusammen mit Webserver, fauxmo und TR-064. Nächster Versuch wäre NimBLE-Arduino.

**ESP-Seite (Nordic UART Service):**

| Characteristic | UUID | Richtung |
| --- | --- | --- |
| Service | `6E400001-B5A3-F393-E0A9-E50E24DCCA9E` | – |
| RX | `6E400002-…` | App schreibt Kommandos (`Links_Auf\n` …) |
| TX | `6E400003-…` | ESP antwortet per Notify, max. 20 Byte |

Trennzeichen zwischen Kommandos: `\n`, `\r` oder `\0`. Die Antwort ist das Kommando selbst, bei `Reset` die IP, sonst „Falsches Kommando“.

**App `Vorhang_BLE.aia` (App Inventor, Erweiterung `edu.mit.appinventor.ble`):**

- Sucht mit `ScanForService` nach dem UART-Service und verbindet erst, wenn die MAC in der Geräteliste steht. `ConnectWithAddress` funktioniert nur mit vorher gescannten Geräten.
- Der Timer (5 s) verbindet bei Trennung neu und bricht eine Suche nach 20 s ab.
- Designer: `NullTerminateStrings = False`, `NoLocationNeeded = True`.
- Ab Android 12 braucht die App die Berechtigung „Geräte in der Nähe“.

## Fehlersuche

| Symptom | Ursache / Abhilfe |
| --- | --- |
| Seite zeigt „Not found“ | Alte Firmware läuft. `/status` prüfen; neue Firmware per USB flashen. |
| Seite nicht erreichbar | Serielle Ausgabe (115200) ab Reset ansehen: Boot-Schleife, `Guru Meditation`? BLE ausgeschaltet lassen. |
| Relais klacken kurz und fallen ab | Motor-Timeout mit veraltetem `millis()`. Behoben; im Log stand „Auto-Stopp nach 60 s“. |
| OTA bleibt bei wenigen Prozent hängen | Bluetooth und WLAN teilen sich das Funkmodul. Mit `USE_BLE 0` und `/otaprep` behoben. |
| Kompilierfehler `'function' does not name a type` | HTML stand in der .ino. Es muss in `index_html.h` liegen. |
| Alexa schaltet nicht mehr | „Alexa, suche Geräte“. fauxmo läuft auf Port 80 im gemeinsamen Webserver. |
| Gerät „DECT nicht erreichbar“ | Steckdose außer Funkreichweite oder stromlos; die Fritz!Box selbst antwortet. |
| Fritz!Box „Keine Verbindung“ | Benutzer/Passwort, TR-064 in der Fritz!Box aktiviert, IP prüfen. |
| Warnung „Mehrere Bibliotheken für WiFi.h“ | Harmlos. `~/Arduino/libraries/WiFi` (alte Shield-Library) kann gelöscht werden. |
| Geräte-Knopf zeigt den Zustand erst verzögert oder nach zweitem Klick | Die Fritz!Box meldete nach SetSwitch noch den alten Zustand. Behoben: Befehl gilt 3 s, Kontrollabfrage nach 3,5 s, Knopf blinkt während des Schaltens. |
| Nach Fritz!Box- oder Echo-Neustart | Erholt sich selbst. Im Log stehen „WLAN wieder verbunden …“ bzw. „TR-064 neu initialisieren“. Alexa findet die Geräte wieder; sonst „Alexa, suche Geräte“. |
