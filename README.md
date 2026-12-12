# HA_Display

Wyświetlacz na biurko z Home Assistant na **LilyGo T5 4.7" e-paper (ESP32-S3, 960×540, dotyk GT911)**.

| Info | Sterowanie |
|---|---|
| ![Info](docs/preview.png) | ![Sterowanie](docs/preview_tiles.png) |
| **Rolety** | **Energia** |
| ![Rolety](docs/preview_covers.png) | ![Energia](docs/preview_energy.png) |

## Struktura projektu

```
HA_Display/
├── platformio.ini          konfiguracja PlatformIO (build w C:/pio-build/ha_display)
├── boards/T5-ePaper-S3.json definicja płytki
├── src/
│   ├── main.cpp            firmware
│   ├── plsans.h, plsans_bold.h   fonty z polskimi znakami
│   ├── secrets.h           WiFi + token HA (nie trafia do gita)
│   └── secrets.example.h   wzór secrets.h
├── lib/LilyGo-EPD47/       sterownik ekranu z repo LilyGo-EPD47 (gałąź esp32s3) + zlib, licencja GPL-3.0
├── scripts/fontconvert_pil.py   generator fontów (Pillow)
├── scripts/screenshot.py   zrzuty ekranów z płytki do docs/ (przez USB)
├── docs/                   podglądy ekranów
└── CLAUDE.md               opis projektu dla Claude Code
```

Biblioteki SensorLib (dotyk) i ArduinoJson pobiera PlatformIO z `lib_deps`.

## Budowanie

1. VS Code z rozszerzeniem **PlatformIO IDE**: Plik → Otwórz folder → `HA_Display`.
2. Uzupełnij `src/secrets.h` (wzór w `src/secrets.example.h`).
3. Skompiluj (✔), wgraj (→) i otwórz monitor portu szeregowego (wtyczka).

## Konfiguracja

**Ekran główny (960×540):** duży dzień tygodnia i data po polsku (czas z NTP), linia pogody, 3 najbliższe wydarzenia i linia statusu z baterią. Przy prawej krawędzi są ikony nawigacji.
Raz na godzinę (o pełnej godzinie) ekran jest odświeżany w całości, żeby usunąć ghosting. Poza tym odświeżane są tylko te pola, które się zmieniły.

**Home Assistant (http://192.168.1.10:8123):**

| Encja | Źródło |
|---|---|
| `input_text.desk_calendar_line_1..3` | automatyzacja *EPD: aktualizuj linie wyświetlacza* (calendar.get_events z `calendar.xmain` – Kalendarz Google przez Remote Calendar / iCal, 14 dni) |
| `input_text.desk_weather_line` | ta sama automatyzacja, Met.no `weather.forecast_homeonpc` |
| `sensor.desk_clock_line` | pomocnik szablonowy; firmware bierze z niego dzień i datę tylko, dopóki nie zsynchronizuje czasu z NTP |

Automatyzacje w HA:
- *EPD: aktualizuj linie wyświetlacza*: przy starcie HA i co 15 min.
- *EPD: odśwież kalendarz co 15 min*: Remote Calendar domyślnie pobiera dane co 24 h.

Firmware odpytuje HA co 5 min. Przy błędzie zostawia ostatnie poprawne dane, a błąd pokazuje w linii statusu.

**Pierwsze uruchomienie:** w `src/secrets.h` uzupełnij WiFi i token HA (Profil → Bezpieczeństwo → Tokeny o długim czasie życia).

**Fonty z polskimi znakami:** `plsans.h` (DejaVu Sans 13 pt) i `plsans_bold.h` (DejaVu Sans Bold 16 pt). Duże napisy (dzień, data, wartości energii) to te same fonty rysowane 2× większe (`fbTextScaled`).
Są wygenerowane skryptem `scripts/fontconvert_pil.py`, który wymaga tylko Pillow, np.:
```
python scripts/fontconvert_pil.py PlSans 13 DejaVuSans.ttf --compress > src/plsans.h
```
Zakresy znaków: ASCII, Latin-1, Latin Extended-A (ą ę ł ś ć ń ź ż), cudzysłowy, myślniki, „…” i €.


### Utrata połączenia z siecią lub z Home Assistant

| Sytuacja | Zachowanie |
|---|---|
| Zrywa się WiFi | Nieudana próba połączenia trwa maks. 15 s, kolejna po 30 s (na baterii przy następnym pobraniu danych). Na ekranie zostają ostatnie dane, status pokazuje „Brak WiFi od X min · dane HH:MM”. Po **30 min** bez WiFi płytka sama się restartuje. |
| HA nie odpowiada | Po pierwszym nieudanym zapytaniu pozostałe są pomijane. Kolejne próby po 1, 2, potem co 5 min. Status pokazuje „Błąd HA: brak połączenia z HA od X min · dane z HH:MM”. Przy następnej próbie adres `.local` jest szukany od nowa przez mDNS. |
| Zły lub wygasły token | Status pokazuje „HA: HTTP 401 od X min”. Reszta zapytań w tej rundzie jest pomijana. |
| Dane nieaktualne | Dane starsze niż **1 h** albo z poprzedniego dnia są rysowane na szaro, a nagłówek zmienia się na „Najbliższe wydarzenia (nieaktualne)”. |
| Restart bez sieci | Ostatnie dane są zapisane we flashu (NVS) i wyświetlane po starcie na szaro, aż przyjdą świeże. Bez NTP dzień i data są puste, aż przyjdzie czas z NTP albo z `sensor.desk_clock_line`. |
| Zawieszenie programu | Watchdog restartuje płytkę, jeśli pętla główna nie odezwie się przez 120 s. |
| Czas | Po synchronizacji z NTP chodzi na wewnętrznym zegarze ESP32 także bez sieci (data zmienia się o północy) i sam się koryguje po powrocie sieci. |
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
- **Na ekranie:** ikona baterii i procent w linii statusu ekranu głównego, zaraz za „sygnał WiFi …”. Wskaźnik odświeża się dopiero przy zmianie o co najmniej 2%, żeby e-papier nie migał.
- **Słaba bateria (≤15%, `BATT_LOW_PCT`):** procent jest pogrubiony, a linia statusu zaczyna się od „Słaba bateria!”.
- **Home Assistant:** razem z każdym pobraniem danych (w uśpieniu co godzinę) urządzenie wysyła encję `sensor.ha_display_battery` (procent, `device_class: battery`, atrybut `voltage`) ze statystyką zasilania – patrz „Oszczędzanie energii”. Encja istnieje, dopóki wyświetlacz ją wysyła. Po restarcie HA pojawi się ponownie po najbliższym raporcie.
- Przy zasilaniu z USB odczyt pokazuje napięcie ładowania, czyli zwykle 95–100%.

### Oszczędzanie energii (bateria 1000 mAh)

Pomiar w HA (2–10.12) pokazał, że przy samym lekkim uśpieniu bateria wystarczała na ok. **11 h** (średnio ok. 90 mA). Dlatego na baterii wyświetlacz przez większość czasu jest w **głębokim uśpieniu** (producent podaje ok. 380 µA), a obraz zostaje na e-papierze bez zasilania:
- **Po minucie bez dotyku na ekranie Info** (`DEEP_SLEEP_IDLE_MS`) płytka zasypia. Linia statusu pokazuje wtedy „Uśpiony, naciśnij przycisk · dane HH:MM”.
- **Co godzinę, o pełnej godzinie** (`DEEP_SLEEP_REFRESH_MIN`, także o północy, więc data zmienia się od razu) płytka budzi się na kilka sekund: łączy się z WiFi, pobiera dane, wysyła raport baterii, przerysowuje tylko zmienione pola i znów zasypia. Co 6 h robi pełne odświeżenie ekranu (ghosting).
- **Przycisk KEY (S4, IO21)** budzi pełną obsługę z dotykiem i wszystkimi ekranami. RST też działa (pełny restart). Dotyk nie budzi płytki, bo pin przerwania GT911 nie jest pinem RTC. BOOT (IO0) nie służy do budzenia.
- **Ochrona baterii:** poniżej 3,30 V (`BATT_CUTOFF_V`) ekran pokazuje „Naładuj baterię”, a płytka śpi i co godzinę sprawdza napięcie. Wraca do pracy od 3,50 V (`BATT_RESUME_V`). Wcześniej bateria rozładowywała się do 2,8–2,9 V.
- **W trakcie pracy:** procesor 80 MHz, WiFi tylko na czas zapytań do HA (ekrany 2–4, 30 s po dotyku, pobranie danych), bez trybu oszczędzania radia (przy -70 dBm gubił pakiety).
- **Z komputerem na USB** (dane, nie sama ładowarka) płytka nie zasypia, żeby działał log i wgrywanie. Polecenia na porcie szeregowym: `ps 1` / `ps 0` / `ps auto` (wymuszenie trybu baterii), `sleep N` (głębokie uśpienie na N s, test). W uśpieniu port USB znika – obudź płytkę przyciskiem KEY albo RST.
- **Raport w HA** (`sensor.ha_display_battery`, przy każdym pobraniu danych): `voltage`, `power_save`, `sleep_pct` (procent czasu w głębokim uśpieniu), `timer_wakes`, `button_wakes`, `last_reset` (powód ostatniego resetu: 1 włączenie, 3 programowy, 4 błąd programu, 9 spadek napięcia).

### Cztery ekrany i sterowanie (dotyk)

Na każdym ekranie przy prawej krawędzi są cztery ikony nawigacji: **domek** (Info), **żarówka** (Sterowanie), **roleta** (Rolety) i **błyskawica** (Energia). Ikona bieżącego ekranu jest odwrócona (biała na czarnym). Strefą dotyku każdej ikony jest cała ćwiartka prawej kolumny. Stuknięcie w ikonę bieżącego ekranu odświeża dane i cały ekran. Treść ekranów kończy się przed kolumną ikon (x 856).

- **Ekran 1 – Info:** dzień tygodnia i data (powiększone 2×), pogoda, wydarzenia i status z baterią. Stuknięcie poza ikonami pobiera od razu dane z HA i odświeża cały ekran.
- **Ekran 2 – Sterowanie:** kafelki przełączników 4×3 (maks. 12, każdy 196×152 px). Stuknięcie w kafelek przełącza encję (`homeassistant.toggle`), a poza kafelkami odświeża ich stany.
  - Nazwa kafelka jest pisana zwykłą czcionką, a dłuższa przechodzi do drugiej linii. Kafelek włączony ma szare tło, grubą ramkę i pogrubiony napis **ON**. Wyłączony ma cienką ramkę i zwykły napis OFF.
  - Gdy stanu nie da się odczytać, tekst jest szary, a kafelek pokazuje ostatni znany stan albo „niedostępne”.
  - Po przełączeniu ekran zmienia się od razu, a po 1,5 s stan jest potwierdzany odczytem z HA.
- **Ekran 3 – Rolety:** sterowanie grupowe i taras, jeden wiersz na roletę (maks. 5, każdy 832×88 px). Po lewej jest nazwa, w tej samej linii stan („otwarta”, „zamknięta”, „zamyka się...”), a po prawej trzy przyciski 120×88 px: ▲ otwórz, ■ stop, ▼ zamknij (`cover.open_cover` / `stop_cover` / `close_cover`). Stuknięcie w nazwę nic nie robi, żeby nie poruszyć rolety przypadkiem.
- **Ekran 4 – Energia:** bilans dnia, liczony od północy.
  - Cztery pola 2×2: **Produkcja PV**, **Zużycie domu**, **Pobór z sieci** i **Oddanie do sieci**. W każdym jest wartość w kWh za dziś (duża, pogrubiona) i moc w tej chwili („teraz …”).
  - Wykres godzinowy: zużycie (czarne słupki) i produkcja PV (szare), z liniami pomocniczymi na 1/4, 1/2 i 3/4 skali. Skala dopasowuje się do największej wartości.
- Stany kafelków są odczytywane przy wejściu na ekran i potem co 5 s (`TILE_POLL_MS`), a dane energii co 60 s (`ENERGY_POLL_MS`).
- Bez dotyku ekrany 2–3 wracają na ekran 1 po 60 s (`SCREEN_TIMEOUT_MS`), a ekran energii po 5 min (`ENERGY_TIMEOUT_MS`).

**Grupy (TOGGLE_GROUP, COVER_GROUP)** sterują encją grupy z HA, np. pomocnikiem „Grupa rolet”. Żeby było je widać na pierwszy rzut oka, kafelek przełącznika ma czarny nagłówek, a wiersz rolety jasnoszare pole z nazwą. Grupy mają też grubą ramkę 6 px, a pojedyncze urządzenia cienką 2 px.

**Kafelki konfiguruje się na początku `src/main.cpp`**, jedna linia na kafelek, w kolejności wyświetlania:
```cpp
static const TileCfg TILE_CFG[] = {          // ekran 2, maks. 12
    TOGGLE("light.light_garage_entrance_sonoff_light", "Światło garaż"),
    TOGGLE("light.light_main_entrance_sonoff_light", "Światło wejścia"),
};
static const TileCfg COVER_CFG[] = {         // ekran 3, maks. 5
    COVER_GROUP("cover.rolety_dol", "Rolety dół"),              // roleta_1, 2, 3, 4, 6
    COVER_GROUP("cover.rolety_gora", "Rolety góra"),            // roleta_7 .. 12
    COVER("cover.roleta_5", "Taras drzwi"),
    COVER("cover.roleta_6", "Salon Taras"),
    COVER_GROUP("cover.rolety_wszystkie", "Wszystkie"),         // roleta_1 .. 13
};
```
Grupę rolet tworzy się w HA: Ustawienia → Urządzenia i usługi → Pomocnicy → Utwórz pomocnika → Grupa → **Grupa rolet**.

**Rolety w HA:** `cover.roleta_1` … `cover.roleta_13` (nazwy z dashboardu: 1 Gabinet 1, 2 Gabinet 2, 3 Kuchnia, 4 Salon Las, 5 Salon Taras Drzwi, 6 Salon Taras, 7 Pokój nad garażem, 8 Pokój zabaw, 9 Pokój Zuzi, 10 Pokój Hani, 11 Sypialnia 1, 12 Sypialnia 2, 13 Kotłownia). Grupy: `cover.rolety_dol` (1, 2, 3, 4, 6), `cover.rolety_gora` (7–12), `cover.rolety_wszystkie` (1–13). Rolety nie podają pozycji, więc kafelek pokazuje tylko „otwarta” albo „zamknięta”. Nie używaj encji `cover.roleta_N_modbus`, bo nie obsługują stopu.

**Energia – skąd są dane:** te same liczniki co w panelu Energia w HA (stałe `ENTITY_GRID_*` i `ENTITY_PV_*`):

| Stała | Encja | Znaczenie |
|---|---|---|
| `ENTITY_GRID_IMPORT` | `sensor.main_e_import` | licznik poboru z sieci, kWh |
| `ENTITY_GRID_EXPORT` | `sensor.main_e_export` | licznik oddania do sieci, kWh |
| `ENTITY_GRID_POWER` | `sensor.main_p` | moc na przyłączu, W (+ pobór, − oddawanie) |
| `ENTITY_PV_DAY` | `sensor.symo_5_0_3_m_1_energy_day` | produkcja falownika od północy, Wh |
| `ENTITY_PV_POWER` | `sensor.symo_5_0_3_m_1_ac_power` | moc falownika, W |

Wartość dzienna to obecny stan licznika minus stan o północy. Stany liczników o każdej pełnej godzinie urządzenie pobiera z historii HA (`/api/history/period`, jedno małe zapytanie na godzinę, w tle na każdym ekranie). Dzięki temu wykres jest pełny także po restarcie. Fronius w nocy jest niedostępny, więc dla godzin bez odczytu produkcja PV przyjmuje ostatnią znaną wartość. Zużycie domu = pobór + produkcja PV − oddanie.

Jeśli kontroler dotyku nie zostanie wykryty, ikony się nie rysują i dostępny jest tylko ekran 1.

**Podglądy w `docs/`** to prawdziwe zrzuty z płytki. Firmware składa każdy ekran we framebufferze, a na polecenie `shot N` z portu szeregowego (N = 0 Info, 1 Sterowanie, 2 Rolety, 3 Energia) przełącza ekran i wysyła jego obraz. Skrypt zapisuje cztery pliki PNG (zamknij wcześniej monitor portu):
```
~/.platformio/penv/Scripts/python.exe scripts/screenshot.py COM11 docs
```

## Do zrobienia

- [x] **Kafelki rolet** (▲ ■ ▼, wyróżnione grupy), grupy dół / góra / wszystkie jako pomocnicy w HA, osobny ekran z dużymi przyciskami.
- [x] **Ekran energii:** bilans dnia (produkcja PV, zużycie, pobór i oddanie) i wykres godzinowy.
- [x] **Oszczędzanie energii:** głębokie uśpienie z budzeniem przyciskiem KEY i odświeżaniem co godzinę, ochrona baterii przy 3,3 V.
- [ ] **Zmierzyć czas pracy na baterii** z głębokim uśpieniem (historia `sensor.ha_display_battery` w HA).
