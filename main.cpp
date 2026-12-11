/*
Simple program for displaying BMPs/JPGs hosted online directly
on the 4.7" LilyGo T5 e-paper display, with Vikunja/Calendar
partial-refresh blinking, on-device Diagnostics, local battery
history/prediction, and S2-triggered WiFi Config AP (QR + WebUI).

Look at settings.h file for initial defaults (overridable via Config AP / NVS).

Made by TheUnityGuy,
thanks David Bird (https://github.com/G6EJD) for ESP32
deep-sleep time correction code.
*/

// system libs
#include <Arduino.h>
#include <epd_driver.h>
#include <ed047tc1.h>
#include <esp_adc_cal.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include <SPI.h>
#include <time.h>
#include <SPIFFS.h>
#include <DHT.h>
#include <esp_heap_caps.h>
#include <esp_task_wdt.h>
#include <esp32/rom/tjpgd.h>
#include <qrcode.h>
#include <algorithm>
#include <cmath>

// settings (variables) file
#include "settings.h"

// allocate enough for BMP storage (~2.2MB max, for 32bit RGBA even though they're not supported)
#define BMP_BUFFER_SIZE 2200000
#define EPD_LINE_BYTES (EPD_WIDTH / 4)
#define MAX_BLINK_BOXES 16
#define MAX_BAT_SAMPLES 48
#define BLINK_CACHE_PATH "/blink.bin"
#define FRAME_CACHE_PATH "/frame.bin"
#define NVS_NAMESPACE "lilygo_cfg"

struct BlinkBox {
    int32_t x;
    int32_t y;
    int32_t w;
    int32_t h;
    uint32_t normalOffset;
    uint32_t invertedOffset;
    uint32_t byteSize;
};

struct BatSample {
    time_t ts;
    uint16_t mv;
    int8_t rssi;
    uint16_t blinks;
};

RTC_DATA_ATTR bool rtcStateValid = false;
RTC_DATA_ATTR bool rtcIsInverted = false;
RTC_DATA_ATTR uint8_t rtcBoxCount = 0;
RTC_DATA_ATTR uint16_t rtcBlinkCounter = 0;
RTC_DATA_ATTR uint32_t rtcTotalBlinksSinceSync = 0;
RTC_DATA_ATTR uint8_t rtcDisplayMode = 0; // 0 = Agenda, 1 = Diagnostics
RTC_DATA_ATTR BlinkBox rtcBoxes[MAX_BLINK_BOXES];
RTC_DATA_ATTR time_t rtcNextFullSync = 0;

RTC_DATA_ATTR uint8_t rtcBatCount = 0;
RTC_DATA_ATTR uint8_t rtcBatHead = 0;
RTC_DATA_ATTR BatSample rtcBatLog[MAX_BAT_SAMPLES];
RTC_DATA_ATTR int rtcLastWifiRssi = 0;
RTC_DATA_ATTR time_t rtcLastSyncTs = 0;

int wifiSignal = 0, currentMin = 0, currentSec = 0, vref = 1135;
float roomTemp = 0.0, roomHumidity = 0.0;

unsigned long startTime = 0;
// ESP32 rtc speed compensation, prevents display at xx:59:yy and then xx:00:yy (one minute later) to save power <- IMPORTANT!
long Delta = 30;

#define DHT11_PIN 15
DHT dht11(DHT11_PIN, DHT11);

uint8_t *framebuffer = nullptr;
uint8_t *bmpBuffer = nullptr;
static bool epdInitialized = false;

#include "opensans8b.h"
GFXfont chosenFont = OpenSans8B;

// Forward declarations
void deepSleepSeconds(long seconds);
bool restoreFullFrameFromCache();

// Hardware & Memory Guards

void ensureEpdInit() {
    if (!epdInitialized) {
        epd_init();
        epdInitialized = true;
    }
}

bool ensureFramebuffer() {
    size_t fbSize = (EPD_WIDTH / 2) * EPD_HEIGHT;
    if (!framebuffer) {
        framebuffer = (uint8_t *)ps_calloc(sizeof(uint8_t), fbSize);
    }
    if (!framebuffer) {
        Serial.println("Memory alloc for framebuffer failed!");
        return false;
    }
    memset(framebuffer, 0xFF, fbSize);
    return true;
}

// Persistent NVS Configuration

void loadConfigFromNVS() {
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, true)) return;

    ssid = prefs.getString("ssid", ssid);
    password = prefs.getString("password", password);
    imageUrl = prefs.getString("imageUrl", imageUrl);
    sleepDuration = prefs.getLong("sleepDur", sleepDuration);
    enableBlink = prefs.getBool("enBlink", enableBlink);
    blinkIntervalSec = prefs.getLong("blinkSec", blinkIntervalSec);
    antiFadeEveryNBlinks = prefs.getInt("antiFade", antiFadeEveryNBlinks);
    enableQuietHours = prefs.getBool("enQuiet", enableQuietHours);
    quietStartHour = prefs.getInt("qStart", quietStartHour);
    quietEndHour = prefs.getInt("qEnd", quietEndHour);

    prefs.end();
}

void saveConfigToNVS() {
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) return;

    prefs.putString("ssid", ssid);
    prefs.putString("password", password);
    prefs.putString("imageUrl", imageUrl);
    prefs.putLong("sleepDur", sleepDuration);
    prefs.putBool("enBlink", enableBlink);
    prefs.putLong("blinkSec", blinkIntervalSec);
    prefs.putInt("antiFade", antiFadeEveryNBlinks);
    prefs.putBool("enQuiet", enableQuietHours);
    prefs.putInt("qStart", quietStartHour);
    prefs.putInt("qEnd", quietEndHour);

    prefs.end();
}

// Direct JPEG decode context

struct JpgDecodeCtx {
    const uint8_t *data;
    size_t size;
    size_t pos;
    uint8_t gammaCurve[256];
};

static UINT tjpgdFeed(JDEC *jd, BYTE *buff, UINT nd) {
    JpgDecodeCtx *ctx = (JpgDecodeCtx *)jd->device;
    if (!ctx || ctx->pos >= ctx->size) return 0;

    size_t avail = ctx->size - ctx->pos;
    size_t toRead = (nd < avail) ? nd : avail;
    if (buff != nullptr && toRead > 0) {
        memcpy(buff, ctx->data + ctx->pos, toRead);
    }
    ctx->pos += toRead;
    return (UINT)toRead;
}

static UINT tjpgdOutput(JDEC *jd, void *bitmap, JRECT *rect) {
    esp_task_wdt_reset();

    JpgDecodeCtx *ctx = (JpgDecodeCtx *)jd->device;
    uint32_t w = rect->right - rect->left + 1;
    uint32_t h = rect->bottom - rect->top + 1;
    const uint8_t *bitmapPtr = (const uint8_t *)bitmap;

    for (uint32_t i = 0; i < w * h; i++) {
        uint8_t r = *(bitmapPtr++);
        uint8_t g = *(bitmapPtr++);
        uint8_t b = *(bitmapPtr++);

        uint32_t val = (r * 38 + g * 75 + b * 15) >> 7;
        if (val > 255) val = 255;

        int xx = rect->left + (int)(i % w);
        int yy = rect->top + (int)(i / w);
        if (xx >= 0 && xx < EPD_WIDTH && yy >= 0 && yy < EPD_HEIGHT) {
            epd_draw_pixel(xx, yy, ctx->gammaCurve[val], framebuffer);
        }
    }
    return 1;
}

bool decodeJPGToFramebuffer(const uint8_t *jpgData, size_t jpgLen) {
    if (!jpgData || jpgLen == 0 || !framebuffer) return false;

    static uint8_t tjpgdWork[4096];
    JpgDecodeCtx ctx;
    ctx.data = jpgData;
    ctx.size = jpgLen;
    ctx.pos = 0;

    const double gammaCorrection = 1.0 / 0.9;
    for (int i = 0; i < 256; i++) {
        int curved = (int)round(255.0 * pow(i / 255.0, gammaCorrection));
        if (curved < 0) curved = 0;
        if (curved > 255) curved = 255;
        ctx.gammaCurve[i] = (uint8_t)curved;
    }

    JDEC jd;
    JRESULT rc = jd_prepare(&jd, tjpgdFeed, tjpgdWork, sizeof(tjpgdWork), &ctx);
    if (rc != JDR_OK) {
        if (enableDebug) Serial.printf("jd_prepare error: %d\n", (int)rc);
        return false;
    }

    rc = jd_decomp(&jd, tjpgdOutput, 0);
    if (rc != JDR_OK) {
        if (enableDebug) Serial.printf("jd_decomp error: %d\n", (int)rc);
        return false;
    }

    if (enableDebug) Serial.printf("JPEG decoded directly: %ux%u\n", jd.width, jd.height);
    return true;
}

// ESP specific functions

void ESPinit() {
    Serial.begin(115200);
    if (enableDebug) Serial.println(String(__FILE__) + "\nStarting...");

    if (!ensureFramebuffer()) {
        while (1);
    }
    if (enableBMP && !bmpBuffer) {
        bmpBuffer = (uint8_t *)heap_caps_calloc(BMP_BUFFER_SIZE, sizeof(uint8_t), MALLOC_CAP_SPIRAM);
        if (!bmpBuffer) {
            Serial.println("Memory alloc for bmpBuffer failed!");
            while (1);
        }
        memset(bmpBuffer, 0xFF, BMP_BUFFER_SIZE);
    }
}

void deepSleepSeconds(long seconds) {
    if (seconds < 1) seconds = 1;
    if (epdInitialized) {
        epd_poweroff_all();
    }

    pinMode(wakeButtonPin, INPUT);
    unsigned long releaseStart = millis();
    while (digitalRead(wakeButtonPin) == LOW && (millis() - releaseStart) < 500) {
        delay(10);
    }
    esp_sleep_enable_ext1_wakeup(1ULL << wakeButtonPin, ESP_EXT1_WAKEUP_ALL_LOW);
    esp_sleep_enable_timer_wakeup((uint64_t)seconds * 1000000ULL);
    if (enableDebug) {
        Serial.println("Operations took: " + String((millis() - startTime) / 1000.0, 3) + " seconds.");
        Serial.println("Deep-sleeping for " + String(seconds) + " seconds.");
        Serial.flush();
    }
    Serial.end();
    esp_deep_sleep_start();
}

bool isQuietHour(int hour) {
    if (!enableQuietHours) return false;
    if (quietStartHour > quietEndHour) {
        return (hour >= quietStartHour || hour < quietEndHour);
    } else if (quietStartHour < quietEndHour) {
        return (hour >= quietStartHour && hour < quietEndHour);
    }
    return false;
}

boolean setupTime() {
    configTime(gmtOffset_sec, daylightOffset_sec, ntpServer.c_str(), "0.pool.ntp.org");
    setenv("TZ", Timezone.c_str(), 1);
    tzset();
    delay(100);
    struct tm timeinfo;
    if (!getLocalTime(&timeinfo, 5000)) {
        Serial.println("Failed to obtain time.");
        return false;
    }
    currentMin = timeinfo.tm_min;
    currentSec = timeinfo.tm_sec;
    return true;
}

uint8_t enableWiFi() {
    if (enableDebug) Serial.println("\r\nConnecting to: " + String(ssid));
    WiFi.disconnect();
    WiFi.mode(WIFI_STA);
    WiFi.setAutoConnect(true);
    WiFi.setAutoReconnect(true);
    WiFi.begin(ssid.c_str(), password.c_str());
    if (WiFi.waitForConnectResult() != WL_CONNECTED) {
        Serial.printf("WiFi connection failed, retrying...\n");
        WiFi.disconnect(false);
        delay(500);
        WiFi.begin(ssid.c_str(), password.c_str());
    }
    if (WiFi.status() == WL_CONNECTED) {
        wifiSignal = WiFi.RSSI();
        if (enableDebug) Serial.println("WiFi connected, your IP: " + WiFi.localIP().toString());
    } else {
        Serial.println("WiFi connection FAILED");
    }
    return WiFi.status();
}

float getBatteryVoltage() {
    esp_adc_cal_characteristics_t adc_chars;
    esp_adc_cal_value_t val_type = esp_adc_cal_characterize(ADC_UNIT_1, ADC_ATTEN_DB_11, ADC_WIDTH_BIT_12, 1100, &adc_chars);
    if (val_type == ESP_ADC_CAL_VAL_EFUSE_VREF) {
        if (enableDebug) Serial.printf("manufacturer vref:%u mV\n", adc_chars.vref);
        vref = adc_chars.vref;
    }
    const uint8_t bat_adc_pin = 36;
    float voltage = analogRead(bat_adc_pin) / 4096.0 * 6.566 * (vref / 1000.0);
    return voltage;
}

float voltageToSoC(float v) {
    if (v >= 4.20) return 1.0; // full
    if (v <= 3.20) return 0.0; // dead

    float p = 2836.9625 * pow(v, 4)
            - 43987.4889 * pow(v, 3)
            + 255233.8134 * pow(v, 2)
            - 656689.7123 * v
            + 632041.7303;

    p /= 100.0;

    if (p > 1.0) p = 1.0;
    if (p < 0.0) p = 0.0;
    return p;
}

float estimateRuntimeHours(float soc) {
    float remaining_mAh = soc * batCapacity;
    if (enableBMP) return remaining_mAh / 0.81;
    if (enableJPG) return remaining_mAh / 0.44;
    return 0.0;
}

void gatherSensorsData() {
    roomTemp = dht11.readTemperature();
    roomHumidity = dht11.readHumidity();
    if (enableDebug) {
        Serial.print("Humidity: ");
        Serial.print(roomHumidity);
        Serial.print("%  |  Temperature: ");
        Serial.print(roomTemp);
        Serial.print("°C\n");
    }
}

// Local Battery Ring Buffer & Discharge Prediction

void recordBatSample(time_t ts, float voltage, int rssi, uint16_t blinks) {
    if (voltage <= 2.5f || voltage >= 5.0f) return;
    uint16_t mv = (uint16_t)roundf(voltage * 1000.0f);

    if (rtcBatCount > 0) {
        uint8_t lastIdx = (rtcBatHead + MAX_BAT_SAMPLES - 1) % MAX_BAT_SAMPLES;
        const BatSample &prev = rtcBatLog[lastIdx];
        int diffMv = abs((int)mv - (int)prev.mv);
        if ((ts - prev.ts) < 900 && diffMv < 150) {
            return;
        }
    }

    BatSample &s = rtcBatLog[rtcBatHead];
    s.ts = ts;
    s.mv = mv;
    s.rssi = (int8_t)max(-127, min(0, rssi));
    s.blinks = blinks;

    rtcBatHead = (rtcBatHead + 1) % MAX_BAT_SAMPLES;
    if (rtcBatCount < MAX_BAT_SAMPLES) rtcBatCount++;
}

static uint8_t getChronologicalBatSamples(BatSample *outSamples) {
    if (rtcBatCount == 0) return 0;
    uint8_t start = (rtcBatCount < MAX_BAT_SAMPLES) ? 0 : rtcBatHead;
    for (uint8_t i = 0; i < rtcBatCount; i++) {
        outSamples[i] = rtcBatLog[(start + i) % MAX_BAT_SAMPLES];
    }
    return rtcBatCount;
}

bool computeLocalPrediction(float &outHoursLeft, float &outMvPerHr) {
    if (rtcBatCount < 2) return false;

    BatSample samples[MAX_BAT_SAMPLES];
    uint8_t nTotal = getChronologicalBatSamples(samples);

    uint8_t cycleStart = 0;
    for (int i = (int)nTotal - 1; i >= 1; i--) {
        if ((int)samples[i].mv - (int)samples[i - 1].mv > 150) {
            cycleStart = (uint8_t)i;
            break;
        }
    }

    uint8_t count = nTotal - cycleStart;
    if (count < 2) return false;

    time_t t0 = samples[cycleStart].ts;
    time_t tEnd = samples[nTotal - 1].ts;
    if ((tEnd - t0) < 1800) return false;

    double sumX = 0.0, sumY = 0.0, sumXY = 0.0, sumXX = 0.0;
    for (uint8_t i = cycleStart; i < nTotal; i++) {
        double x = (double)(samples[i].ts - t0) / 3600.0;
        double y = (double)samples[i].mv / 1000.0;
        sumX += x;
        sumY += y;
        sumXY += x * y;
        sumXX += x * x;
    }

    double denom = ((double)count * sumXX) - (sumX * sumX);
    if (fabs(denom) < 1e-9) return false;

    double slope = ((double)count * sumXY - sumX * sumY) / denom;
    if (slope >= -0.0005) return false;

    double currentV = (double)samples[nTotal - 1].mv / 1000.0;
    double hrs = (currentV - 3.30) / fabs(slope);
    if (hrs < 0.0) hrs = 0.0;
    if (hrs > 2000.0) hrs = 2000.0;

    outHoursLeft = (float)hrs;
    outMvPerHr = (float)(fabs(slope) * 1000.0);
    return true;
}

// e-paper display specific functions

void displayString(int x, int y, String text) {
    char *data = strdup(text.c_str());
    if (data) {
        write_string(&chosenFont, data, &x, &y, framebuffer);
        free(data);
    }
}

void displayTopBar(int wifiSignal) {
    float batteryVoltage = getBatteryVoltage();
    displayString(10, 20, "Battery: " + String(batteryVoltage, 2) + " V");
    displayString(160, 20, "WiFi signal: " + String(wifiSignal) + " dBm");
    if (enableDHT) displayString(350, 20, "Room temp: " + String(roomTemp, 1) + " C");
    if (enableEstimation) {
        float estHrs = estimateRuntimeHours(voltageToSoC(batteryVoltage));
        displayString(enableDHT ? 550 : 350, 20, "Hrs left: " + String(estHrs) + " = " + String(estHrs / 24.0) + " days");
    }
}

void edpUpdate() {
    epd_draw_grayscale_image(epd_full_screen(), framebuffer);
}

// On-device Diagnostic UI & QR Code Config AP

void drawDiagnosticScreen(bool wifiFailed) {
    ensureEpdInit();
    if (!ensureFramebuffer()) return;

    float batV = getBatteryVoltage();
    float soc = voltageToSoC(batV);

    // Header
    if (wifiFailed) {
        epd_fill_rect(20, 12, 920, 44, 0xD0, framebuffer);
        epd_draw_rect(20, 12, 920, 44, 0x40, framebuffer);
        displayString(36, 40, "WiFi Connection Failed - Press S2 for Config AP");
    } else {
        displayString(24, 42, "Device Diagnostics");
        time_t now = time(nullptr);
        if (now > 100000) {
            struct tm tmNow;
            localtime_r(&now, &tmNow);
            char timeBuf[32];
            snprintf(timeBuf, sizeof(timeBuf), "Time: %02d.%02d %02d:%02d",
                     tmNow.tm_mday, tmNow.tm_mon + 1, tmNow.tm_hour, tmNow.tm_min);
            displayString(770, 42, String(timeBuf));
        }
        epd_draw_hline(20, 58, 920, 0x90, framebuffer);
    }

    // 4 Stat Cards (y = 74..178)
    const int cardW = 218;
    const int cardH = 104;
    const int cardGap = 16;
    const int cardY = 74;

    String titles[4] = {"Battery", "Runtime Est.", "WiFi", "System"};
    String mains[4];
    String subs[4];

    // Card 1: Battery
    mains[0] = String(batV, 2) + " V";
    subs[0] = String((int)roundf(soc * 100.0f)) + "% charge";

    // Card 2: Runtime Est
    float predHrs = 0.0f, mvPerHr = 0.0f;
    if (computeLocalPrediction(predHrs, mvPerHr)) {
        mains[1] = (predHrs >= 48.0f) ? ("~" + String(predHrs / 24.0f, 1) + "d") : ("~" + String(predHrs, 0) + "h");
        subs[1] = String(mvPerHr, 1) + " mV/h";
    } else {
        mains[1] = "Collecting...";
        subs[1] = "SoC est: " + String(estimateRuntimeHours(soc) / 24.0f, 0) + "d";
    }

    // Card 3: WiFi
    if (wifiFailed) {
        mains[2] = "FAILED";
    } else if (rtcLastWifiRssi != 0) {
        mains[2] = String(rtcLastWifiRssi) + " dBm";
    } else {
        mains[2] = "N/A";
    }
    String shortSsid = ssid;
    if (shortSsid.length() > 18) shortSsid = shortSsid.substring(0, 15) + "...";
    subs[2] = shortSsid;

    // Card 4: System
    mains[3] = "Blinks: " + String(rtcTotalBlinksSinceSync);
    subs[3] = "Sleep: " + String(sleepDuration) + "m | Samples: " + String(rtcBatCount);

    for (int i = 0; i < 4; i++) {
        int cx = 20 + i * (cardW + cardGap);
        epd_fill_rect(cx, cardY, cardW, 28, 0xDC, framebuffer);
        epd_draw_rect(cx, cardY, cardW, cardH, 0x80, framebuffer);
        epd_draw_hline(cx, cardY + 28, cardW, 0x80, framebuffer);
        displayString(cx + 12, cardY + 21, titles[i]);
        displayString(cx + 12, cardY + 62, mains[i]);
        displayString(cx + 12, cardY + 92, subs[i]);
    }

    // On-Device Voltage Chart (x = 76..936, y = 204..468)
    const int cx1 = 76, cy1 = 204, cw = 860, ch = 264;
    const int cx2 = cx1 + cw, cy2 = cy1 + ch;
    epd_draw_rect(cx1, cy1, cw, ch, 0x80, framebuffer);

    const float vMin = 3.30f, vMax = 4.20f;
    const float ticks[4] = {4.20f, 3.90f, 3.60f, 3.30f};
    for (int t = 0; t < 4; t++) {
        int py = cy2 - (int)roundf(((ticks[t] - vMin) / (vMax - vMin)) * ch);
        if (py > cy1 && py < cy2) {
            epd_draw_hline(cx1, py, cw, 0xD8, framebuffer);
        }
        displayString(20, py + 6, String(ticks[t], 1) + "V");
    }

    if (rtcBatCount >= 2) {
        BatSample samples[MAX_BAT_SAMPLES];
        uint8_t n = getChronologicalBatSamples(samples);
        time_t tMin = samples[0].ts;
        time_t tMax = samples[n - 1].ts;
        time_t tSpan = (tMax > tMin) ? (tMax - tMin) : 1;

        int prevX = -1, prevY = -1;
        for (uint8_t i = 0; i < n; i++) {
            int px = cx1 + (int)round(((double)(samples[i].ts - tMin) / (double)tSpan) * cw);
            float v = (float)samples[i].mv / 1000.0f;
            if (v < vMin) v = vMin;
            if (v > vMax) v = vMax;
            int py = cy2 - (int)roundf(((v - vMin) / (vMax - vMin)) * ch);

            if (prevX >= 0) {
                epd_draw_line(prevX, prevY, px, py, 0x10, framebuffer);
                epd_draw_line(prevX, prevY + 1, px, py + 1, 0x10, framebuffer);
            }
            epd_fill_circle(px, py, 3, 0x10, framebuffer);
            prevX = px;
            prevY = py;
        }

        if (tMin > 100000) {
            struct tm tmStart, tmEnd;
            localtime_r(&tMin, &tmStart);
            localtime_r(&tMax, &tmEnd);
            char b1[20], b2[20];
            snprintf(b1, sizeof(b1), "%02d.%02d %02d:%02d", tmStart.tm_mday, tmStart.tm_mon + 1, tmStart.tm_hour, tmStart.tm_min);
            snprintf(b2, sizeof(b2), "%02d.%02d %02d:%02d", tmEnd.tm_mday, tmEnd.tm_mon + 1, tmEnd.tm_hour, tmEnd.tm_min);
            displayString(cx1, cy2 + 22, String(b1));
            displayString(cx2 - 110, cy2 + 22, String(b2));
        }
    } else {
        displayString(280, cy1 + ch / 2, "Collecting voltage history (updates hourly)...");
    }

    // Footer
    displayString(24, 524, "S1: Back to Agenda   |   S2: Start WiFi Config AP (listening 15s...)");

    epd_poweron();
    epd_clear();
    edpUpdate();
    epd_poweroff();
}

void drawQRCode(const char *text, int startX, int startY, int scale) {
    uint8_t version = (strlen(text) <= 70) ? 4 : 6;
    QRCode qrcode;
    uint8_t qrcodeData[qrcode_getBufferSize(6)];
    qrcode_initText(&qrcode, qrcodeData, version, ECC_LOW, text);

    for (uint8_t y = 0; y < qrcode.size; y++) {
        for (uint8_t x = 0; x < qrcode.size; x++) {
            if (qrcode_getModule(&qrcode, x, y)) {
                epd_fill_rect(startX + (int)x * scale, startY + (int)y * scale, scale, scale, 0x00, framebuffer);
            }
        }
    }
}

static String htmlEscape(const String &s) {
    String out;
    out.reserve(s.length() + 16);
    for (unsigned int i = 0; i < s.length(); i++) {
        char c = s[i];
        if (c == '&') out += "&amp;";
        else if (c == '"') out += "&quot;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out += c;
    }
    return out;
}

void runConfigPortal() {
    ensureEpdInit();
    if (!ensureFramebuffer()) return;

    WiFi.disconnect(true);
    WiFi.mode(WIFI_AP);
    WiFi.softAP(apSsid.c_str(), apPassword.c_str());

    // Render QR Setup screen
    displayString(30, 42, "WiFi Configuration Mode");
    epd_draw_hline(30, 58, 900, 0x90, framebuffer);

    String wifiPayload = "WIFI:T:WPA;S:" + apSsid + ";P:" + apPassword + ";;";
    int wifiScale = (wifiPayload.length() <= 70) ? 7 : 5;
    drawQRCode(wifiPayload.c_str(), 70, 88, wifiScale);
    displayString(70, 355, "1. Scan to join WiFi");
    displayString(70, 385, "SSID: " + apSsid);
    displayString(70, 415, "Pass: " + apPassword);

    drawQRCode("http://192.168.4.1", 560, 88, 7);
    displayString(560, 355, "2. Open Config Page");
    displayString(560, 385, "http://192.168.4.1");

    displayString(30, 520, "Press S1 to exit  |  Auto-exit in 5 min");

    epd_poweron();
    epd_clear();
    edpUpdate();
    epd_poweroff();

    WebServer server(80);
    bool exitPortal = false;
    bool shouldReboot = false;

    server.on("/", HTTP_GET, [&server]() {
        String html = "<!DOCTYPE html><html><head><meta charset='UTF-8'>"
                      "<meta name='viewport' content='width=device-width,initial-scale=1'>"
                      "<title>LilyGo T5 Config</title>"
                      "<style>body{font-family:Arial,sans-serif;max-width:480px;margin:24px auto;padding:0 16px;background:#f4f4f9;color:#222}"
                      "h1{font-size:1.3rem;margin-bottom:14px}form{background:#fff;padding:18px;border-radius:10px;box-shadow:0 2px 8px rgba(0,0,0,.08)}"
                      "label{display:block;margin-top:12px;font-size:.9rem;font-weight:bold}"
                      "input[type=text],input[type=password],input[type=number]{width:100%;padding:8px;margin-top:4px;border:1px solid #ccc;border-radius:6px;box-sizing:border-box}"
                      ".chk{margin-top:12px;display:flex;align-items:center;gap:8px;font-weight:bold;font-size:.9rem}"
                      "button{margin-top:16px;width:100%;padding:11px;border:none;border-radius:8px;font-size:1rem;cursor:pointer}"
                      ".save{background:#007bff;color:#fff}.exit{background:#6c757d;color:#fff;margin-top:8px}</style></head><body>"
                      "<h1>LilyGo T5 4.7&quot; Setup</h1><form method='POST' action='/save'>"
                      "<label>WiFi SSID</label><input type='text' name='ssid' value='" + htmlEscape(ssid) + "' required>"
                      "<label>WiFi Password</label><input type='password' name='password' value='" + htmlEscape(password) + "'>"
                      "<label>Image URL</label><input type='text' name='imageUrl' value='" + htmlEscape(imageUrl) + "' required>"
                      "<label>Sleep Duration (min)</label><input type='number' name='sleepDuration' min='1' max='1440' value='" + String(sleepDuration) + "'>"
                      "<label class='chk'><input type='checkbox' name='enableBlink' value='1'" + String(enableBlink ? " checked" : "") + "> Enable Blinking</label>"
                      "<label>Blink Interval (sec)</label><input type='number' name='blinkIntervalSec' min='3' max='3600' value='" + String(blinkIntervalSec) + "'>"
                      "<label>Anti-Fade Full Refresh Every N Blinks</label><input type='number' name='antiFadeEveryNBlinks' min='0' max='500' value='" + String(antiFadeEveryNBlinks) + "'>"
                      "<label class='chk'><input type='checkbox' name='enableQuietHours' value='1'" + String(enableQuietHours ? " checked" : "") + "> Enable Quiet Night Hours</label>"
                      "<label>Quiet Start Hour (0-23)</label><input type='number' name='quietStartHour' min='0' max='23' value='" + String(quietStartHour) + "'>"
                      "<label>Quiet End Hour (0-23)</label><input type='number' name='quietEndHour' min='0' max='23' value='" + String(quietEndHour) + "'>"
                      "<button class='save' type='submit'>Save &amp; Reboot</button></form>"
                      "<form method='POST' action='/exit' style='margin-top:10px;padding:10px'><button class='exit' type='submit'>Cancel / Exit AP</button></form>"
                      "</body></html>";
        server.send(200, "text/html", html);
    });

    server.on("/save", HTTP_POST, [&server, &shouldReboot]() {
        if (server.hasArg("ssid") && server.arg("ssid").length() > 0) ssid = server.arg("ssid");
        if (server.hasArg("password")) password = server.arg("password");
        if (server.hasArg("imageUrl") && server.arg("imageUrl").length() > 0) imageUrl = server.arg("imageUrl");
        if (server.hasArg("sleepDuration")) sleepDuration = max(1L, server.arg("sleepDuration").toInt());
        enableBlink = server.hasArg("enableBlink");
        if (server.hasArg("blinkIntervalSec")) blinkIntervalSec = max(3L, server.arg("blinkIntervalSec").toInt());
        if (server.hasArg("antiFadeEveryNBlinks")) antiFadeEveryNBlinks = max(0, (int)server.arg("antiFadeEveryNBlinks").toInt());
        enableQuietHours = server.hasArg("enableQuietHours");
        if (server.hasArg("quietStartHour")) quietStartHour = constrain((int)server.arg("quietStartHour").toInt(), 0, 23);
        if (server.hasArg("quietEndHour")) quietEndHour = constrain((int)server.arg("quietEndHour").toInt(), 0, 23);

        saveConfigToNVS();
        server.send(200, "text/html", "<html><body style='font-family:Arial;text-align:center;padding:40px'><h2>Saved! Rebooting LilyGo T5...</h2></body></html>");
        shouldReboot = true;
    });

    server.on("/exit", HTTP_POST, [&server, &exitPortal]() {
        server.send(200, "text/html", "<html><body style='font-family:Arial;text-align:center;padding:40px'><h2>Exiting Config AP...</h2></body></html>");
        exitPortal = true;
    });

    server.begin();
    pinMode(wakeButtonPin, INPUT);

    // Wait for S2/S1 release before polling S1 to exit
    unsigned long relStart = millis();
    while (digitalRead(wakeButtonPin) == LOW && (millis() - relStart) < 500) {
        delay(10);
    }

    unsigned long portalStart = millis();
    while (!exitPortal && !shouldReboot && (millis() - portalStart) < 300000UL) {
        server.handleClient();
        if (digitalRead(wakeButtonPin) == LOW) {
            delay(50);
            if (digitalRead(wakeButtonPin) == LOW) {
                exitPortal = true;
            }
        }
        delay(10);
    }

    delay(shouldReboot ? 600 : 250);
    server.stop();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_OFF);

    if (shouldReboot) {
        rtcStateValid = false;
        rtcDisplayMode = 0;
        ESP.restart();
    }

    // Exiting without saving: return to Agenda
    rtcDisplayMode = 0;
    time_t now = time(nullptr);
    if (rtcStateValid && now < rtcNextFullSync && restoreFullFrameFromCache()) {
        rtcIsInverted = false;
        rtcBlinkCounter = 0;
        long remaining = (long)(rtcNextFullSync - now);
        deepSleepSeconds(remaining > 0 ? remaining : 1);
    } else {
        rtcStateValid = false;
        deepSleepSeconds(1);
    }
}

void waitForConfigOrToggle(unsigned long windowMs) {
    pinMode(wakeButtonPin, INPUT);
    pinMode(configButtonPin, INPUT);

    // Wait for any held button to release first
    unsigned long relStart = millis();
    while ((digitalRead(wakeButtonPin) == LOW || digitalRead(configButtonPin) == LOW) &&
           (millis() - relStart) < 600) {
        delay(10);
    }

    unsigned long start = millis();
    while ((millis() - start) < windowMs) {
        if (digitalRead(configButtonPin) == LOW) {
            delay(40);
            if (digitalRead(configButtonPin) == LOW) {
                runConfigPortal();
                return;
            }
        }
        if (digitalRead(wakeButtonPin) == LOW) {
            delay(40);
            if (digitalRead(wakeButtonPin) == LOW) {
                rtcDisplayMode = 0;
                time_t now = time(nullptr);
                if (rtcStateValid && now < rtcNextFullSync && restoreFullFrameFromCache()) {
                    rtcIsInverted = false;
                    rtcBlinkCounter = 0;
                    struct tm tmNow;
                    localtime_r(&now, &tmNow);
                    long remaining = (long)(rtcNextFullSync - now);
                    if (enableBlink && rtcBoxCount > 0 && !isQuietHour(tmNow.tm_hour)) {
                        long nextSleep = (remaining < blinkIntervalSec) ? remaining : blinkIntervalSec;
                        deepSleepSeconds(nextSleep > 0 ? nextSleep : 1);
                    } else {
                        deepSleepSeconds(remaining > 0 ? remaining : 1);
                    }
                } else {
                    rtcStateValid = false;
                    deepSleepSeconds(1);
                }
                return;
            }
        }
        delay(20);
    }
}

// Blink metadata parsing & SPIFFS partial-refresh cache (chunked SRAM writes!)

static bool writeFromPSRAMToFile(File &file, const uint8_t *src, size_t len) {
    uint8_t chunk[4096];
    size_t offset = 0;
    while (offset < len) {
        size_t toWrite = std::min(sizeof(chunk), len - offset);
        memcpy(chunk, src + offset, toWrite);
        if (file.write(chunk, toWrite) != toWrite) {
            return false;
        }
        offset += toWrite;
    }
    return true;
}

static bool extractJsonIntField(const String &obj, const char *key, int32_t &outVal) {
    String pattern = String("\"") + key + "\"";
    int idx = obj.indexOf(pattern);
    if (idx < 0) return false;
    int colon = obj.indexOf(':', idx + pattern.length());
    if (colon < 0) return false;

    int pos = colon + 1;
    while (pos < (int)obj.length() && (obj[pos] == ' ' || obj[pos] == '\t')) pos++;
    if (pos >= (int)obj.length()) return false;

    bool neg = false;
    if (obj[pos] == '-') {
        neg = true;
        pos++;
    }
    if (pos >= (int)obj.length() || !isDigit(obj[pos])) return false;

    long val = 0;
    while (pos < (int)obj.length() && isDigit(obj[pos])) {
        val = val * 10 + (obj[pos] - '0');
        pos++;
    }
    outVal = (int32_t)(neg ? -val : val);
    return true;
}

void parseBlinkBoxes(const String &jsonStr) {
    rtcBoxCount = 0;
    int boxesKeyIdx = jsonStr.indexOf("\"boxes\"");
    if (boxesKeyIdx < 0) return;
    int arrStart = jsonStr.indexOf('[', boxesKeyIdx);
    if (arrStart < 0) return;
    int arrEnd = jsonStr.indexOf(']', arrStart);
    if (arrEnd < 0) return;

    int cursor = arrStart + 1;
    while (cursor < arrEnd && rtcBoxCount < MAX_BLINK_BOXES) {
        int objStart = jsonStr.indexOf('{', cursor);
        if (objStart < 0 || objStart >= arrEnd) break;
        int objEnd = jsonStr.indexOf('}', objStart);
        if (objEnd < 0 || objEnd > arrEnd) break;

        String obj = jsonStr.substring(objStart, objEnd + 1);
        int32_t x = 0, y = 0, w = 0, h = 0;
        if (extractJsonIntField(obj, "x", x) &&
            extractJsonIntField(obj, "y", y) &&
            extractJsonIntField(obj, "w", w) &&
            extractJsonIntField(obj, "h", h)) {

            if (x < 0) { w += x; x = 0; }
            if (y < 0) { h += y; y = 0; }
            if (x >= EPD_WIDTH || y >= EPD_HEIGHT) {
                cursor = objEnd + 1;
                continue;
            }
            if (x + w > EPD_WIDTH) w = EPD_WIDTH - x;
            if (y + h > EPD_HEIGHT) h = EPD_HEIGHT - y;

            int32_t snappedX = x & ~1;
            int32_t endX = (x + w + 1) & ~1;
            if (endX > EPD_WIDTH) endX = EPD_WIDTH & ~1;
            int32_t snappedW = endX - snappedX;

            if (snappedW > 0 && h > 0) {
                BlinkBox &b = rtcBoxes[rtcBoxCount++];
                b.x = snappedX;
                b.y = y;
                b.w = snappedW;
                b.h = h;
                b.normalOffset = 0;
                b.invertedOffset = 0;
                b.byteSize = 0;
            }
        }
        cursor = objEnd + 1;
    }

    if (enableDebug) Serial.printf("Parsed %u blink boxes\n", (unsigned)rtcBoxCount);
}

bool prepareBlinkCache() {
    if (rtcBoxCount == 0 || !framebuffer) return false;
    if (!SPIFFS.begin(true)) {
        if (enableDebug) Serial.println("SPIFFS mount failed in prepareBlinkCache");
        return false;
    }

    SPIFFS.remove(BLINK_CACHE_PATH);
    File file = SPIFFS.open(BLINK_CACHE_PATH, FILE_WRITE);
    if (!file) {
        if (enableDebug) Serial.println("Failed to open blink cache for writing");
        return false;
    }

    const size_t fbStride = EPD_WIDTH / 2;
    for (uint8_t i = 0; i < rtcBoxCount; i++) {
        BlinkBox &b = rtcBoxes[i];
        size_t byteSize = (size_t)EPD_LINE_BYTES * (size_t)b.h;

        uint8_t *normalBuf = (uint8_t *)heap_caps_malloc(byteSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!normalBuf) normalBuf = (uint8_t *)malloc(byteSize);
        uint8_t *invertedBuf = (uint8_t *)heap_caps_malloc(byteSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!invertedBuf) invertedBuf = (uint8_t *)malloc(byteSize);

        if (!normalBuf || !invertedBuf) {
            if (enableDebug) Serial.println("Alloc failed in prepareBlinkCache");
            if (normalBuf) free(normalBuf);
            if (invertedBuf) free(invertedBuf);
            file.close();
            return false;
        }

        for (int32_t r = 0; r < b.h; r++) {
            uint8_t rowNorm[EPD_LINE_BYTES] = {0};
            uint8_t rowInv[EPD_LINE_BYTES] = {0};
            const size_t fbRowOffset = (size_t)(b.y + r) * fbStride;

            for (int32_t px = b.x; px < b.x + b.w; px++) {
                uint8_t fbByte = framebuffer[fbRowOffset + (px / 2)];
                uint8_t pixel4bpp = (px % 2) ? (fbByte >> 4) : (fbByte & 0x0F);
                bool isDark = (pixel4bpp < 10);
                uint8_t shift = 2 * (px % 4);
                rowNorm[px / 4] |= (uint8_t)((isDark ? 0b01 : 0b10) << shift);
                rowInv[px / 4]  |= (uint8_t)((isDark ? 0b10 : 0b01) << shift);
            }

            memcpy(normalBuf + ((size_t)r * EPD_LINE_BYTES), rowNorm, EPD_LINE_BYTES);
            memcpy(invertedBuf + ((size_t)r * EPD_LINE_BYTES), rowInv, EPD_LINE_BYTES);
        }

        b.normalOffset = (uint32_t)file.position();
        if (!writeFromPSRAMToFile(file, normalBuf, byteSize)) {
            free(normalBuf);
            free(invertedBuf);
            file.close();
            return false;
        }

        b.invertedOffset = (uint32_t)file.position();
        if (!writeFromPSRAMToFile(file, invertedBuf, byteSize)) {
            free(normalBuf);
            free(invertedBuf);
            file.close();
            return false;
        }

        b.byteSize = (uint32_t)byteSize;
        free(normalBuf);
        free(invertedBuf);
    }

    file.close();
    if (enableDebug) Serial.printf("Prepared SPIFFS blink cache for %u boxes\n", (unsigned)rtcBoxCount);
    return true;
}

bool saveFullFrameToCache() {
    if (!framebuffer) return false;
    if (!SPIFFS.begin(true)) {
        if (enableDebug) Serial.println("SPIFFS mount failed in saveFullFrameToCache");
        return false;
    }

    SPIFFS.remove(FRAME_CACHE_PATH);
    size_t fbSize = (EPD_WIDTH / 2) * EPD_HEIGHT;
    File frameFile = SPIFFS.open(FRAME_CACHE_PATH, FILE_WRITE);
    if (!frameFile) {
        if (enableDebug) Serial.println("Failed to open frame cache for writing");
        return false;
    }

    bool ok = writeFromPSRAMToFile(frameFile, framebuffer, fbSize);
    frameFile.close();

    if (enableDebug) {
        Serial.printf("Cached full frame: %s (%u/%u bytes SPIFFS used)\n",
                      ok ? "OK" : "FAIL", (unsigned)SPIFFS.usedBytes(), (unsigned)SPIFFS.totalBytes());
    }
    return ok;
}

static void drawBipolarArea(int32_t areaY, int32_t areaH, const uint8_t *rowData, int frames, uint32_t pulseTimeDus) {
    for (int f = 0; f < frames; f++) {
        epd_start_frame();
        uint32_t localSkipping = 0;

        for (int32_t i = 0; i < EPD_HEIGHT; i++) {
            if (i < areaY || i >= areaY + areaH) {
                if (localSkipping == 0) {
                    epd_switch_buffer();
                    memset(epd_get_current_buffer(), 0, EPD_LINE_BYTES);
                    epd_switch_buffer();
                    memset(epd_get_current_buffer(), 0, EPD_LINE_BYTES);
                    epd_output_row(i == 0 ? 50 : pulseTimeDus);
                } else if (localSkipping < 2) {
                    epd_output_row(10);
                } else {
                    epd_skip();
                }
                localSkipping++;
            } else {
                localSkipping = 0;
                memcpy(epd_get_current_buffer(), rowData + (size_t)(i - areaY) * EPD_LINE_BYTES, EPD_LINE_BYTES);
                epd_output_row(pulseTimeDus);
            }
        }

        if (localSkipping == 0) {
            epd_output_row(pulseTimeDus);
        }
        epd_end_frame();
    }
}

bool renderBlinkBoxes(bool inverted) {
    if (rtcBoxCount == 0) return false;
    if (!SPIFFS.begin(true)) {
        if (enableDebug) Serial.println("SPIFFS mount failed in renderBlinkBoxes");
        return false;
    }

    File file = SPIFFS.open(BLINK_CACHE_PATH, FILE_READ);
    if (!file) {
        if (enableDebug) Serial.println("Failed to open blink cache for reading");
        return false;
    }

    uint32_t maxBytes = 0;
    for (uint8_t i = 0; i < rtcBoxCount; i++) {
        if (rtcBoxes[i].byteSize > maxBytes) maxBytes = rtcBoxes[i].byteSize;
    }
    if (maxBytes == 0) {
        file.close();
        return false;
    }

    uint8_t *buf = (uint8_t *)heap_caps_malloc(maxBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) buf = (uint8_t *)malloc(maxBytes);
    if (!buf) {
        file.close();
        return false;
    }

    ensureEpdInit();
    epd_poweron();
    for (uint8_t i = 0; i < rtcBoxCount; i++) {
        const BlinkBox &b = rtcBoxes[i];
        uint32_t offset = inverted ? b.invertedOffset : b.normalOffset;
        if (!file.seek(offset) || file.read(buf, b.byteSize) != b.byteSize) {
            continue;
        }
        drawBipolarArea(b.y, b.h, buf, 3, 400);
    }
    epd_poweroff_all();

    free(buf);
    file.close();
    return true;
}

bool restoreFullFrameFromCache() {
    if (!SPIFFS.begin(true)) {
        if (enableDebug) Serial.println("SPIFFS mount failed in restoreFullFrameFromCache");
        return false;
    }

    File file = SPIFFS.open(FRAME_CACHE_PATH, FILE_READ);
    if (!file) {
        if (enableDebug) Serial.println("Failed to open frame cache for reading");
        return false;
    }

    const size_t fbSize = (EPD_WIDTH / 2) * EPD_HEIGHT;
    uint8_t *fullBuf = (uint8_t *)ps_malloc(fbSize);
    if (!fullBuf) {
        if (enableDebug) Serial.println("PSRAM alloc failed in restoreFullFrameFromCache");
        file.close();
        return false;
    }

    // Read in 4KB SRAM chunks (avoid direct SPIFFS->PSRAM read issues)
    uint8_t chunk[4096];
    size_t offset = 0;
    while (offset < fbSize) {
        size_t toRead = std::min(sizeof(chunk), fbSize - offset);
        size_t r = file.read(chunk, toRead);
        if (r != toRead) break;
        memcpy(fullBuf + offset, chunk, r);
        offset += r;
    }
    file.close();

    if (offset != fbSize) {
        if (enableDebug) Serial.printf("Frame cache short read: %u/%u\n", (unsigned)offset, (unsigned)fbSize);
        free(fullBuf);
        return false;
    }

    ensureEpdInit();
    epd_poweron();
    epd_clear();
    epd_draw_grayscale_image(epd_full_screen(), fullBuf);
    epd_poweroff_all();

    free(fullBuf);
    if (enableDebug) Serial.println("Restored full frame from SPIFFS cache");
    return true;
}

// HTTP interaction functions

void sendDataToPHP(float roomTemp, float roomHumidity, float batteryVoltage) {
    HTTPClient http;
    String postData = "temperature=" + String(roomTemp) + "&humidity=" + String(roomHumidity) + "&battery=" + String(batteryVoltage);
    http.begin(serverUrl);
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");
    int httpResponseCode = http.POST(postData);
    if (httpResponseCode > 0) {
        if (enableDebug) Serial.printf("HTTP Response code: %d\n", httpResponseCode);
        String response = http.getString();
        if (enableDebug) Serial.println("Server response: " + response);
    } else {
        Serial.printf("Error sending POST request: %s\n", http.errorToString(httpResponseCode).c_str());
    }
    http.end();
}

bool downloadBMP(const char *url, uint8_t *bmpBuffer, size_t *bmpSize) {
    HTTPClient http;
    http.begin(url);
    int httpCode = http.GET();

    if (httpCode == HTTP_CODE_OK) {
        WiFiClient *stream = http.getStreamPtr();
        size_t bytesRead = 0;

        if (enableDebug) Serial.println("Downloading BMP");
        uint8_t bmpHeader[14];
        while (http.connected() && bytesRead < 14) {
            if (stream->available()) {
                int r = stream->readBytes(bmpHeader + bytesRead, 14 - bytesRead);
                bytesRead += r;
            }
        }
        uint32_t bmpSizeN = 0;
        bmpSizeN = bmpHeader[2] | (bmpHeader[3] << 8) | (bmpHeader[4] << 16) | (bmpHeader[5] << 24);
        memcpy(bmpBuffer, bmpHeader, 14);
        while (http.connected() && bytesRead < bmpSizeN) {
            size_t available = stream->available();
            if (available) {
                int r = stream->readBytes(bmpBuffer + bytesRead, available);
                bytesRead += r;
            }
        }

        if (enableDebug) Serial.println("BMP Downloaded");
        *bmpSize = bytesRead;
        http.end();
        return true;
    } else {
        Serial.println("Failed to download BMP");
        Serial.println(httpCode);
        http.end();
        return false;
    }
}

bool downloadJPG(const char *url, uint8_t **out_buf, size_t *out_size) {
    *out_buf = nullptr;
    *out_size = 0;

    HTTPClient http;
    http.begin(url);
    int code = http.GET();
    if (code != HTTP_CODE_OK) {
        Serial.printf("HTTP GET failed: %d\n", code);
        http.end();
        return false;
    }

    int len = http.getSize();
    if (len <= 0) {
        Serial.println("No Content-Length, cannot allocate");
        http.end();
        return false;
    }

    uint8_t *buf = (uint8_t *)heap_caps_malloc(len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buf) {
        Serial.println("PSRAM alloc failed");
        http.end();
        return false;
    }

    WiFiClient *stream = http.getStreamPtr();
    size_t bytesRead = 0;
    const size_t chunk = 1024;

    while (bytesRead < (size_t)len) {
        if (!http.connected()) break;
        if (stream->available()) {
            size_t toRead = std::min(chunk, (size_t)len - bytesRead);
            int r = stream->readBytes(buf + bytesRead, toRead);
            if (r > 0) {
                bytesRead += r;
            } else {
                break;
            }
        } else {
            delay(1);
        }
    }

    http.end();

    if (bytesRead != (size_t)len) {
        Serial.printf("Download incomplete: got %u of %d\n", (unsigned)bytesRead, len);
        heap_caps_free(buf);
        return false;
    }

    *out_buf = buf;
    *out_size = bytesRead;
    return true;
}

void appendBMPToFramebuffer(uint8_t *bmpData, size_t bmpSize, uint8_t *framebuffer) {
    if (bmpData[0] != 'B' || bmpData[1] != 'M') {
        Serial.println("Not a valid BMP file!");
        return;
    }

    uint32_t dataOffset = bmpData[10] | (bmpData[11] << 8) | (bmpData[12] << 16) | (bmpData[13] << 24);
    int32_t width = bmpData[18] | (bmpData[19] << 8) | (bmpData[20] << 16) | (bmpData[21] << 24);
    int32_t height = bmpData[22] | (bmpData[23] << 8) | (bmpData[24] << 16) | (bmpData[25] << 24);
    uint16_t bpp = bmpData[28] | (bmpData[29] << 8);

    if (bpp != 24) {
        Serial.println("Only 24bpp BMP supported");
        return;
    }

    bool topDown = height < 0;
    int absHeight = abs(height);
    int rowSize = ((width * 3 + 3) / 4) * 4;

    int yOffset = enableTopBar ? 30 : 0;
    for (int y = 0; y < absHeight && (y + yOffset) < EPD_HEIGHT; y++) {
        int bmpRow = topDown ? y : (absHeight - 1 - y);
        int rowStart = dataOffset + bmpRow * rowSize;

        for (int x = 0; x < width && x < EPD_WIDTH; x++) {
            int pixelIndex = rowStart + x * 3;
            if (pixelIndex + 2 >= (int)bmpSize) continue;

            uint8_t B = bmpData[pixelIndex + 0];
            uint8_t G = bmpData[pixelIndex + 1];
            uint8_t R = bmpData[pixelIndex + 2];

            uint8_t gray = (R * 30 + G * 59 + B * 11) / 100;
            uint8_t pixel4bpp = (gray * 15 + 127) / 255;

            int pixelNum = (y + yOffset) * EPD_WIDTH + x;
            int byteIndex = pixelNum / 2;
            if (pixelNum % 2 == 0) {
                framebuffer[byteIndex] = (framebuffer[byteIndex] & 0x0F) | (pixel4bpp << 4);
            } else {
                framebuffer[byteIndex] = (framebuffer[byteIndex] & 0xF0) | (pixel4bpp & 0x0F);
            }
        }
    }
    if (enableDebug) Serial.println("BMP parsed and framebuffer filled.");
}

String buildImageUrl(float batteryVoltage, int rssi) {
    String url = imageUrl;
    url += (url.indexOf('?') >= 0) ? "&" : "?";
    url += "bat=" + String(batteryVoltage, 3);
    url += "&rssi=" + String(rssi);
    url += "&blinks=" + String(rtcTotalBlinksSinceSync);
    return url;
}

bool downloadAndDecodeJPG(const String &url, bool parseBoxes) {
    uint8_t *jpg_buf = nullptr;
    size_t jpg_size = 0;
    bool ok = false;

    if (downloadJPG(url.c_str(), &jpg_buf, &jpg_size)) {
        if (jpg_size >= 4) {
            uint32_t jsonLen = ((uint32_t)jpg_buf[0] << 24) |
                               ((uint32_t)jpg_buf[1] << 16) |
                               ((uint32_t)jpg_buf[2] << 8) |
                               (uint32_t)jpg_buf[3];
            if (jpg_size >= 4 + jsonLen) {
                String jsonStr((char *)(jpg_buf + 4), jsonLen);
                if (enableDebug) Serial.printf("Metadata: %s\n", jsonStr.c_str());
                if (parseBoxes) parseBlinkBoxes(jsonStr);

                const uint8_t *jpg_data = jpg_buf + 4 + jsonLen;
                size_t jpg_len = jpg_size - 4 - jsonLen;
                ok = decodeJPGToFramebuffer(jpg_data, jpg_len);
            } else if (enableDebug) {
                Serial.println("Invalid JSON length");
            }
        } else if (enableDebug) {
            Serial.println("Invalid data (too short)");
        }
        heap_caps_free(jpg_buf);
    }
    return ok;
}

void loop() {
    delay(1000);
}

void setup() {
    startTime = millis();
    loadConfigFromNVS();
    setenv("TZ", Timezone.c_str(), 1);
    tzset();

    esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();

    // S1 Button Wakeup: toggle between Agenda (0) and On-Device Diagnostics (1)
    if (cause == ESP_SLEEP_WAKEUP_EXT1) {
        if (enableDebug) Serial.begin(115200);
        rtcDisplayMode = (rtcDisplayMode == 0) ? 1 : 0;
        time_t now = time(nullptr);

        if (rtcDisplayMode == 1) {
            drawDiagnosticScreen(false);
            waitForConfigOrToggle(15000);
            long sleepSec = (rtcStateValid && rtcNextFullSync > now) ? (long)(rtcNextFullSync - now) : (sleepDuration * 60);
            deepSleepSeconds(sleepSec > 0 ? sleepSec : 1);
            return;
        } else if (rtcStateValid && now < rtcNextFullSync) {
            if (restoreFullFrameFromCache()) {
                rtcIsInverted = false;
                rtcBlinkCounter = 0;
                struct tm tmNow;
                localtime_r(&now, &tmNow);
                long remaining = (long)(rtcNextFullSync - now);
                if (enableBlink && rtcBoxCount > 0 && !isQuietHour(tmNow.tm_hour)) {
                    long nextSleep = (remaining < blinkIntervalSec) ? remaining : blinkIntervalSec;
                    deepSleepSeconds(nextSleep > 0 ? nextSleep : 1);
                } else {
                    deepSleepSeconds(remaining > 0 ? remaining : 1);
                }
                return;
            }
            // Fall through to Full Sync if cache restore failed
        }
    }

    // Fast partial-refresh blink wakeup path (no WiFi, no NTP, no full clear)
    if (cause == ESP_SLEEP_WAKEUP_TIMER && rtcStateValid) {
        time_t now = time(nullptr);
        if (now < rtcNextFullSync) {
            if (enableDebug) Serial.begin(115200);
            if (rtcDisplayMode == 1) {
                long remaining = (long)(rtcNextFullSync - now);
                deepSleepSeconds(remaining > 0 ? remaining : 1);
                return;
            }

            struct tm tmNow;
            localtime_r(&now, &tmNow);

            if (isQuietHour(tmNow.tm_hour)) {
                if (rtcIsInverted) {
                    renderBlinkBoxes(false);
                    rtcIsInverted = false;
                }
                long remaining = (long)(rtcNextFullSync - now);
                deepSleepSeconds(remaining > 0 ? remaining : 1);
            } else if (enableBlink && rtcBoxCount > 0) {
                rtcBlinkCounter++;
                rtcTotalBlinksSinceSync++;
                rtcIsInverted = !rtcIsInverted;
                if (antiFadeEveryNBlinks > 0 && rtcBlinkCounter >= antiFadeEveryNBlinks) {
                    rtcBlinkCounter = 0;
                    if (!restoreFullFrameFromCache() || rtcIsInverted) {
                        renderBlinkBoxes(rtcIsInverted);
                    }
                } else {
                    renderBlinkBoxes(rtcIsInverted);
                }
                long remaining = (long)(rtcNextFullSync - time(nullptr));
                long nextSleep = (remaining > 0 && remaining < blinkIntervalSec) ? remaining : blinkIntervalSec;
                deepSleepSeconds(nextSleep > 0 ? nextSleep : 1);
            } else {
                long remaining = (long)(rtcNextFullSync - now);
                deepSleepSeconds(remaining > 0 ? remaining : 1);
            }
            return;
        }
    }

    // Full sync wakeup path
    ESPinit();
    if (enableDHT) gatherSensorsData();
    float batteryVoltage = getBatteryVoltage();

    bool syncedOk = false;
    bool wifiFailed = false;
    bool displayUpdated = false;
    rtcDisplayMode = 0;
    rtcBoxCount = 0;
    rtcBlinkCounter = 0;
    rtcIsInverted = false;
    rtcStateValid = false;

    if (enableWiFi() == WL_CONNECTED) {
        if (setupTime()) {
            syncedOk = true;
            rtcLastWifiRssi = wifiSignal;
            rtcLastSyncTs = time(nullptr);
            recordBatSample(rtcLastSyncTs, batteryVoltage, wifiSignal, (uint16_t)rtcTotalBlinksSinceSync);

            if (enableDHT) sendDataToPHP(roomTemp, roomHumidity, batteryVoltage);

            if (enableBMP) {
                size_t bmpSize = 0;
                if (downloadBMP(imageUrl.c_str(), bmpBuffer, &bmpSize)) {
                    if (enableDebug) Serial.println("BMP downloaded, parsing...");
                    appendBMPToFramebuffer(bmpBuffer, bmpSize, framebuffer);
                    displayUpdated = true;
                }
            }

            if (enableJPG) {
                if (downloadAndDecodeJPG(buildImageUrl(batteryVoltage, wifiSignal), true)) {
                    displayUpdated = true;
                }
            }
        }

        WiFi.disconnect();
        WiFi.mode(WIFI_OFF);

        if (displayUpdated) {
            if (enableTopBar) displayTopBar(wifiSignal);
            if (enableJPG) {
                saveFullFrameToCache();
                if (enableBlink && rtcBoxCount > 0) {
                    prepareBlinkCache();
                }
            }
            ensureEpdInit();
            epd_poweron();
            epd_clear();
            edpUpdate();
            epd_poweroff_all();
        }
        if (syncedOk) rtcTotalBlinksSinceSync = 0;
    } else {
        wifiFailed = true;
        WiFi.disconnect();
        WiFi.mode(WIFI_OFF);

        rtcDisplayMode = 1;
        drawDiagnosticScreen(true);
        waitForConfigOrToggle(15000);
    }

    long fullSleepSec = syncedOk
        ? (sleepDuration * 60 - ((currentMin % sleepDuration) * 60 + currentSec)) + Delta
        : (sleepDuration * 60);
    if (fullSleepSec < 1) fullSleepSec = 1;

    time_t now = time(nullptr);
    rtcNextFullSync = now + fullSleepSec;
    rtcStateValid = displayUpdated;
    rtcIsInverted = false;

    struct tm tmNow;
    localtime_r(&now, &tmNow);

    if (!wifiFailed && displayUpdated && enableJPG && enableBlink && rtcBoxCount > 0 && !isQuietHour(tmNow.tm_hour)) {
        long nextSleep = (fullSleepSec < blinkIntervalSec) ? fullSleepSec : blinkIntervalSec;
        deepSleepSeconds(nextSleep > 0 ? nextSleep : 1);
    } else {
        deepSleepSeconds(fullSleepSec);
    }
}
