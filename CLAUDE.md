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
| `src/plsans.h`, `plsans_bold.h`, `plclock.h` | fonty GFXfont z polskimi znakami (DejaVu Sans 13 pt / Bold 16 pt / Bold 60 pt tylko cyfry) |
| `src/secrets.h` | WiFi, adres HA, token – **nigdy nie commituj** (jest w `.gitignore`); wzór w `secrets.example.h` |
| `scripts/fontconvert_pil.py` | generator fontów (Pillow, bez freetype-py), format zgodny z `font.c` |
| `docs/` | podglądy ekranów (PNG) |

## Architektura `src/main.cpp`

- **Konfiguracja na początku pliku**: encje HA, `TILE_CFG` (kafelki), interwały, progi baterii.
- **Ekran 1 (info)**: tablica `fields[]` (`Field` = obszar `Rect_t` + font + tekst + flagi `dirty`/`gray`). `setField()` ustawia `dirty` tylko przy zmianie, a `drawDirty()` odświeża częściowo tylko zmienione pola.
- **Ekran 2 (kafelki)**: siatka 4×3. `TileCfg` ma rodzaje `TILE_TOGGLE` i `TILE_COVER`, flaga `group` daje czarny nagłówek i grubą ramkę. Makra `TOGGLE`, `TOGGLE_GROUP`, `COVER`, `COVER_GROUP`. Kafelki rysuje się do framebuffera w PSRAM (`fb`, funkcje `fbFill`, `fbText`, `fbFrame`), a na panel wysyła je `fbPush()` jednym przebiegiem.
- **Przełączanie ekranów**: ikona w prawym górnym rogu (`NAV_ICON`). Po `SCREEN2_TIMEOUT_MS` bez dotyku powrót na ekran 1.
- **Dane z HA**: REST API (`haRequest()`, `fetchState()`), odpytywanie co 5 min. Przy błędzie odstępy rosną: 1 → 2 → 5 min, po pierwszym błędzie połączenia reszta zapytań w rundzie jest pomijana. Dane są podmieniane tylko wtedy, gdy uda się pobrać cały komplet. Kopia leży w NVS (`Preferences`, `loadCache`/`saveCache`).
- **Nieaktualne dane** (> `STALE_AFTER_S` albo z poprzedniego dnia) są rysowane na szaro. Status pokazuje wiek danych.
- **Zegar z NTP** (`TZ_INFO` Europe/Warsaw). `sensor.desk_clock_line` służy tylko jako zapas, zanim czas zsynchronizuje się z NTP.
- **Bateria**: GPIO14 (`BATT_PIN`), dzielnik 1:2. Na czas pomiaru musi być włączone `epd_poweron()` (POWER_EN). Wynik jest uśredniany, a raport idzie do HA jako `sensor.ha_display_battery` (POST `/api/states/...`).
- **Odporność**: nieblokujące łączenie z WiFi (`superviseWiFi`), restart po 30 min bez WiFi, task watchdog `WDT_TIMEOUT_S`.

## Ważne zasady i pułapki

- **E-paper**: unikaj częstych odświeżeń. Rysuj tylko to, co się zmieniło (`dirty`), a pełne odświeżenie (`drawFull`, `epd_clear`) rób raz na godzinę i przy zmianie ekranu. `epd_poweron()`/`epd_poweroff()` obejmują każdą serię rysowania.
- **Grafika 4 bpp**: `epd_draw_grayscale_image` i `fbPush` pakują 2 piksele w bajt, więc **x i szerokość obszarów muszą być parzyste**, inaczej obraz się przesunie.
- **Tekst w trybie bezpośrednim** (`write_mode(..., NULL, BLACK_ON_WHITE, ...)`) tylko przyciemnia ekran, więc tło musi być białe. W framebufferze tekst nadpisuje piksele: podaj `bg` równe kolorowi tła pod tekstem (np. `TILE_ON_FILL` albo 0 w czarnym nagłówku).
- **Fonty** zawierają tylko zakresy ASCII, Latin-1, Latin Extended-A i kilka znaków typograficznych. Brakujące znaki (np. emoji, ▲) się nie rysują. Strzałki rolet są rysowane jako trójkąty `epd_fill_triangle`. Nowe znaki dodasz, generując font skryptem z `scripts/`.
- **Pętla główna nie może blokować**: tyka co 20 ms, dotyk jest odpytywany co 300 ms (ograniczenie GT911), a każde zapytanie HTTP ma timeout 4–5 s i resetuje watchdog.
- Statyczne tablice i proste struktury: kod ma się kompilować w gnu++11, więc nie używaj domyślnych inicjalizatorów pól w strukturach inicjalizowanych agregatowo.
- **Pliki edytowane poza VS Code**: jeśli plik jest otwarty w edytorze, VS Code może przy zapisie nadpisać zmiany starszą wersją z bufora. Przed commitem sprawdź `git diff`.

## Home Assistant (konfiguracja jest w HA, nie w repo)

- Serwer: `http://192.168.1.10:8123` (w `secrets.h`), token długoterminowy „HA_Display”.
- Encje czytane przez firmware: `input_text.desk_calendar_line_1..3`, `input_text.desk_weather_line`, `sensor.desk_clock_line`. Encje kafelków są w `TILE_CFG`.
- Automatyzacje w HA:
  - *EPD: aktualizuj linie wyświetlacza* (`epd_desk_lines`): co 15 min `calendar.get_events` z `calendar.xmain` i `weather.get_forecasts` z `weather.forecast_homeonpc` są formatowane po polsku i zapisywane do `input_text.*`.
  - *EPD: odśwież kalendarz co 15 min* (`epd_refresh_calendar`): Remote Calendar (iCal z Google) domyślnie odświeża się co 24 h.
- Zmiana nazwy encji w HA wymaga zmiany stałych `ENTITY_*` / `TILE_CFG` w `main.cpp`.

## Do zrobienia

Aktualna lista jest w README (sekcja „Do zrobienia”): automatyzacje rolet, ekran zużycia energii, tryb uśpienia dla dłuższej pracy na baterii.
