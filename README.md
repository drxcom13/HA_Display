# HA_Display

Wyświetlacz na biurko z Home Assistant na **LilyGo T5 4.7" e-paper (ESP32-S3, 960×540, dotyk GT911)**.

![Ekran 1](docs/preview.png)
![Ekran 2](docs/preview_tiles.png)

## Struktura projektu

```
HA_Display/
├── platformio.ini          konfiguracja PlatformIO (build w C:/pio-build/ha_display)
├── boards/T5-ePaper-S3.json definicja płytki
├── src/
│   ├── main.cpp            firmware
│   ├── plsans.h, plsans_bold.h, plclock.h   fonty z polskimi znakami
│   ├── secrets.h           WiFi + token HA (nie trafia do gita)
│   └── secrets.example.h   wzór secrets.h
├── lib/LilyGo-EPD47/       sterownik ekranu z repo LilyGo-EPD47 (gałąź esp32s3) + zlib, licencja GPL-3.0
├── scripts/fontconvert_pil.py   generator fontów (Pillow)
├── docs/                   podglądy ekranów
└── CLAUDE.md               opis projektu dla Claude Code
```

Biblioteki SensorLib (dotyk) i ArduinoJson pobiera PlatformIO z `lib_deps`.

## Budowanie

1. VS Code z rozszerzeniem **PlatformIO IDE**: Plik → Otwórz folder → `HA_Display`.
2. Uzupełnij `src/secrets.h` (wzór w `src/secrets.example.h`).
3. Skompiluj (✔), wgraj (→) i otwórz monitor portu szeregowego (wtyczka).

## Konfiguracja

**Ekran (960×540):** duży zegar z NTP, dzień tygodnia i data po polsku, linia pogody, 3 najbliższe wydarzenia i linia statusu.
Raz na godzinę (o pełnej godzinie) ekran jest odświeżany w całości, żeby usunąć ghosting. Poza tym odświeżane są tylko te pola, które się zmieniły.

**Home Assistant (http://192.168.1.10:8123):**

| Encja | Źródło |
|---|---|
| `input_text.desk_calendar_line_1..3` | automatyzacja *EPD: aktualizuj linie wyświetlacza* (calendar.get_events z `calendar.xmain` – Kalendarz Google przez Remote Calendar / iCal, 14 dni) |
| `input_text.desk_weather_line` | ta sama automatyzacja, Met.no `weather.forecast_homeonpc` |
| `sensor.desk_clock_line` | pomocnik szablonowy; firmware używa go tylko, dopóki nie zsynchronizuje czasu z NTP |

Automatyzacje w HA:
- *EPD: aktualizuj linie wyświetlacza*: przy starcie HA i co 15 min.
- *EPD: odśwież kalendarz co 15 min*: Remote Calendar domyślnie pobiera dane co 24 h.

Firmware odpytuje HA co 5 min. Przy błędzie zostawia ostatnie poprawne dane, a błąd pokazuje w linii statusu.

**Pierwsze uruchomienie:** w `src/secrets.h` uzupełnij WiFi i token HA (Profil → Bezpieczeństwo → Tokeny o długim czasie życia).

**Fonty z polskimi znakami:** `plsans.h` (DejaVu Sans 13 pt), `plsans_bold.h` (DejaVu Sans Bold 16 pt), `plclock.h` (DejaVu Sans Bold 60 pt, tylko cyfry i dwukropek).
Są wygenerowane skryptem `scripts/fontconvert_pil.py`, który wymaga tylko Pillow, np.:
```
python scripts/fontconvert_pil.py PlSans 13 DejaVuSans.ttf --compress > src/plsans.h
```
Zakresy znaków: ASCII, Latin-1, Latin Extended-A (ą ę ł ś ć ń ź ż), cudzysłowy, myślniki, „…” i €.


### Utrata połączenia z siecią lub z Home Assistant

| Sytuacja | Zachowanie |
|---|---|
| Zrywa się WiFi | Ponowne łączenie co 30 s, bez blokowania zegara. Na ekranie zostają ostatnie dane, status pokazuje „Brak WiFi od X min · dane HH:MM”. Po **30 min** bez WiFi płytka sama się restartuje. |
| HA nie odpowiada | Po pierwszym nieudanym zapytaniu pozostałe są pomijane. Kolejne próby po 1, 2, potem co 5 min. Status pokazuje „Błąd HA: brak połączenia z HA od X min · dane z HH:MM”. Przy następnej próbie adres `.local` jest szukany od nowa przez mDNS. |
| Zły lub wygasły token | Status pokazuje „HA: HTTP 401 od X min”. Reszta zapytań w tej rundzie jest pomijana. |
| Dane nieaktualne | Dane starsze niż **1 h** albo z poprzedniego dnia są rysowane na szaro, a nagłówek zmienia się na „Najbliższe wydarzenia (nieaktualne)”. |
| Restart bez sieci | Ostatnie dane są zapisane we flashu (NVS) i wyświetlane po starcie na szaro, aż przyjdą świeże. Bez NTP zegar pokazuje „--:--”. |
| Zawieszenie programu | Watchdog restartuje płytkę, jeśli pętla główna nie odezwie się przez 120 s. |
| Zegar | Po synchronizacji z NTP chodzi na wewnętrznym zegarze ESP32 także bez sieci i sam się koryguje po powrocie sieci. |
| Sieć lub HA wraca | Dane odświeżają się przy najbliższej próbie, maks. po 5 min. |

Dane z HA są podmieniane tylko wtedy, gdy uda się pobrać wszystkie 4 encje, więc na ekranie nie miesza się stara i nowa wersja.
Parametry (`STALE_AFTER_S`, `WIFI_RESTART_AFTER_MS`, `RETRY_INTERVALS_MS`, `WDT_TIMEOUT_S`) są na początku `src/main.cpp`.

**Poprawki (zrobione):**
- [x] Stare dane oznaczane jako nieaktualne (szary kolor i wiek danych w statusie).
- [x] Brak blokowania zegara: pomijanie zapytań po pierwszym błędzie, wydłużane odstępy między próbami, nieblokujące ponowne łączenie z WiFi.
- [x] Ostatnie dane zapisywane we flashu (NVS) i pokazywane po restarcie.
- [x] Restart po 30 min bez WiFi oraz watchdog.

### Bateria

- Napięcie jest mierzone co minutę na GPIO14 (dzielnik 1:2, na czas pomiaru włączane jest zasilanie ekranu POWER_EN) i uśredniane. Procent wynika z krzywej rozładowania ogniwa Li-ion: 4,20 V = 100%, 3,70 V ≈ 28%, 3,30 V = 0%.
- **Na ekranie:** procent i ikona baterii w prawym górnym rogu, na obu ekranach. Wskaźnik odświeża się dopiero przy zmianie o co najmniej 2%, żeby e-papier nie migał.
- **Słaba bateria (≤15%, `BATT_LOW_PCT`):** procent jest pogrubiony, a linia statusu zaczyna się od „Słaba bateria!”.
- **Home Assistant:** co 5 min urządzenie wysyła encję `sensor.ha_display_battery` (procent, `device_class: battery`, atrybut `voltage`). Encja istnieje, dopóki wyświetlacz ją wysyła. Po restarcie HA pojawi się ponownie po najbliższym raporcie.
- Przy zasilaniu z USB odczyt pokazuje napięcie ładowania, czyli zwykle 95–100%.

### Dwa ekrany i sterowanie (dotyk)

Ekrany przełącza się ikoną w prawym górnym rogu:
- **Ekran 1 – informacje:** zegar, data, pogoda, wydarzenia i status. Ikona z czterema kwadratami przenosi na ekran 2. Stuknięcie w dowolne inne miejsce pobiera od razu dane z HA i odświeża cały ekran.
- **Ekran 2 – sterowanie:** kafelki 4×3 (maks. 12, każdy 216×134 px), a ikona kalendarza wraca na ekran 1. Stuknięcie poza kafelkami odświeża ich stany.
  - Nazwa kafelka jest pisana zwykłą czcionką, a dłuższa przechodzi do drugiej linii. Kafelek włączony ma szare tło, grubą ramkę i pogrubiony napis **ON**. Wyłączony ma cienką ramkę i zwykły napis OFF.
  - Gdy stanu nie da się odczytać, tekst jest szary, a kafelek pokazuje ostatni znany stan albo „niedostępne”.
  - Stany są odczytywane przy wejściu na ekran 2 i potem co 5 s (`TILE_POLL_MS`). Po przełączeniu ekran zmienia się od razu, a po 1,5 s stan jest potwierdzany odczytem z HA.
  - Bez dotyku przez 60 s (`SCREEN2_TIMEOUT_MS`) wyświetlacz wraca na ekran 1.

**Rodzaje kafelków:**
- **Przełącznik (TOGGLE):** światło, gniazdko, wentylator, `input_boolean`. Stuknięcie przełącza encję (`homeassistant.toggle`), a stan pokazują napisy ON i OFF.
- **Roleta (COVER):** u dołu kafelka jest pasek z trzema przyciskami: ▲ otwórz, ■ stop, ▼ zamknij (`cover.open_cover` / `stop_cover` / `close_cover`). Nad paskiem widać stan: „otwarta 60%”, „zamknięta”, „zamyka się...”. Stuknięcie wyżej, w nazwę, nic nie robi, żeby nie poruszyć rolety przypadkiem.
- **Grupy (TOGGLE_GROUP, COVER_GROUP):** sterują encją grupy z HA, np. pomocnikiem „Grupa → Roleta”, który zbiera kilka rolet. Żeby było je widać na pierwszy rzut oka, grupy mają **czarny nagłówek z białą nazwą i grubą ramkę 6 px**. Pojedyncze urządzenia mają zwykłą nazwę i cienką ramkę 2 px. W nagłówku grupy mieści się ok. 188 px tekstu („Rolety parter” tak, „Wszystkie rolety” zostanie skrócone).

**Kafelki konfiguruje się w tablicy `TILE_CFG`** na początku `src/main.cpp`, jedna linia na kafelek, w kolejności wyświetlania (maks. 12):
```cpp
static const TileCfg TILE_CFG[] = {
    TOGGLE("light.light_garage_entrance_sonoff_light", "Światło garaż"),
    TOGGLE("light.light_main_entrance_sonoff_light", "Światło wejścia"),
    COVER_GROUP("cover.rolety_dol", "Rolety dół"),              // roleta_1, 2, 3, 4, 6
    COVER_GROUP("cover.rolety_gora", "Rolety góra"),            // roleta_7 .. 12
    COVER_GROUP("cover.rolety_wszystkie", "Wszystkie"),         // roleta_1 .. 13
    // COVER("cover.roleta_4", "Salon Las"),
};
```
Grupę rolet tworzy się w HA: Ustawienia → Urządzenia i usługi → Pomocnicy → Utwórz pomocnika → Grupa → **Grupa rolet**.

**Rolety w HA:** `cover.roleta_1` … `cover.roleta_13` (nazwy z dashboardu: 1 Gabinet 1, 2 Gabinet 2, 3 Kuchnia, 4 Salon Las, 5 Salon Taras Drzwi, 6 Salon Taras, 7 Pokój nad garażem, 8 Pokój zabaw, 9 Pokój Zuzi, 10 Pokój Hani, 11 Sypialnia 1, 12 Sypialnia 2, 13 Kotłownia). Grupy: `cover.rolety_dol` (1, 2, 3, 4, 6), `cover.rolety_gora` (7–12), `cover.rolety_wszystkie` (1–13). Rolety nie podają pozycji, więc kafelek pokazuje tylko „otwarta” albo „zamknięta”. Nie używaj encji `cover.roleta_N_modbus`, bo nie obsługują stopu.

Jeśli kontroler dotyku nie zostanie wykryty, ikona się nie rysuje i dostępny jest tylko ekran 1.

## Do zrobienia

- [x] **Kafelki rolet** (▲ ■ ▼, pozycja w %, wyróżnione grupy), grupy dół / góra / wszystkie jako pomocnicy w HA. Do sprawdzenia na płytce.
- [ ] **Automatyzacje rolet** w HA, np. według pory dnia lub słońca.
- [ ] **Podgląd zużycia energii:** zużycie, produkcja i bilans energii na wyświetlaczu (np. osobny ekran z danymi z sensorów energii w HA).
- [ ] **Tryb uśpienia** (deep sleep, budzenie dotykiem lub co kilka minut) dla dłuższej pracy na baterii.
