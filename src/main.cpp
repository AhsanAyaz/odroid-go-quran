#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#include <driver/i2s.h>
#include <driver/dac.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>

#include <AudioFileSourceSD.h>
#include <AudioFileSourceBuffer.h>
#include <AudioGeneratorMP3.h>
#include <AudioOutput.h>

#include "arabic_assets.h"
#include "wifi_config.h"

// ODROID-GO Hardware Pinout
static constexpr int PIN_TFT_BL     = 14;
static constexpr int PIN_SD_CS      = 22;
static constexpr int PIN_BTN_A      = 32;
static constexpr int PIN_BTN_B      = 33;
static constexpr int PIN_BTN_MENU   = 13;
static constexpr int PIN_BTN_SELECT = 27;
static constexpr int PIN_BTN_VOL    = 0;
static constexpr int PIN_BTN_START  = 39; // Input-only, external pull-up
static constexpr int PIN_JOY_X      = 34; // Analog: >3000 Left, 1200..2800 Right
static constexpr int PIN_JOY_Y      = 35; // Analog: >3000 Up,   1200..2800 Down
static constexpr int PIN_SPK_EN     = 25;
static constexpr int PIN_SPK_DAC    = 26;
static constexpr int PIN_BATT_ADC   = 36; // Built-in 1:1 battery voltage divider (Vbat = 2 * Vadc)
static constexpr int PIN_STATUS_LED = 2;

static constexpr int BL_PWM_CH      = 1;

// Calm, low-glare dark color palette (RGB565)
static constexpr uint16_t COL_BG         = 0x10A2; // Deep warm charcoal
static constexpr uint16_t COL_CARD       = 0x1925; // Soft slate card
static constexpr uint16_t COL_BORDER     = 0x31E8; // Subtle muted outline
static constexpr uint16_t COL_ACCENT     = 0x2C69; // Gentle sage green
static constexpr uint16_t COL_GOLD       = 0xDDCA; // Warm muted gold
static constexpr uint16_t COL_TEXT       = 0xE71C; // Soft warm cream
static constexpr uint16_t COL_MUTED      = 0x8C71; // Muted gray
static constexpr uint16_t COL_BADGE_MK   = 0x2328; // Muted teal (Makki)
static constexpr uint16_t COL_BADGE_MD   = 0x4A69; // Muted amber (Madani)
static constexpr uint16_t COL_PLAY_BG    = 0x1B87; // Soft forest green (playing)
static constexpr uint16_t COL_WARN_BG    = 0x5246; // Soft warm ochre (connecting)
static constexpr uint16_t COL_BATT_LOW   = 0xC248; // Soft coral red (low battery)

TFT_eSPI tft = TFT_eSPI();

// Brightness levels (starts very dim for a 5-year-old's eyes)
static constexpr uint8_t BRIGHTNESS_LEVELS[] = { 0, 14, 34, 78 };
static int brightnessIdx = 1; // DIM by default

// 5 granular logarithmic volume levels + MUTE (tailored to ODROID-GO PAM8304A amp)
static constexpr float SOUND_GAINS[] = { 0.00f, 0.06f, 0.13f, 0.24f, 0.45f, 0.80f };
static constexpr int SOUND_LEVEL_COUNT = sizeof(SOUND_GAINS) / sizeof(SOUND_GAINS[0]);
static volatile int soundLevel = 2; // Start at Level 2/5 (gentle soft volume)

// Battery state (polled once every 30s on Core 1 -> ~0% CPU overhead)
static int batteryPct = 100;
static uint32_t lastBatteryRead = 0;

// Shared state between Core 1 (UI/Buttons) and Core 0 (Audio/Wi-Fi)
enum AudioState { AUDIO_IDLE = 0, AUDIO_CONNECTING = 1, AUDIO_PLAYING = 2, AUDIO_PAUSED = 3, AUDIO_ERROR = 4 };
static volatile AudioState audioState = AUDIO_IDLE;
static volatile bool audioPaused = false;
static volatile int playingSurah = -1;
static volatile bool uiNeedsRedraw = false;
static volatile bool uiTopBarDirty = false;
static volatile bool sdReady = false;
static volatile bool wifiConnected = false;

// Commands sent from Core 1 -> Core 0
enum AudioCmdType { CMD_NONE = 0, CMD_PLAY = 1, CMD_STOP = 2, CMD_WIFI_RECONNECT = 3, CMD_PAUSE_AUDIO_TASK = 4 };
static volatile AudioCmdType pendingCmd = CMD_NONE;
static volatile int pendingSurahIdx = 0;
static volatile bool abortAudioFlag = false;
static volatile bool audioTaskIdle = true;

// SPI bus mutex (TFT on CS=5 and microSD on CS=22 share SPI)
static SemaphoreHandle_t spiMutex = nullptr;

// UI-only state (Core 1)
static int currentSurah = 0; // 0..113
static bool showAyahs = false;
static uint32_t errorClearAt = 0;

// Wi-Fi config (loaded from NVS Preferences -> /wifi.txt on SD -> wifi_config.h)
static String wifiSsid = DEFAULT_WIFI_SSID;
static String wifiPass = DEFAULT_WIFI_PASS;
static Preferences prefs;

// On-device Wi-Fi Setup Portal (triggered with START button on Core 1)
static bool wifiPortalActive = false;
static WebServer* portalServer = nullptr;
static DNSServer* portalDns = nullptr;
static String portalSavedSsid = "";
static String portalSavedPass = "";
static bool portalGotCreds = false;

// Line buffer for fast RGB565 anti-aliased Arabic bitmap rendering
static uint16_t lineBuf[320];

// ------------------------------------------------------------
// ODROID-GO Dedicated Internal DAC Audio Output (Core 0)
// ------------------------------------------------------------
// Hardware wiring on ODROID-GO (PAM8304A Class-D amp):
//   GPIO 26 (DAC2 / I2S_DAC_CHANNEL_LEFT_EN) -> amp IN+ (audio waveform)
//   GPIO 25 (DAC1)                           -> amp /SD (active HIGH)
// Keeps GPIO25 LOW until the very first decoded audio sample arrives so there
// is zero Wi-Fi/buffer buzzing before playback starts!
class AudioOutputOdroidDAC : public AudioOutput {
public:
    AudioOutputOdroidDAC() {
        hertz = 44100;
        bps = 16;
        channels = 2;
        SetGain(SOUND_GAINS[2]);
    }
    ~AudioOutputOdroidDAC() override {
        stop();
    }

    bool SetRate(int hz) override {
        hertz = hz;
        if (i2sOn && hz > 0) {
            i2s_set_sample_rates(I2S_NUM_0, hz);
        }
        return true;
    }

    bool SetBitsPerSample(int bits) override {
        if (bits != 16 && bits != 8) return false;
        bps = bits;
        return true;
    }

    bool SetChannels(int ch) override {
        if (ch < 1 || ch > 2) return false;
        channels = ch;
        return true;
    }

    bool SetGain(float f) override {
        if (f < 0.0f) f = 0.0f;
        if (f > 1.0f) f = 1.0f;
        gainQ10 = (int32_t)(f * 1024.0f + 0.5f);
        AudioOutput::SetGain(f);
        if (i2sOn && ampActive && !paused) {
            gpio_set_level(GPIO_NUM_25, gainQ10 > 0 ? 1 : 0);
        }
        return true;
    }

    void setPaused(bool p) {
        if (paused == p) return;
        paused = p;
        if (!i2sOn) return;
        if (paused) {
            gpio_set_level(GPIO_NUM_25, 0);
            i2s_stop(I2S_NUM_0);
            i2s_zero_dma_buffer(I2S_NUM_0);
            dac_output_disable(DAC_CHANNEL_2);
            Serial.println("[Audio] PAUSED");
        } else {
            dac_output_enable(DAC_CHANNEL_2);
            i2s_set_dac_mode(I2S_DAC_CHANNEL_LEFT_EN);
            reclaimAmpPin(ampActive && gainQ10 > 0);
            i2s_start(I2S_NUM_0);
            Serial.println("[Audio] RESUMED");
        }
    }

    bool begin() override {
        if (i2sOn) return true;
        batchHead = 0;
        batchTail = 0;
        ampActive = false;
        paused = false;

        // Keep amp strictly OFF until first PCM sample arrives
        reclaimAmpPin(false);

        i2s_config_t cfg = {};
        cfg.mode = (i2s_mode_t)(I2S_MODE_MASTER | I2S_MODE_TX | I2S_MODE_DAC_BUILT_IN);
        cfg.sample_rate = hertz ? hertz : 44100;
        cfg.bits_per_sample = I2S_BITS_PER_SAMPLE_16BIT;
        cfg.channel_format = I2S_CHANNEL_FMT_RIGHT_LEFT;
        cfg.communication_format = I2S_COMM_FORMAT_STAND_MSB;
        cfg.intr_alloc_flags = ESP_INTR_FLAG_LEVEL1;
        cfg.dma_buf_count = 8;
        cfg.dma_buf_len = 256;
        cfg.use_apll = false; // Avoid ESP32 rev1 APLL buzzing on internal DAC
        cfg.tx_desc_auto_clear = true;
        cfg.fixed_mclk = 0;

        if (i2s_driver_install(I2S_NUM_0, &cfg, 0, nullptr) != ESP_OK) {
            return false;
        }
        i2s_set_pin(I2S_NUM_0, nullptr);
        i2s_set_dac_mode(I2S_DAC_CHANNEL_LEFT_EN); // DAC2 (GPIO26) ONLY
        i2s_zero_dma_buffer(I2S_NUM_0);
        reclaimAmpPin(false);

        i2sOn = true;
        return true;
    }

    bool ConsumeSample(int16_t sample[2]) override {
        if (!i2sOn || abortAudioFlag) return false;

        // Immediately honor pause even mid-MP3-frame!
        if (audioPaused) {
            setPaused(true);
            while (audioPaused && !abortAudioFlag) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            if (abortAudioFlag) return false;
            setPaused(false);
        }

        // Lazily unmute amp only once real PCM samples are flowing!
        if (!ampActive) {
            ampActive = true;
            gpio_set_level(GPIO_NUM_25, gainQ10 > 0 ? 1 : 0);
        }

        if (batchTail >= BATCH_LEN) {
            if (!flushBatch()) return false;
        }

        int16_t ms[2] = { sample[0], sample[1] };
        MakeSampleStereo16(ms);
        int32_t mono = ((int32_t)ms[LEFTCHANNEL] + (int32_t)ms[RIGHTCHANNEL]) >> 1;
        int32_t scaled = (mono * gainQ10) >> 10;
        if (scaled < -32767) scaled = -32767;
        else if (scaled > 32767) scaled = 32767;
        uint16_t u = (uint16_t)(scaled + 32768);
        batch[batchTail++] = ((uint32_t)u << 16) | (uint32_t)u;

        if (batchTail >= BATCH_LEN) {
            flushBatch();
        }
        return true;
    }

    bool stop() override {
        if (!i2sOn) {
            reclaimAmpPin(false);
            return false;
        }
        // Mute amp first for pop-free stop
        ampActive = false;
        paused = false;
        gpio_set_level(GPIO_NUM_25, 0);
        i2s_zero_dma_buffer(I2S_NUM_0);
        i2s_set_dac_mode(I2S_DAC_CHANNEL_DISABLE);
        dac_output_disable(DAC_CHANNEL_2);
        i2s_driver_uninstall(I2S_NUM_0);
        reclaimAmpPin(false);
        i2sOn = false;
        batchHead = 0;
        batchTail = 0;
        return true;
    }

private:
    static constexpr int BATCH_LEN = 64;
    uint32_t batch[BATCH_LEN];
    int batchHead = 0;
    int batchTail = 0;
    bool i2sOn = false;
    bool ampActive = false;
    bool paused = false;
    volatile int32_t gainQ10 = 133;

    static void reclaimAmpPin(bool high) {
        dac_output_disable(DAC_CHANNEL_1);
        rtc_gpio_deinit(GPIO_NUM_25);
        gpio_reset_pin(GPIO_NUM_25);
        gpio_set_direction(GPIO_NUM_25, GPIO_MODE_OUTPUT);
        gpio_set_level(GPIO_NUM_25, high ? 1 : 0);
    }

    bool flushBatch() {
        int remaining = batchTail - batchHead;
        if (remaining <= 0) {
            batchHead = 0;
            batchTail = 0;
            return true;
        }
        size_t written = 0;
        // Short 20ms timeout yields Core 0 cleanly without blocking abort checks
        i2s_write(I2S_NUM_0, &batch[batchHead], remaining * sizeof(uint32_t), &written, pdMS_TO_TICKS(20));
        int words = written / sizeof(uint32_t);
        batchHead += words;
        if (batchHead >= batchTail) {
            batchHead = 0;
            batchTail = 0;
            return true;
        }
        return false;
    }
};

// ------------------------------------------------------------
// Fast HTTP Stream Source with Instant ID3v2 Album-Art Skip
// ------------------------------------------------------------
// cdn.islamic.network MP3s embed ~589 KB of album art in an ID3v2 header.
// Probing bytes 0..9 and requesting Range: bytes=<id3_end>- skips all 589 KB
// in ~80 ms so Mishary Alafasy starts playing almost immediately!
class AudioFileSourceFastHTTP : public AudioFileSource {
public:
    AudioFileSourceFastHTTP() = default;
    ~AudioFileSourceFastHTTP() override { close(); }

    bool open(const char* url) override {
        close();
        if (abortAudioFlag) return false;
        savedUrl = url;

        // Step 1: Tiny 10-byte Range probe to detect & skip huge ID3v2 album art
        uint32_t startOffset = 0;
        {
            WiFiClient probeClient;
            HTTPClient probeHttp;
            probeHttp.setConnectTimeout(4000);
            probeHttp.setTimeout(4000);
            if (probeHttp.begin(probeClient, savedUrl)) {
                probeHttp.addHeader("Range", "bytes=0-9");
                int code = probeHttp.GET();
                if (code == HTTP_CODE_PARTIAL_CONTENT || code == HTTP_CODE_OK) {
                    WiFiClient* st = probeHttp.getStreamPtr();
                    uint8_t hdr[10] = {};
                    int got = 0;
                    uint32_t t0 = millis();
                    while (got < 10 && !abortAudioFlag && (millis() - t0) < 2500) {
                        int av = st->available();
                        if (av > 0) {
                            int n = st->read(hdr + got, min(av, 10 - got));
                            if (n > 0) got += n;
                        } else {
                            vTaskDelay(pdMS_TO_TICKS(5));
                        }
                    }
                    if (got == 10 && hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3') {
                        uint32_t id3Len = ((uint32_t)(hdr[6] & 0x7F) << 21) |
                                          ((uint32_t)(hdr[7] & 0x7F) << 14) |
                                          ((uint32_t)(hdr[8] & 0x7F) << 7)  |
                                           (uint32_t)(hdr[9] & 0x7F);
                        startOffset = 10 + id3Len;
                        Serial.printf("[Audio] Skipping %u bytes of ID3v2 tag\n", startOffset);
                    }
                }
                probeHttp.end();
            }
        }
        if (abortAudioFlag) return false;

        // Step 2: Open main audio stream directly at first MP3 frame
        return openFromOffset(startOffset);
    }

    uint32_t read(void* data, uint32_t len) override {
        return readImpl(data, len, false);
    }

    uint32_t readNonBlock(void* data, uint32_t len) override {
        return readImpl(data, len, true);
    }

    bool seek(int32_t, int) override { return false; }

    bool close() override {
        http.end();
        opened = false;
        return true;
    }

    bool isOpen() override { return opened && http.connected(); }
    uint32_t getSize() override { return totalLen; }
    uint32_t getPos() override { return pos; }

private:
    WiFiClient client;
    HTTPClient http;
    String savedUrl;
    bool opened = false;
    uint32_t baseOffset = 0;
    uint32_t totalLen = 0;
    uint32_t pos = 0;

    bool openFromOffset(uint32_t offset) {
        http.end();
        http.setConnectTimeout(5000);
        http.setTimeout(5000);
        if (!http.begin(client, savedUrl)) return false;
        if (offset > 0) {
            char rng[40];
            snprintf(rng, sizeof(rng), "bytes=%u-", offset);
            http.addHeader("Range", rng);
        }
        int code = http.GET();
        if (code != HTTP_CODE_OK && code != HTTP_CODE_PARTIAL_CONTENT) {
            Serial.printf("[Audio] HTTP GET failed: %d\n", code);
            http.end();
            return false;
        }
        baseOffset = offset;
        pos = 0;
        int sz = http.getSize();
        totalLen = (sz > 0) ? (uint32_t)sz : 0;
        opened = true;
        Serial.printf("[Audio] Stream open (HTTP %d, %u bytes)\n", code, totalLen);
        return true;
    }

    uint32_t readImpl(void* data, uint32_t len, bool nonBlock) {
        if (!opened || abortAudioFlag) return 0;
        if (totalLen > 0 && pos >= totalLen) return 0;
        if (totalLen > 0 && len > (totalLen - pos)) len = totalLen - pos;

        WiFiClient* st = http.getStreamPtr();
        if (!st) return 0;

        if (!nonBlock) {
            uint32_t t0 = millis();
            while (st->available() == 0 && !abortAudioFlag) {
                if (!http.connected() || (millis() - t0) > 4000) {
                    // Attempt one seamless range reconnect at current byte offset
                    if (!abortAudioFlag && openFromOffset(baseOffset + pos)) {
                        st = http.getStreamPtr();
                        t0 = millis();
                        continue;
                    }
                    return 0;
                }
                vTaskDelay(pdMS_TO_TICKS(5));
            }
        }
        if (abortAudioFlag) return 0;

        int av = st->available();
        if (av <= 0) return 0;
        int toRead = (av < (int)len) ? av : (int)len;
        int got = st->read(reinterpret_cast<uint8_t*>(data), toRead);
        if (got > 0) {
            pos += got;
            return (uint32_t)got;
        }
        return 0;
    }
};

// Thread-safe SD source (locks SPI bus around SD reads so TFT & SD never collide)
class AudioFileSourceSDMutex : public AudioFileSource {
public:
    explicit AudioFileSourceSDMutex(const char* path) { open(path); }
    ~AudioFileSourceSDMutex() override { close(); }

    bool open(const char* path) override {
        close();
        xSemaphoreTake(spiMutex, portMAX_DELAY);
        f = SD.open(path, FILE_READ);
        xSemaphoreGive(spiMutex);
        return (bool)f;
    }

    uint32_t read(void* data, uint32_t len) override {
        if (!f || abortAudioFlag) return 0;
        xSemaphoreTake(spiMutex, portMAX_DELAY);
        uint32_t n = f.read(reinterpret_cast<uint8_t*>(data), len);
        xSemaphoreGive(spiMutex);
        return n;
    }

    bool seek(int32_t pos, int dir) override {
        if (!f) return false;
        xSemaphoreTake(spiMutex, portMAX_DELAY);
        bool ok = false;
        if (dir == SEEK_SET) ok = f.seek(pos);
        else if (dir == SEEK_CUR) ok = f.seek(f.position() + pos);
        else if (dir == SEEK_END) ok = f.seek(f.size() + pos);
        xSemaphoreGive(spiMutex);
        return ok;
    }

    bool close() override {
        if (!f) return true;
        xSemaphoreTake(spiMutex, portMAX_DELAY);
        f.close();
        xSemaphoreGive(spiMutex);
        return true;
    }

    bool isOpen() override { return (bool)f; }
    uint32_t getSize() override { return f ? f.size() : 0; }
    uint32_t getPos() override { return f ? f.position() : 0; }

private:
    File f;
};

// Debounced button edge tracking (Core 1) — 100ms debounce for ODROID-GO silicone domes
struct BtnState {
    bool prev = false;
    uint32_t lastChange = 0;
    bool pressed(bool raw) {
        uint32_t now = millis();
        if (raw != prev && (now - lastChange) > 100) {
            prev = raw;
            lastChange = now;
            return raw;
        }
        return false;
    }
};

static BtnState btnA, btnB, btnMenu, btnSelect, btnVol, btnStart;
static int prevJoyX = 0, prevJoyY = 0;
static uint32_t lastJoyMove = 0;

// ------------------------------------------------------------
// Fast 4-bit Anti-Aliased Arabic Bitmap Blitter (RGB565)
// ------------------------------------------------------------
static inline uint16_t blend565(uint16_t fg, uint16_t bg, uint8_t a4) {
    if (a4 == 0)  return bg;
    if (a4 == 15) return fg;
    uint16_t fgR = (fg >> 11) & 0x1F;
    uint16_t fgG = (fg >> 5)  & 0x3F;
    uint16_t fgB =  fg        & 0x1F;
    uint16_t bgR = (bg >> 11) & 0x1F;
    uint16_t bgG = (bg >> 5)  & 0x3F;
    uint16_t bgB =  bg        & 0x1F;
    uint16_t r = (fgR * a4 + bgR * (15 - a4)) / 15;
    uint16_t g = (fgG * a4 + bgG * (15 - a4)) / 15;
    uint16_t b = (fgB * a4 + bgB * (15 - a4)) / 15;
    return (r << 11) | (g << 5) | b;
}

static void drawArabicBitmap(const ArBitmap& bmp, int x, int y, uint16_t fg, uint16_t bg) {
    uint16_t lut[16];
    for (uint8_t a = 0; a < 16; a++) {
        lut[a] = blend565(fg, bg, a);
    }

    const uint8_t* ptr = ARABIC_BITMAP_BLOB + bmp.offset;
    uint16_t w = bmp.width;
    uint16_t h = bmp.height;
    uint16_t rowBytes = w / 2;

    tft.startWrite();
    tft.setAddrWindow(x, y, w, h);
    for (uint16_t row = 0; row < h; row++) {
        uint16_t col = 0;
        for (uint16_t bi = 0; bi < rowBytes; bi++) {
            uint8_t packed = pgm_read_byte(ptr++);
            lineBuf[col++] = lut[packed >> 4];
            lineBuf[col++] = lut[packed & 0x0F];
        }
        tft.pushColors(lineBuf, w, true);
    }
    tft.endWrite();
}

static void drawArabicCentered(const ArBitmap& bmp, int cx, int cy, uint16_t fg, uint16_t bg) {
    drawArabicBitmap(bmp, cx - (int)bmp.width / 2, cy - (int)bmp.height / 2, fg, bg);
}

// ------------------------------------------------------------
// Hardware & Wi-Fi Helpers
// ------------------------------------------------------------
static void applyBrightness() {
    ledcWrite(BL_PWM_CH, BRIGHTNESS_LEVELS[brightnessIdx]);
}

static void loadWifiFromSD() {
    if (!sdReady) return;
    xSemaphoreTake(spiMutex, portMAX_DELAY);
    bool exists = SD.exists("/wifi.txt");
    String s1, s2;
    if (exists) {
        File f = SD.open("/wifi.txt", FILE_READ);
        if (f) {
            s1 = f.readStringUntil('\n');
            s2 = f.readStringUntil('\n');
            f.close();
        }
    }
    xSemaphoreGive(spiMutex);
    s1.trim();
    s2.trim();
    if (s1.length() > 0) {
        wifiSsid = s1;
        wifiPass = s2;
    }
}

static void loadWifiConfig() {
    prefs.begin("qurango", true);
    String savedSsid = prefs.getString("ssid", "");
    String savedPass = prefs.getString("pass", "");
    prefs.end();
    if (savedSsid.length() > 0) {
        wifiSsid = savedSsid;
        wifiPass = savedPass;
    }
    loadWifiFromSD();
}

static void saveWifiConfig(const String& ssid, const String& pass) {
    wifiSsid = ssid;
    wifiPass = pass;
    prefs.begin("qurango", false);
    prefs.putString("ssid", ssid);
    prefs.putString("pass", pass);
    prefs.end();
}

static String htmlEscape(const String& in) {
    String out;
    out.reserve(in.length());
    for (size_t i = 0; i < in.length(); i++) {
        char c = in[i];
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else if (c == '"') out += "&quot;";
        else out += c;
    }
    return out;
}

static String resolveTargetSsid() {
    auto normalize = [](String s) {
        s.replace("\xE2\x80\x99", "");
        s.replace("\xE2\x80\x98", "");
        s.replace("'", "");
        s.replace(" ", "");
        s.toLowerCase();
        return s;
    };
    String want = normalize(wifiSsid);
    int n = WiFi.scanNetworks(false, false, false, 180);
    String matched = wifiSsid;
    for (int i = 0; i < n; i++) {
        String ssid = WiFi.SSID(i);
        if (normalize(ssid) == want) {
            matched = ssid;
            break;
        }
    }
    WiFi.scanDelete();
    return matched;
}

static bool ensureWifiConnectedCore0() {
    if (WiFi.status() == WL_CONNECTED) {
        wifiConnected = true;
        return true;
    }
    if (wifiSsid.length() == 0) return false;

    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);
    String target = resolveTargetSsid();
    if (abortAudioFlag) return false;

    Serial.printf("[WiFi] Connecting to '%s'...\n", target.c_str());
    WiFi.begin(target.c_str(), wifiPass.c_str());

    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - start) < 10000 && !abortAudioFlag) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    bool ok = (WiFi.status() == WL_CONNECTED);
    wifiConnected = ok;
    uiTopBarDirty = true;
    Serial.printf("[WiFi] %s (%s)\n", ok ? "CONNECTED" : "FAILED",
                  ok ? WiFi.localIP().toString().c_str() : "none");
    return ok;
}

// ------------------------------------------------------------
// Dedicated Core 0 Audio & Network Task (NEVER blocks UI!)
// ------------------------------------------------------------
static AudioOutputOdroidDAC* gAudioOut = nullptr;

static void requestStopAudio() {
    audioPaused = false;
    abortAudioFlag = true;
    pendingCmd = CMD_STOP;
}

static void requestPlaySurah(int surahIdx) {
    audioPaused = false;
    abortAudioFlag = true;
    pendingSurahIdx = surahIdx;
    pendingCmd = CMD_PLAY;
}

static void audioTaskLoop(void*) {
    // Background Wi-Fi connect at boot (UI is already live on Core 1!)
    if (wifiSsid.length() > 0) {
        if (ensureWifiConnectedCore0()) {
            WiFi.setSleep(true); // Save ~30-40% idle power until audio streams
        }
    }

    AudioFileSource* src = nullptr;
    AudioFileSourceBuffer* buf = nullptr;
    void* bufMem = nullptr;
    AudioGeneratorMP3* mp3 = nullptr;
    int lastSoundLevel = soundLevel;

    auto cleanup = [&]() {
        if (mp3) {
            if (mp3->isRunning()) mp3->stop();
            delete mp3;
            mp3 = nullptr;
        }
        if (buf) {
            delete buf;
            buf = nullptr;
        }
        if (bufMem) {
            free(bufMem);
            bufMem = nullptr;
        }
        if (src) {
            delete src;
            src = nullptr;
        }
        if (gAudioOut) {
            gAudioOut->stop();
            delete gAudioOut;
            gAudioOut = nullptr;
        }
        if (WiFi.status() == WL_CONNECTED) {
            WiFi.setSleep(true); // Re-enable Wi-Fi modem sleep when not streaming
        }
        playingSurah = -1;
    };

    for (;;) {
        // Sync live volume changes from Core 1
        int curVol = soundLevel;
        if (curVol != lastSoundLevel) {
            lastSoundLevel = curVol;
            if (gAudioOut) {
                gAudioOut->SetGain(SOUND_GAINS[curVol]);
            }
        }

        // Check commands from Core 1
        AudioCmdType cmd = pendingCmd;
        if (cmd != CMD_NONE) {
            pendingCmd = CMD_NONE;
            if (cmd == CMD_STOP || cmd == CMD_PAUSE_AUDIO_TASK) {
                cleanup();
                abortAudioFlag = false;
                if (audioState != AUDIO_IDLE) {
                    audioState = AUDIO_IDLE;
                    uiNeedsRedraw = true;
                }
                audioTaskIdle = true;
                if (cmd == CMD_PAUSE_AUDIO_TASK) {
                    while (wifiPortalActive) vTaskDelay(pdMS_TO_TICKS(50));
                }
                continue;
            }
            if (cmd == CMD_WIFI_RECONNECT) {
                cleanup();
                abortAudioFlag = false;
                audioTaskIdle = false;
                WiFi.disconnect(false);
                ensureWifiConnectedCore0();
                audioTaskIdle = true;
                continue;
            }
            if (cmd == CMD_PLAY) {
                int targetIdx = pendingSurahIdx;
                cleanup();
                abortAudioFlag = false;
                audioTaskIdle = false;

                const SurahMeta& s = SURAHS[targetIdx];
                audioState = AUDIO_CONNECTING;
                playingSurah = targetIdx;
                uiNeedsRedraw = true;

                // 1. Check offline microSD first
                char sdPath[32] = "";
                xSemaphoreTake(spiMutex, portMAX_DELAY);
                if (!sdReady) {
                    sdReady = SD.begin(PIN_SD_CS);
                }
                if (sdReady) {
                    snprintf(sdPath, sizeof(sdPath), "/surahs/%03d.mp3", s.number);
                    if (!SD.exists(sdPath)) {
                        snprintf(sdPath, sizeof(sdPath), "/%03d.mp3", s.number);
                        if (!SD.exists(sdPath)) sdPath[0] = '\0';
                    }
                }
                xSemaphoreGive(spiMutex);

                bool openedOk = false;
                if (sdPath[0] != '\0') {
                    auto* sdSrc = new AudioFileSourceSDMutex(sdPath);
                    src = sdSrc;
                    openedOk = sdSrc->isOpen();
                } else {
                    if (ensureWifiConnectedCore0() && !abortAudioFlag) {
                        WiFi.setSleep(false); // Low-latency Wi-Fi while streaming MP3
                        char url[128];
                        snprintf(url, sizeof(url), ALAFASY_URL_FMT, s.number);
                        auto* httpSrc = new AudioFileSourceFastHTTP();
                        src = httpSrc;
                        openedOk = httpSrc->open(url);
                        if (openedOk && !abortAudioFlag) {
                            // 8 KB buffer starts playback fast (<0.5s) while smoothing Wi-Fi jitter
                            uint32_t bsz = 8192;
                            bufMem = ps_malloc(bsz);
                            if (!bufMem) bufMem = malloc(bsz);
                            if (bufMem) {
                                buf = new AudioFileSourceBuffer(src, bufMem, bsz);
                            }
                        }
                    }
                }

                if (!openedOk || abortAudioFlag) {
                    bool wasAborted = abortAudioFlag;
                    cleanup();
                    abortAudioFlag = false;
                    audioState = wasAborted ? AUDIO_IDLE : AUDIO_ERROR;
                    uiNeedsRedraw = true;
                    audioTaskIdle = true;
                    continue;
                }

                gAudioOut = new AudioOutputOdroidDAC();
                gAudioOut->SetGain(SOUND_GAINS[soundLevel]);
                mp3 = new AudioGeneratorMP3();
                AudioFileSource* feed = buf ? static_cast<AudioFileSource*>(buf) : src;

                if (mp3->begin(feed, gAudioOut) && !abortAudioFlag) {
                    audioState = AUDIO_PLAYING;
                    uiNeedsRedraw = true;
                } else {
                    bool wasAborted = abortAudioFlag;
                    cleanup();
                    abortAudioFlag = false;
                    audioState = wasAborted ? AUDIO_IDLE : AUDIO_ERROR;
                    uiNeedsRedraw = true;
                    audioTaskIdle = true;
                }
                continue;
            }
        }

        // Pump MP3 decoding when playing, or sleep cleanly when paused
        if ((audioState == AUDIO_PLAYING || audioState == AUDIO_PAUSED) && mp3) {
            if (abortAudioFlag) {
                cleanup();
                abortAudioFlag = false;
                audioPaused = false;
                audioState = AUDIO_IDLE;
                uiNeedsRedraw = true;
                audioTaskIdle = true;
            } else if (audioPaused) {
                if (gAudioOut) gAudioOut->setPaused(true);
                if (WiFi.status() == WL_CONNECTED) WiFi.setSleep(true);
                vTaskDelay(pdMS_TO_TICKS(25));
            } else {
                if (WiFi.status() == WL_CONNECTED) WiFi.setSleep(false);
                if (gAudioOut) gAudioOut->setPaused(false);
                if (!mp3->isRunning() || !mp3->loop()) {
                    cleanup();
                    abortAudioFlag = false;
                    audioPaused = false;
                    audioState = AUDIO_IDLE;
                    uiNeedsRedraw = true;
                    audioTaskIdle = true;
                } else {
                    if (buf) buf->loop();
                    taskYIELD();
                }
            }
        } else {
            // Monitor passive Wi-Fi state changes
            bool w = (WiFi.status() == WL_CONNECTED);
            if (w != wifiConnected) {
                wifiConnected = w;
                uiTopBarDirty = true;
            }
            audioTaskIdle = true;
            vTaskDelay(pdMS_TO_TICKS(30));
        }
    }
}

// ------------------------------------------------------------
// On-Device Wi-Fi Setup Captive Portal (Core 1)
// ------------------------------------------------------------
static void drawWifiPortalScreen(const char* statusLine = "Join from your phone") {
    xSemaphoreTake(spiMutex, portMAX_DELAY);
    tft.fillScreen(COL_BG);
    tft.fillRect(0, 0, 320, 32, COL_CARD);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(COL_GOLD, COL_CARD);
    tft.drawString("WI-FI SETUP", 160, 16, 4);

    tft.fillRoundRect(16, 44, 288, 136, 10, COL_CARD);
    tft.drawRoundRect(16, 44, 288, 136, 10, COL_BORDER);

    tft.setTextColor(COL_MUTED, COL_CARD);
    tft.drawString("1. Connect phone to Wi-Fi:", 160, 66, 2);
    tft.setTextColor(COL_GOLD, COL_CARD);
    tft.drawString("Quran-GO-Setup", 160, 92, 4);

    tft.setTextColor(COL_MUTED, COL_CARD);
    tft.drawString("2. Open browser if needed:", 160, 126, 2);
    tft.setTextColor(COL_TEXT, COL_CARD);
    tft.drawString("http://192.168.4.1", 160, 150, 4);

    tft.setTextColor(COL_GOLD, COL_BG);
    tft.drawString(statusLine, 160, 200, 2);
    tft.setTextColor(COL_MUTED, COL_BG);
    tft.drawString("Press B to cancel", 160, 224, 2);
    xSemaphoreGive(spiMutex);
}

static void stopWifiPortal() {
    if (portalDns) {
        portalDns->stop();
        delete portalDns;
        portalDns = nullptr;
    }
    if (portalServer) {
        portalServer->stop();
        delete portalServer;
        portalServer = nullptr;
    }
    WiFi.softAPdisconnect(true);
    wifiPortalActive = false;
}

static void startWifiPortal() {
    wifiPortalActive = true;
    abortAudioFlag = true;
    pendingCmd = CMD_PAUSE_AUDIO_TASK;
    uint32_t t0 = millis();
    while (!audioTaskIdle && (millis() - t0) < 2000) delay(10);

    drawWifiPortalScreen("Scanning 2.4 GHz networks...");

    WiFi.mode(WIFI_AP_STA);
    WiFi.disconnect(false);
    int n = WiFi.scanNetworks(false, false, false, 200);
    String optionsHtml;
    for (int i = 0; i < n && i < 18; i++) {
        String s = WiFi.SSID(i);
        if (s.length() == 0) continue;
        String esc = htmlEscape(s);
        optionsHtml += "<option value=\"" + esc + "\">" + esc + " (" + String(WiFi.RSSI(i)) + " dBm)</option>";
    }
    WiFi.scanDelete();

    WiFi.softAP("Quran-GO-Setup");
    delay(150);

    portalDns = new DNSServer();
    portalDns->start(53, "*", WiFi.softAPIP());

    portalServer = new WebServer(80);
    portalGotCreds = false;

    String page =
        "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Quran-GO Wi-Fi</title>"
        "<style>body{font-family:sans-serif;background:#121619;color:#eae4d7;max-width:420px;margin:24px auto;padding:0 16px}"
        "h2{color:#ddc068}label{display:block;margin-top:14px;color:#aaa}select,input,button{width:100%;padding:12px;"
        "margin-top:6px;border-radius:8px;border:1px solid #38444d;background:#1d242a;color:#fff;font-size:16px;box-sizing:border-box}"
        "button{background:#2d6a4f;border:none;font-weight:bold;margin-top:20px;cursor:pointer}.note{font-size:13px;color:#999;margin-top:12px}</style>"
        "</head><body><h2>Quran-GO Wi-Fi Setup</h2>"
        "<form method='POST' action='/save'>"
        "<label>2.4 GHz Network (detected)</label><select id='sel' onchange=\"document.getElementById('ssid').value=this.value\">"
        "<option value=''>-- Choose a network --</option>" + optionsHtml + "</select>"
        "<label>Or type Wi-Fi Name (SSID)</label><input id='ssid' name='ssid' value='" + htmlEscape(wifiSsid) + "' required>"
        "<label>Password</label><input name='pass' type='password' placeholder='Wi-Fi password'>"
        "<button type='submit'>Save &amp; Connect</button>"
        "<p class='note'>Note: ESP32 supports 2.4 GHz Wi-Fi only (on iPhone, turn on Maximize Compatibility).</p>"
        "</form></body></html>";

    portalServer->on("/", HTTP_GET, [page]() {
        portalServer->send(200, "text/html; charset=utf-8", page);
    });
    portalServer->on("/save", HTTP_POST, []() {
        portalSavedSsid = portalServer->arg("ssid");
        portalSavedPass = portalServer->arg("pass");
        portalSavedSsid.trim();
        portalGotCreds = (portalSavedSsid.length() > 0);
        portalServer->send(200, "text/html; charset=utf-8",
            "<!doctype html><html><body style='font-family:sans-serif;background:#121619;color:#eae4d7;padding:30px;text-align:center'>"
            "<h2 style='color:#ddc068'>Saved!</h2><p>Connecting ODROID-GO to Wi-Fi now. You can close this page.</p></body></html>");
    });
    portalServer->onNotFound([page]() {
        portalServer->send(200, "text/html; charset=utf-8", page);
    });
    portalServer->begin();

    drawWifiPortalScreen("Join Quran-GO-Setup from phone");
}

// ------------------------------------------------------------
// Minimalist Vector Icons & Main Screen UI (Core 1, SPI-locked)
// ------------------------------------------------------------
static int readBatteryPercent() {
    uint32_t sumMv = 0;
    for (int i = 0; i < 8; i++) {
        sumMv += analogReadMilliVolts(PIN_BATT_ADC);
    }
    int vbatMv = (int)((sumMv / 8) * 2); // 1:1 voltage divider on ODROID-GO GPIO36
    int pct = (vbatMv - 3500) * 100 / (4150 - 3500);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

static void drawSpeakerIcon(int x, int y, int level, uint16_t col) {
    // Speaker cone
    tft.fillRect(x, y + 4, 3, 6, col);
    tft.fillTriangle(x + 3, y + 4, x + 8, y, x + 8, y + 13, col);
    if (level == 0) {
        // Muted X
        tft.drawLine(x + 12, y + 4, x + 18, y + 10, COL_MUTED);
        tft.drawLine(x + 18, y + 4, x + 12, y + 10, COL_MUTED);
    } else {
        // 5 granular stepped volume bars (levels 1..5)
        for (int i = 0; i < 5; i++) {
            uint16_t barCol = (i < level) ? COL_GOLD : COL_BORDER;
            int bh = 3 + i * 2;
            tft.fillRect(x + 12 + i * 5, y + 13 - bh, 3, bh, barCol);
        }
    }
}

static void drawBrightnessIcon(int x, int y, int level, uint16_t col) {
    tft.fillCircle(x + 4, y + 7, 3, col);
    for (int i = 0; i < 3; i++) {
        uint16_t c = (i < level) ? COL_GOLD : COL_BORDER;
        tft.fillRect(x + 10 + i * 4, y + 9 - i * 2, 2, 4 + i * 2, c);
    }
}

static void drawBatteryIcon(int x, int y, int pct) {
    uint16_t fillCol = (pct > 40) ? COL_ACCENT : ((pct > 20) ? COL_GOLD : COL_BATT_LOW);
    // Outer body + positive nub
    tft.drawRoundRect(x, y + 1, 24, 12, 2, COL_MUTED);
    tft.fillRect(x + 24, y + 4, 2, 6, COL_MUTED);
    // Inner fill bar (0..20 px)
    int w = (pct * 20 + 50) / 100;
    if (w < 1 && pct > 0) w = 1;
    if (w > 20) w = 20;
    if (w > 0) {
        tft.fillRect(x + 2, y + 3, w, 8, fillCol);
    }
}

static void drawSourceBadge(int x, int y) {
    uint16_t dotCol = (sdReady || wifiConnected) ? COL_ACCENT : COL_BORDER;
    tft.fillCircle(x, y + 7, 4, dotCol);
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(COL_MUTED, COL_CARD);
    if (sdReady)            tft.drawString("SD", x + 8, y + 7, 1);
    else if (wifiConnected) tft.drawString("WiFi", x + 8, y + 7, 1);
}

static void drawKeyBadge(int cx, int cy, const char* letter, uint16_t ringCol, uint16_t bgCol) {
    tft.fillCircle(cx, cy, 10, bgCol);
    tft.drawCircle(cx, cy, 10, ringCol);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(COL_TEXT, bgCol);
    tft.drawString(letter, cx, cy + 1, 2);
}

static void drawTopBarLocked() {
    const SurahMeta& s = SURAHS[currentSurah];
    tft.fillRect(0, 0, 320, 32, COL_CARD);

    uint16_t badgeCol = s.isMeccan ? COL_BADGE_MK : COL_BADGE_MD;
    tft.fillRoundRect(10, 4, 54, 24, 6, badgeCol);
    drawArabicCentered(s.isMeccan ? LBL_MAKKI : LBL_MADANI, 37, 16, COL_TEXT, badgeCol);

    drawSourceBadge(118, 9);
    drawSpeakerIcon(176, 9, soundLevel, soundLevel > 0 ? COL_TEXT : COL_MUTED);
    drawBrightnessIcon(238, 9, brightnessIdx, COL_GOLD);
    drawBatteryIcon(282, 9, batteryPct);
}

static void drawBottomPillsLocked() {
    const SurahMeta& s = SURAHS[currentSurah];
    AudioState st = audioState;
    int playIdx = playingSurah;

    // --- Left Pill: Button B -> Reveal / Hide Verse Count ---
    int lx = 12, ly = 194, lw = 144, lh = 38;
    if (showAyahs) {
        tft.fillRoundRect(lx, ly, lw, lh, 10, COL_ACCENT);
        drawKeyBadge(lx + 18, ly + 19, "B", COL_GOLD, COL_ACCENT);

        char numStr[8];
        snprintf(numStr, sizeof(numStr), "%d", s.ayahs);
        const ArBitmap& unitBmp = (s.ayahs <= 10) ? LBL_AYAT_PLUR : LBL_AYAT_SING;
        int numW = tft.textWidth(numStr, 4);
        int gap = 6;
        int totalW = numW + gap + unitBmp.width;
        int startX = lx + 30 + ((lw - 34) - totalW) / 2;

        tft.setTextDatum(ML_DATUM);
        tft.setTextColor(COL_TEXT, COL_ACCENT);
        tft.drawString(numStr, startX, ly + 20, 4);
        drawArabicBitmap(unitBmp, startX + numW + gap, ly + (lh - unitBmp.height) / 2, COL_TEXT, COL_ACCENT);
    } else {
        tft.fillRoundRect(lx, ly, lw, lh, 10, COL_CARD);
        tft.drawRoundRect(lx, ly, lw, lh, 10, COL_BORDER);
        drawKeyBadge(lx + 18, ly + 19, "B", COL_MUTED, COL_CARD);
        drawArabicCentered(LBL_SHOW_AYAT, lx + 86, ly + 19, COL_MUTED, COL_CARD);
    }

    // --- Right Pill: Button A -> Play / Pause / Resume (Hold A to Stop) ---
    int rx = 164, ry = 194, rw = 144, rh = 38;
    if (st == AUDIO_PLAYING && playIdx == currentSurah) {
        tft.fillRoundRect(rx, ry, rw, rh, 10, COL_PLAY_BG);
        tft.drawRoundRect(rx, ry, rw, rh, 10, COL_GOLD);
        // Pause bars icon (tap A to pause)
        tft.fillRect(rx + 14, ry + 12, 4, 14, COL_GOLD);
        tft.fillRect(rx + 21, ry + 12, 4, 14, COL_GOLD);
        drawArabicCentered(LBL_PLAYING, rx + 84, ry + 19, COL_TEXT, COL_PLAY_BG);
    } else if (st == AUDIO_PAUSED && playIdx == currentSurah) {
        tft.fillRoundRect(rx, ry, rw, rh, 10, COL_CARD);
        tft.drawRoundRect(rx, ry, rw, rh, 10, COL_GOLD);
        // Play triangle icon (tap A to resume)
        tft.fillTriangle(rx + 14, ry + 11, rx + 14, ry + 27, rx + 27, ry + 19, COL_GOLD);
        drawArabicCentered(LBL_PAUSED, rx + 84, ry + 19, COL_GOLD, COL_CARD);
    } else if (st == AUDIO_CONNECTING && playIdx == currentSurah) {
        tft.fillRoundRect(rx, ry, rw, rh, 10, COL_WARN_BG);
        drawArabicCentered(LBL_CONNECTING, rx + rw / 2, ry + 19, COL_TEXT, COL_WARN_BG);
    } else if (st == AUDIO_ERROR) {
        tft.fillRoundRect(rx, ry, rw, rh, 10, COL_CARD);
        tft.drawRoundRect(rx, ry, rw, rh, 10, COL_GOLD);
        drawArabicCentered(LBL_NO_AUDIO, rx + rw / 2, ry + 19, COL_GOLD, COL_CARD);
    } else {
        tft.fillRoundRect(rx, ry, rw, rh, 10, COL_CARD);
        tft.drawRoundRect(rx, ry, rw, rh, 10, COL_BORDER);
        tft.fillTriangle(rx + 14, ry + 11, rx + 14, ry + 27, rx + 27, ry + 19, COL_GOLD);
        drawArabicCentered(LBL_RECITER, rx + 84, ry + 19, COL_TEXT, COL_CARD);
    }
}

static void drawTopBar() {
    xSemaphoreTake(spiMutex, portMAX_DELAY);
    drawTopBarLocked();
    xSemaphoreGive(spiMutex);
}

static void drawBottomPills() {
    xSemaphoreTake(spiMutex, portMAX_DELAY);
    drawBottomPillsLocked();
    xSemaphoreGive(spiMutex);
}

static void drawUI() {
    const SurahMeta& s = SURAHS[currentSurah];
    xSemaphoreTake(spiMutex, portMAX_DELAY);
    tft.fillScreen(COL_BG);
    drawTopBarLocked();

    // Main Surah Card
    tft.fillRoundRect(12, 38, 296, 148, 12, COL_CARD);
    tft.drawRoundRect(12, 38, 296, 148, 12, COL_BORDER);

    // Big readable Surah Chapter Number (Font 6 = 48px bold digits), centered cleanly
    char numStr[8];
    snprintf(numStr, sizeof(numStr), "%d", s.number);
    tft.setTextDatum(TC_DATUM);
    tft.setTextColor(COL_GOLD, COL_CARD);
    tft.drawString(numStr, 160, 46, 6);

    tft.drawFastHLine(36, 101, 248, COL_BORDER);

    // Huge, crisp Mushaf Arabic Surah Name (no "Surah" prefix)
    drawArabicCentered(s.nameBmp, 160, 143, COL_TEXT, COL_CARD);

    drawBottomPillsLocked();
    xSemaphoreGive(spiMutex);
}

// ------------------------------------------------------------
// Input Reading (Core 1)
// ------------------------------------------------------------
static int readJoyAxis(int pin) {
    int v = analogRead(pin);
    if (v > 3000) return -1;      // Up (Y) or Left (X)
    if (v > 1200) return +1;      // Down (Y) or Right (X)
    return 0;
}

// ------------------------------------------------------------
// Setup & Core 1 UI Loop
// ------------------------------------------------------------
void setup() {
    Serial.begin(115200);
    spiMutex = xSemaphoreCreateMutex();

    // Keep blue status LED off
    pinMode(PIN_STATUS_LED, OUTPUT);
    digitalWrite(PIN_STATUS_LED, LOW);

    // Keep PAM8304A speaker amp strictly off at boot
    dac_output_disable(DAC_CHANNEL_1);
    rtc_gpio_deinit(GPIO_NUM_25);
    gpio_reset_pin(GPIO_NUM_25);
    gpio_set_direction(GPIO_NUM_25, GPIO_MODE_OUTPUT);
    gpio_set_level(GPIO_NUM_25, 0);

    // Buttons
    pinMode(PIN_BTN_A,      INPUT_PULLUP);
    pinMode(PIN_BTN_B,      INPUT_PULLUP);
    pinMode(PIN_BTN_MENU,   INPUT_PULLUP);
    pinMode(PIN_BTN_SELECT, INPUT_PULLUP);
    pinMode(PIN_BTN_VOL,    INPUT_PULLUP);
    pinMode(PIN_BTN_START,  INPUT); // GPIO 39 external pull-up

    // Low brightness PWM on backlight
    ledcSetup(BL_PWM_CH, 5000, 8);
    ledcAttachPin(PIN_TFT_BL, BL_PWM_CH);
    applyBrightness();

    // Display init (landscape right-side up for ODROID-GO)
    tft.init();
    tft.setRotation(3);
    tft.fillScreen(COL_BG);

    // Optional microSD init (and load saved Wi-Fi from NVS / SD / defaults)
    sdReady = SD.begin(PIN_SD_CS);
    loadWifiConfig();

    // Initial battery reading (GPIO 36 voltage divider)
    analogSetPinAttenuation(PIN_BATT_ADC, ADC_11db);
    batteryPct = readBatteryPercent();
    lastBatteryRead = millis();

    // Draw UI immediately (<0.5s boot!) before Wi-Fi connects in the background
    drawUI();

    // Launch dedicated Core 0 audio & network task (Core 1 stays 100% responsive!)
    xTaskCreatePinnedToCore(audioTaskLoop, "audio_task", 8192, nullptr, 2, nullptr, 0);
}

void loop() {
    // Handle on-device Wi-Fi Setup Captive Portal if active
    if (wifiPortalActive) {
        if (portalDns) portalDns->processNextRequest();
        if (portalServer) portalServer->handleClient();

        if (portalGotCreds) {
            delay(350);
            stopWifiPortal();
            saveWifiConfig(portalSavedSsid, portalSavedPass);
            pendingCmd = CMD_WIFI_RECONNECT;
            drawUI();
            return;
        }
        if (btnB.pressed(digitalRead(PIN_BTN_B) == LOW)) {
            stopWifiPortal();
            drawUI();
            return;
        }
        delay(5);
        return;
    }

    // Apply UI updates requested by Core 0 audio task
    if (uiNeedsRedraw) {
        uiNeedsRedraw = false;
        if (audioState == AUDIO_ERROR) {
            errorClearAt = millis() + 2500;
        }
        drawBottomPills();
    }
    if (uiTopBarDirty) {
        uiTopBarDirty = false;
        drawTopBar();
    }
    if (audioState == AUDIO_ERROR && errorClearAt > 0 && millis() >= errorClearAt) {
        errorClearAt = 0;
        audioState = AUDIO_IDLE;
        drawBottomPills();
    }

    // Read digital buttons (active LOW) — runs every 15ms, NEVER blocked by audio/Wi-Fi!
    bool pA      = btnA.pressed(digitalRead(PIN_BTN_A) == LOW);
    bool pB      = btnB.pressed(digitalRead(PIN_BTN_B) == LOW);
    bool pMenu   = btnMenu.pressed(digitalRead(PIN_BTN_MENU) == LOW);
    bool pSelect = btnSelect.pressed(digitalRead(PIN_BTN_SELECT) == LOW);
    bool pVol    = btnVol.pressed(digitalRead(PIN_BTN_VOL) == LOW);
    bool pStart  = btnStart.pressed(digitalRead(PIN_BTN_START) == LOW);

    // SELECT: cycle low brightness (OFF -> DIM -> LOW -> MED)
    if (pSelect) {
        brightnessIdx = (brightnessIdx + 1) % 4;
        applyBrightness();
        drawTopBar();
    }

    // MENU: instant screen OFF / ON toggle (great for audio-only listening)
    if (pMenu) {
        brightnessIdx = (brightnessIdx == 0) ? 1 : 0;
        applyBrightness();
        drawTopBar();
    }

    // Poll battery once every 30s (negligible <0.1ms cost, skips while actively streaming)
    if (audioState != AUDIO_PLAYING && (millis() - lastBatteryRead) > 30000) {
        lastBatteryRead = millis();
        int newPct = readBatteryPercent();
        if (abs(newPct - batteryPct) >= 3) {
            batteryPct = newPct;
            drawTopBar();
        }
    }

    // VOL: cycle MUTE + 5 granular logarithmic volume levels (0..5)
    if (pVol) {
        soundLevel = (soundLevel + 1) % SOUND_LEVEL_COUNT;
        if (gAudioOut) {
            gAudioOut->SetGain(SOUND_GAINS[soundLevel]);
        }
        Serial.printf("[BTN] VOL -> level %d/%d (gain=%.2f)\n", soundLevel, SOUND_LEVEL_COUNT - 1, SOUND_GAINS[soundLevel]);
        drawTopBar();
    }

    // START: open on-device Wi-Fi Setup Portal ("Quran-GO-Setup")
    if (pStart) {
        startWifiPortal();
        return;
    }

    // B: toggle showing the number of verses (ayahs) — instant even while playing!
    if (pB) {
        showAyahs = !showAyahs;
        drawBottomPills();
    }

    // A: Tap = Play / Pause / Resume (250ms cooldown); Hold (~0.7s) = Stop & reset to start
    static uint32_t aDownSince = 0;
    static uint32_t aLastAction = 0;
    static bool aLongHandled = false;
    bool aRawDown = (digitalRead(PIN_BTN_A) == LOW);
    if (pA && (millis() - aLastAction) > 250) {
        aDownSince = millis();
        aLastAction = aDownSince;
        aLongHandled = false;
        AudioState st = audioState;
        Serial.printf("[BTN] A pressed (state=%d, playing=%d, cur=%d)\n", (int)st, (int)playingSurah, currentSurah);
        if (st == AUDIO_PLAYING && playingSurah == currentSurah) {
            audioPaused = true;
            audioState = AUDIO_PAUSED;
            drawBottomPills();
        } else if (st == AUDIO_PAUSED && playingSurah == currentSurah) {
            audioPaused = false;
            audioState = AUDIO_PLAYING;
            drawBottomPills();
        } else if (st == AUDIO_CONNECTING && playingSurah == currentSurah) {
            requestStopAudio();
            audioState = AUDIO_IDLE;
            drawBottomPills();
        } else {
            requestPlaySurah(currentSurah);
            audioState = AUDIO_CONNECTING;
            playingSurah = currentSurah;
            drawBottomPills();
        }
    } else if (aRawDown && !aLongHandled && aDownSince > 0 && (millis() - aDownSince) > 700) {
        aLongHandled = true;
        Serial.println("[BTN] A long-press -> STOP");
        if (audioState == AUDIO_PLAYING || audioState == AUDIO_PAUSED || audioState == AUDIO_CONNECTING) {
            requestStopAudio();
            audioState = AUDIO_IDLE;
            drawBottomPills();
        }
    } else if (!aRawDown) {
        aDownSince = 0;
        aLongHandled = false;
    }

    // D-Pad navigation: Up/Down = +/- 1 Surah, Left/Right = +/- 10 Surahs
    int jx = readJoyAxis(PIN_JOY_X);
    int jy = readJoyAxis(PIN_JOY_Y);
    uint32_t now = millis();

    bool moveX = (jx != 0) && (jx != prevJoyX || (now - lastJoyMove) > 220);
    bool moveY = (jy != 0) && (jy != prevJoyY || (now - lastJoyMove) > 220);
    prevJoyX = jx;
    prevJoyY = jy;

    if (moveX || moveY) {
        lastJoyMove = now;
        if (moveY) {
            currentSurah = (currentSurah + jy + 114) % 114;
        } else if (moveX) {
            currentSurah = (currentSurah + jx * 10 + 114) % 114;
        }
        showAyahs = false;
        drawUI();
    }

    delay(15);
}
