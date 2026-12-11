# Wyświetlacz BMP/JPG dla LilyGo E-Paper 4.7"
🇵🇱 **Polski** | 🇬🇧 [English version](./README.en.md)

![LilyGo 4.7" E-Paper](./images/lilygo.png "LilyGo 4.7\" E-Paper")

Mały projekt pod PlatformIO, który zamienia 4.7-calowego LilyGo T5 w biurkowy panel informacyjny. Płytka budzi się co godzinę (albo co tyle minut, ile ustawisz), ściąga gotowy obrazek BMP lub JPG z serwera, wrzuca go na ekran i wraca spać. Do tego mruga pilnymi zadaniami z Vikunji, a po wciśnięciu przycisku pokazuje diagnostykę baterii albo odpala własne WiFi z kodem QR do szybkiej konfiguracji.

## Ważna uwaga
Kod jest pod starszą wersję LilyGo T5 4.7" z układem **ESP-WROVER-E** ([zdjęcie](./images/esp_wrover.png)) — przynajmniej na niej był testowany i pod nią ma ustawione piny.

## Zrzuty ekranu
- **Częściowe mruganie pilnym zadaniem + ostrzeżenie o niskiej baterii:**
![Mrugające zadanie i niska bateria](./images/lilygo_blink.png "Mrugające zadanie i niska bateria")

- **Ekran diagnostyczny i prognoza rozładowania:**
![Diagnostyka i wykres baterii](./images/lilygo_stats.png "Diagnostyka i wykres baterii")

## Co potrafi i co się ostatnio zmieniło

### Wspólna lista zadań i wydarzeń (Vikunja + Google Calendar)
Skrypt `extras/info_panel/jpg.php` składa obrazek 960×540 z dwóch źródeł naraz:
- **Jedna chronologiczna lista:** łączy wydarzenia z Google Calendar (`.ics`) i zadania z **Vikunji v2** (niewykonane, z terminem i priorytetem wyższym niż niski) w strefie `Europe/Warsaw`.
- **Odliczanie zamiast nazw dni:** grupy są podpisane po ludzku (`ZALEGŁE`, `DD.MM, dziś`, `DD.MM, jutro`, `DD.MM, pojutrze`, `DD.MM, za N dni`), a dłuższe tytuły zawijają się maksymalnie do 2 linijek.
- **Mały kalendarz i niska bateria:** po prawej stronie wisi aktualny dzień, kalendarz miesiąca (dzisiaj w grubszej ramce, dni z wydarzeniami na szaro), licznik zadań oraz wyraźny baner **`NISKA BATERIA: X%`**, gdy poziom spadnie poniżej 20%.
- **Cały ekran dla treści:** górny pasek można wyłączyć (`enableTopBar = false`), co oddaje dodatkowe 30 pikseli u góry na listę.

### Mruganie pilnymi zadaniami (`main.cpp`)
- **Serwer wskazuje co ma mrugać:** przed właściwym JPEG-iem serwer dokleja 4-bajtową długość i krótki JSON `{"boxes":[...]}` ze współrzędnymi zadań, które są po terminie (priorytet > 2) albo mają deadline w ciągu najbliższych 24 godzin (priorytet > 3).
- **Bez mrugania całym ekranem:** ESP dekoduje JPEG prosto do framebuffera przez wbudowane `tjpgd`, zapisuje wycięte kafelki w SPIFFS (`/blink.bin` oraz cały ekran w `/frame.bin`) i co `blinkIntervalSec` sekund (domyślnie 10s) odwraca same te wiersze 3-klatkowym odświeżaniem bipolarnym.
- **Oszczędzanie baterii i kontrastu:** w nocy mruganie automatycznie pauzuje (`enableQuietHours`, domyślnie 23:00–07:00), a co kilkanaście mrugnięć ekran robi szybkie pełne odświeżenie z pamięci SPIFFS (`antiFadeEveryNBlinks`), żeby tło nie blakło.

### Przyciski, diagnostyka offline i konfiguracja przez QR (AP)
- **S1 (`GPIO 39`) — wybudzanie i przełączanie widoku:** wybudza płytkę z deep sleepa (`ext1`) i przełącza między agendą (odtwarzaną błyskawicznie z SPIFFS, bez WiFi) a **ekranem diagnostyki** (też w pełni offline).
- **Ekran diagnostyki na urządzeniu:** pokazuje napięcie i procent baterii, wyliczoną lokalnie prognozę kiedy trzeba ją podładować (48 ostatnich pomiarów w `RTC_DATA_ATTR` + regresja liniowa `mV/h` do `3.30 V`), zasięg WiFi, liczbę mrugnięć i wykres napięcia. Ten sam ekran wyskoczy sam, jeśli płytka nie złapie WiFi.
- **S2 (`GPIO 34`) — konfiguracja WiFi przez QR:** jak wciśniesz **S2** w ciągu 15 sekund na ekranie diagnostyki, ESP postawi własne WiFi (AP) i wyświetli na ekranie dwa **kody QR** — jeden do połączenia z siecią, drugi do otwarcia strony ustawień (`http://192.168.4.1`). Zmienione WiFi, URL obrazka czy czasy zapisują się na stałe w pamięci NVS.

### Statystyki baterii na serwerze i DHT11
- **Telemetria przy okazji:** przy każdym godzinnym pobraniu obrazka ESP dorzuca w URL `?bat=...&rssi=...&blinks=...`. Serwer zapisuje to do `battery_log.json`, wykrywa ładowania i udostępnia wykres z prognozą pod `extras/data_receiver/battery.php`.
- **Czujnik DHT11:** opcjonalnie może też zczytywać temperaturę i wilgotność z pinu 15 i wysyłać je do `extras/data_receiver/sensor.php`.

### Poprawki pod maską
- `settings.h` wyleciało ze śledzenia gita i trafiło do `.gitignore`, żeby hasła do WiFi i tokeny nie wyciekały.
- Naprawione pomylone zużycie prądu BMP/JPG w `estimateRuntimeHours` oraz wycieki pamięci po `strdup`.
- Zabezpieczony `epd_init()` przed podwójnym wywołaniem (kończy się błąd pamięci SSL `-32512` przy HTTPS).
- Zapis/odczyt SPIFFS leci w małych paczkach po 4 KB przez SRAM zamiast bezpośrednio z PSRAM (wcześniej potrafiło zapisać 0 bajtów).
- Poprawione wyłączanie zasilania ekranu (`epd_poweroff()` gdy ESP jeszcze działa i `epd_poweroff_all()` tuż przed deep sleepem) — dzięki temu ekran na baterii nie blaknie po odpięciu USB.

## Folder `extras`
W środku leżą gotowe skrypty PHP na serwer:
- `extras/info_panel/jpg.php` — generator agendy (Google Calendar + Vikunja v2) z kalendarzem, licznikiem dni, metadanymi do mrugania i alertem niskiej baterii (szablon bez haseł/tokenów).
- `extras/info_panel/bitmap.php` — prostsza wersja BMP po angielsku dla samego Google Calendar.
- `extras/data_receiver/battery.php` — wykres napięcia/procentów baterii i prognoza rozładowania z `battery_log.json`.
- `extras/data_receiver/sensor.php` — odbieranie danych z DHT11 + prosty wykres w Chart.js.

## Jak to odpalić
0. Wrzuć wybrane skrypty z `extras/` na swój serwer z PHP.
1. Zainstaluj [PlatformIO](https://platformio.org/platformio-ide).
2. Sklonuj repo albo pobierz paczkę `.zip`.
3. Otwórz projekt w PlatformIO i poczekaj aż dociągnie biblioteki (`LilyGo-EPD47`, `DHT sensor library`, `QRCode`).
4. Stwórz albo edytuj lokalny plik `settings.h` (jest w `.gitignore`) i wpisz swoje WiFi, adres obrazka oraz ustawienia mrugania/przycisków.
5. Skompiluj i wgraj soft po USB (późniejsze poprawki WiFi/URL ogarniesz już bez kabla przez S2).
