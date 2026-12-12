# CLAUDE.md – HA_Display

Firmware wyświetlacza na biurko dla Home Assistant: **LilyGo T5 4.7" e-paper (ESP32-S3, 960×540, 16 odcieni szarości, dotyk GT911)**, zasilanie z baterii Li-ion. Interfejs i komunikaty są po polsku.

## Budowanie i wgrywanie (PlatformIO)

```
pio run                          # kompilacja (env T5-ePaper-S3, build w C:/pio-build/ha_display)
pio run -t upload                # wgranie przez USB (ESP32-S3 natywne USB, 921600)
pio device monitor               # log, 115200, z esp32_exception_decoder
```
- Platforma `espressif32@6.12.0` (Arduino core 2.x, ESP-IDF 4.4). Kod ma też kompilować się na IDF 5 (patrz `setupWatchdog()`).
- Zależności z `lib_deps`: SensorLib 0.3.1 (dotyk `TouchDrvGT911`) i ArduinoJson 7 (API v7: `JsonDocument`, nie `StaticJsonDocument`).
- Sterownik ekranu jest lokalną kopią w `lib/LilyGo-EPD47` (z repo Xinyuan-LilyGO/LilyGo-EPD47, gałąź esp32s3, GPL-3.0). Bez potrzeby go nie modyfikuj.
- Wymagane flagi: `BOARD_HAS_PSRAM`, `LILYGO_T5_EPD47_S3`, `ARDUINO_USB_CDC_ON_BOOT=1`.
- Nie ma testów jednostkowych. Po zmianach skompiluj (`pio run`) i sprawdź działanie na płytce przez monitor portu szeregowego.

## Struktura

| Ścieżka | Zawartość |
|---|---|
| `src/main.cpp` | cały firmware (jeden plik, sekcje opisane niżej) |
| `src/plsans.h`, `plsans_bold.h` | fonty GFXfont z polskimi znakami (DejaVu Sans 13 pt / Bold 16 pt) |
| `src/secrets.h` | WiFi, adres HA, token – **nigdy nie commituj** (jest w `.gitignore`); wzór w `secrets.example.h` |
| `scripts/fontconvert_pil.py` | generator fontów (Pillow, bez freetype-py), format zgodny z `font.c` |
| `scripts/screenshot.py` | zrzuty ekranów z płytki przez USB do `docs/*.png` (pyserial z PlatformIO, bez Pillow) |
| `docs/` | podglądy ekranów (PNG), robione `scripts/screenshot.py` |

## Architektura `src/main.cpp`

- **Konfiguracja na początku pliku**: encje HA, `TILE_CFG` (ekran 2), `COVER_CFG` (ekran 3), `ENTITY_GRID_*` / `ENTITY_PV_*` (ekran 4), interwały, progi baterii.
- **Ekrany** (`enum Screen`): `SCREEN_INFO`, `SCREEN_TILES`, `SCREEN_COVERS`, `SCREEN_ENERGY`. Treść kończy się na x 856, a prawa kolumna to ikony nawigacji.
- **Ekran 1 (info)**: tablica `fields[]` (`Field` = obszar `Rect_t` + font + tekst + flagi `dirty`/`gray` + `scale`). `setField()` ustawia `dirty` tylko przy zmianie, a `drawDirty()` odświeża częściowo tylko zmienione pola (`drawField`). Dzień i data mają `scale` 2. Bateria jest rysowana w polu statusu (`drawBatteryAt`), więc zmiana baterii ustawia `fields[F_STATUS].dirty`.
- **Wszystkie ekrany** i ikony nawigacji rysuje się do framebuffera w PSRAM (`fb`, funkcje `fbFill`, `fbText`, `fbFrame`), a na panel wysyła je `fbPush()` jednym przebiegiem. `fbTextScaled()` rysuje tekst 2× większy: renderuje go 1:1 do `fbScratch` i powiela piksele.
  - Ekran 2: siatka 4×3, `drawToggleTile()`, stany w `tiles[]`.
  - Ekran 3: jedna kolumna wierszy (maks. 5), `drawCoverTile()`, stany w `covers[]`, przyciski `COVER_BTN_W` po prawej.
  - `TileCfg` = encja + etykieta + flaga `group` (przełącznik: czarny nagłówek; roleta: jasnoszare pole nazwy `GROUP_FILL`; oba z grubą ramką). Makra `TOGGLE`, `TOGGLE_GROUP`, `COVER`, `COVER_GROUP`.
- **Ekran 4 (energia)**: `EnergyData en`. Stany liczników o pełnych godzinach (`impAt`, `expAt`, `pvAt`) pobiera w tle `energyBackground()` → `fetchHourReadings()` (`/api/history/period`, jedno zapytanie na godzinę). Bieżące wartości `fetchEnergyNow()` czyta tylko na ekranie 4. `drawEnergy()` składa dwa bloki (`EN_TODAY` – pola 2×2 z dużymi liczbami, `EN_CHART`) i wysyła tylko te, których hash (`fbHash`) się zmienił.
- **Przełączanie ekranów**: na każdym ekranie cztery ikony przy prawej krawędzi (`drawNavColumn`, `navAt`, stałe `NAV_*`; indeks ikony = wartość `Screen`, bieżąca jest odwrócona). `enterScreen()` czyta świeże dane przed rysowaniem. Powrót na ekran 1 po `SCREEN_TIMEOUT_MS` (energia: `ENERGY_TIMEOUT_MS`).
- **Dane z HA**: REST API (`haRequest()`, `fetchState()`), odpytywanie co 5 min. Przy błędzie odstępy rosną: 1 → 2 → 5 min, po pierwszym błędzie połączenia reszta zapytań w rundzie jest pomijana. Dane są podmieniane tylko wtedy, gdy uda się pobrać cały komplet. Kopia leży w NVS (`Preferences`, `loadCache`/`saveCache`).
- **Nieaktualne dane** (> `STALE_AFTER_S` albo z poprzedniego dnia) są rysowane na szaro. Status pokazuje wiek danych.
- **Czas z NTP** (`TZ_INFO` Europe/Warsaw); ekran 1 pokazuje tylko dzień i datę (bez zegara). `sensor.desk_clock_line` służy tylko jako zapas dnia i daty, zanim czas zsynchronizuje się z NTP.
- **Bateria**: GPIO14 (`BATT_PIN`), dzielnik 1:2. Na czas pomiaru musi być włączone `epd_poweron()` (POWER_EN). Wynik jest uśredniany, a raport idzie do HA jako `sensor.ha_display_battery` (POST `/api/states/...`).
- **Zrzut ekranu (dev)**: polecenie `shot N` na porcie szeregowym → `enterScreen`, `drawFull`, `sendScreenshot()` (linia `SHOT 960 540` + surowy framebuffer). Działa, bo `fb` zawsze odzwierciedla panel – nie rysuj niczego na panel z pominięciem `fb`.
- **Oszczędzanie energii** (`powerSave` = brak komputera na USB, `Serial.isPlugged()`; wymuszenie `ps 1/0/auto`, test `sleep N`): CPU `CPU_MHZ` (80), WiFi na żądanie (`superviseWiFi(wanted)`, `wifiStart` z zapamiętanym kanałem/BSSID, `WiFi.setSleep(false)`, akcje czekają w `waitOnline`). Po `DEEP_SLEEP_IDLE_MS` na ekranie 1 → `goDeepSleep()`: GT911 uśpiony z INT trzymanym nisko (`gpio_hold`), `epd_poweroff_all()`, budzenie `ext1` na `WAKE_BUTTON` (IO21, przycisk KEY) i timerem (`secondsToNextRefresh`, co godzinę o pełnej godzinie). Pobudka z timera → `timerRefresh()` w `setup()` (bez dotyku i bez pełnego UI): pobranie danych, raport, `drawDirty()` tylko zmienionych pól (tekst pól i BSSID są w `RTC_DATA_ATTR`, `saveScreenToRtc`), co 6 h `drawFull`, znów sen. Pobudka przyciskiem / RST → normalny start. Ochrona baterii: `batteryTooLow()` / `lowBatterySleep()` (3,30 V, powrót od 3,50 V). Statystyki w RTC (`rtcSleepMs`, `rtcAwakeMs`, `rtcTimerWakes`, `rtcButtonWakes`, `rtcResetReason`) idą do HA jako atrybuty raportu baterii.
- **Odporność**: łączenie z WiFi bez blokowania (`superviseWiFi`, próba maks. `WIFI_CONNECT_TIMEOUT_MS`, przerwa `WIFI_RETRY_MS`), restart po 30 min bez WiFi, task watchdog `WDT_TIMEOUT_S`.

## Ważne zasady i pułapki

- **E-paper**: unikaj częstych odświeżeń. Rysuj tylko to, co się zmieniło (`dirty`), a pełne odświeżenie (`drawFull`, `epd_clear`) rób raz na godzinę i przy zmianie ekranu. `epd_poweron()`/`epd_poweroff()` obejmują każdą serię rysowania.
- **Grafika 4 bpp**: `epd_draw_grayscale_image` i `fbPush` pakują 2 piksele w bajt, więc **x i szerokość obszarów muszą być parzyste**, inaczej obraz się przesunie.
- **Tekst** rysuj tylko do framebuffera (`fbText`, `fbTextScaled`). Tekst nadpisuje piksele w prostokątach znaków: podaj `bg` równe kolorowi tła pod tekstem (np. `TILE_ON_FILL`, `GROUP_FILL` albo 0 w czarnym nagłówku). Unikaj białego tekstu na czarnym tle – na panelu jest mało czytelny.
- **Fonty** zawierają tylko zakresy ASCII, Latin-1, Latin Extended-A i kilka znaków typograficznych. Brakujące znaki (np. emoji, ▲) się nie rysują. Strzałki rolet są rysowane jako trójkąty `epd_fill_triangle`. Nowe znaki dodasz, generując font skryptem z `scripts/`.
- **Uśpienie a USB**: w głębokim uśpieniu port USB znika (log, wgrywanie). Z podłączonym komputerem płytka nie zasypia; po `ps 1` / `sleep N` obudź ją przyciskiem KEY albo RST przed wgraniem. Log z pobudki z timera łap, otwierając port w pętli tuż przed pobudką. `RTC_DATA_ATTR` przetrwa tylko pobudkę z głębokiego uśpienia – każdy inny reset (też błąd, spadek napięcia) je zeruje. Nie obniżaj mocy nadajnika WiFi – przy ok. -70 dBm połączenie trwało wtedy 19 s.
- **Pobudka z timera nie uruchamia sterownika dotyku** (`touchStarted` = false): nie wołaj na nim metod (`touch.sleep()` na nieuruchomionym sterowniku kończył się awarią).
- **Pętla główna nie może blokować**: tyka co 20 ms, dotyk jest odpytywany co 300 ms (ograniczenie GT911), a każde zapytanie HTTP ma timeout 4–5 s i resetuje watchdog.
- Statyczne tablice i proste struktury: kod ma się kompilować w gnu++11, więc nie używaj domyślnych inicjalizatorów pól w strukturach inicjalizowanych agregatowo.
- **Pliki edytowane poza VS Code**: jeśli plik jest otwarty w edytorze, VS Code może przy zapisie nadpisać zmiany starszą wersją z bufora. Przed commitem sprawdź `git diff`.

## Home Assistant (konfiguracja jest w HA, nie w repo)

- Serwer: `http://192.168.1.10:8123` (w `secrets.h`), token długoterminowy „HA_Display”.
- Encje czytane przez firmware: `input_text.desk_calendar_line_1..3`, `input_text.desk_weather_line`, `sensor.desk_clock_line`. Encje kafelków są w `TILE_CFG` i `COVER_CFG`, a energii w `ENTITY_GRID_*` / `ENTITY_PV_*` (te same liczniki co panel Energia w HA).
- Grupy rolet to pomocnicy „Grupa rolet”: `cover.rolety_dol` (roleta 1, 2, 3, 4, 6), `cover.rolety_gora` (7–12), `cover.rolety_wszystkie` (1–13). Nie używaj `cover.roleta_N_modbus` (brak stopu).
- Automatyzacje w HA:
  - *EPD: aktualizuj linie wyświetlacza* (`epd_desk_lines`): co 15 min `calendar.get_events` z `calendar.xmain` i `weather.get_forecasts` z `weather.forecast_homeonpc` są formatowane po polsku i zapisywane do `input_text.*`.
  - *EPD: odśwież kalendarz co 15 min* (`epd_refresh_calendar`): Remote Calendar (iCal z Google) domyślnie odświeża się co 24 h.
- Zmiana nazwy encji w HA wymaga zmiany stałych `ENTITY_*` / `TILE_CFG` / `COVER_CFG` w `main.cpp`.

## Do zrobienia

Aktualna lista jest w README (sekcja „Do zrobienia”). Głębokie uśpienie jest zrobione – zostało zmierzenie czasu pracy na baterii i obserwacja `last_reset` (raz wystąpił reset z powodu spadku napięcia przy pobudce). Automatyzacje rolet są zrobione w HA.
