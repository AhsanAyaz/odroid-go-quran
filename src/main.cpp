#include <Arduino.h>
#include <SPI.h>
#include <SD.h>
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <TFT_eSPI.h>
#include <driver/i2s.h>
#include <driver/dac.h>
#include <driver/gpio.h>
#include <driver/rtc_io.h>

#include <AudioFileSourceSD.h>
#include <AudioFileSourceHTTPStream.h>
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

TFT_eSPI tft = TFT_eSPI();

// Brightness levels (starts very dim for a 5-year-old's eyes)
static constexpr uint8_t BRIGHTNESS_LEVELS[] = { 0, 14, 34, 78 };
static int brightnessIdx = 1; // DIM by default

// Sound levels: 0=MUTE, 1=SOFT, 2=MED, 3=LOUD (starts SOFT; >=0.35 keeps 8-bit DAC clean)
static constexpr float SOUND_GAINS[] = { 0.0f, 0.35f, 0.65f, 1.0f };
static int soundLevel = 1;

// App state
static int currentSurah = 0; // 0..113
static bool showAyahs = false;
static bool sdReady = false;

enum AudioState { AUDIO_IDLE, AUDIO_CONNECTING, AUDIO_PLAYING, AUDIO_ERROR };
static AudioState audioState = AUDIO_IDLE;
static uint32_t errorClearAt = 0;

// Wi-Fi config (loaded from NVS Preferences -> /wifi.txt on SD -> wifi_config.h)
static String wifiSsid = DEFAULT_WIFI_SSID;
static String wifiPass = DEFAULT_WIFI_PASS;
static Preferences prefs;

// On-device Wi-Fi Setup Portal (triggered with START button)
static bool wifiPortalActive = false;
static WebServer* portalServer = nullptr;
static DNSServer* portalDns = nullptr;
static String portalSavedSsid = "";
static String portalSavedPass = "";
static bool portalGotCreds = false;

// ------------------------------------------------------------
// ODROID-GO Dedicated Internal DAC Audio Output
// ------------------------------------------------------------
// Hardware wiring on ODROID-GO (PAM8304A Class-D amp):
//   GPIO 26 (DAC2 / I2S_DAC_CHANNEL_LEFT_EN) -> amp IN+ (audio waveform)
//   GPIO 25 (DAC1)                           -> amp /SD (shutdown/enable, active HIGH)
// Standard ESP8266Audio AudioOutputI2S calls i2s_set_dac_mode(I2S_DAC_CHANNEL_BOTH_EN)
// (which hijacks GPIO25 into RTC analog mode so digitalWrite cannot re-enable the amp)
// and enables APLL (which causes buzzing on ESP32 rev1 internal DAC).
class AudioOutputOdroidDAC : public AudioOutput {
public:
    AudioOutputOdroidDAC() {
        hertz = 44100;
        bps = 16;
        channels = 2;
        SetGain(0.35f);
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
        AudioOutput::SetGain(f);
        if (i2sOn) {
            gpio_set_level(GPIO_NUM_25, gainF2P6 > 0 ? 1 : 0);
        }
        return true;
    }

    bool begin() override {
        if (i2sOn) return true;
        batchHead = 0;
        batchTail = 0;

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
        // Enable ONLY DAC2 (GPIO26); leave DAC1 (GPIO25) completely free for amp /SD
        i2s_set_dac_mode(I2S_DAC_CHANNEL_LEFT_EN);
        i2s_zero_dma_buffer(I2S_NUM_0);

        // Explicitly reclaim GPIO25 from RTC/DAC domain and drive PAM8304A /SD HIGH
        dac_output_disable(DAC_CHANNEL_1);
        rtc_gpio_deinit(GPIO_NUM_25);
        gpio_reset_pin(GPIO_NUM_25);
        gpio_set_direction(GPIO_NUM_25, GPIO_MODE_OUTPUT);
        gpio_set_level(GPIO_NUM_25, gainF2P6 > 0 ? 1 : 0);

        i2sOn = true;
        return true;
    }

    bool ConsumeSample(int16_t sample[2]) override {
        if (!i2sOn) return false;

        // Flush pending batch first if full
        if (batchTail >= BATCH_LEN) {
            if (!flushBatchNonBlock()) return false;
        }

        int16_t ms[2] = { sample[0], sample[1] };
        MakeSampleStereo16(ms);
        int16_t mono = (int16_t)(((int32_t)ms[LEFTCHANNEL] + (int32_t)ms[RIGHTCHANNEL]) >> 1);
        int16_t amp  = Amplify(mono);
        // ESP32 built-in 8-bit DAC takes unsigned 16-bit (upper 8 bits), midscale = 0x8000
        uint16_t u = (uint16_t)((int32_t)amp + 32768);
        batch[batchTail++] = ((uint32_t)u << 16) | (uint32_t)u;

        if (batchTail >= BATCH_LEN) {
            flushBatchNonBlock();
        }
        return true;
    }

    bool stop() override {
        if (!i2sOn) return false;
        // Mute PAM8304A amp first to prevent speaker pop
        gpio_set_level(GPIO_NUM_25, 0);
        i2s_zero_dma_buffer(I2S_NUM_0);
        i2s_set_dac_mode(I2S_DAC_CHANNEL_DISABLE);
        dac_output_disable(DAC_CHANNEL_2);
        i2s_driver_uninstall(I2S_NUM_0);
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

    bool flushBatchNonBlock() {
        int remaining = batchTail - batchHead;
        if (remaining <= 0) {
            batchHead = 0;
            batchTail = 0;
            return true;
        }
        size_t written = 0;
        i2s_write(I2S_NUM_0, &batch[batchHead], remaining * sizeof(uint32_t), &written, 0);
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

// Audio objects
static AudioFileSource*       audioSrc = nullptr;
static AudioFileSourceBuffer* audioBuf = nullptr;
static void*                  audioBufMem = nullptr;
static AudioGeneratorMP3*     mp3Gen   = nullptr;
static AudioOutputOdroidDAC*  mp3Out   = nullptr;
static int playingSurah = -1;
static uint32_t lastInputPoll = 0;

// Line buffer for fast RGB565 anti-aliased Arabic bitmap rendering
static uint16_t lineBuf[320];

// Debounced button edge tracking
struct BtnState {
    bool prev = false;
    uint32_t lastChange = 0;
    bool pressed(bool raw) {
        uint32_t now = millis();
        if (raw != prev && (now - lastChange) > 35) {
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
    // Precompute 16-entry color lookup table for this fg/bg pair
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
    int x = cx - (int)bmp.width / 2;
    int y = cy - (int)bmp.height / 2;
    drawArabicBitmap(bmp, x, y, fg, bg);
}

// ------------------------------------------------------------
// Hardware & Audio Helpers
// ------------------------------------------------------------
static void applyBrightness() {
    ledcWrite(BL_PWM_CH, BRIGHTNESS_LEVELS[brightnessIdx]);
}

static void loadWifiFromSD() {
    if (!sdReady || !SD.exists("/wifi.txt")) return;
    File f = SD.open("/wifi.txt", FILE_READ);
    if (!f) return;
    String s1 = f.readStringUntil('\n');
    String s2 = f.readStringUntil('\n');
    f.close();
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

static void drawWifiPortalScreen(const char* statusLine = "Join from your phone") {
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

static void stopAudio();

static void startWifiPortal() {
    stopAudio();
    drawWifiPortalScreen("Scanning 2.4 GHz networks...");

    // Scan available 2.4 GHz networks before starting AP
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

    wifiPortalActive = true;
    drawWifiPortalScreen("Join Quran-GO-Setup from phone");
}

static void stopAudio() {
    if (mp3Gen) {
        if (mp3Gen->isRunning()) mp3Gen->stop();
        delete mp3Gen;
        mp3Gen = nullptr;
    }
    if (audioBuf) {
        delete audioBuf;
        audioBuf = nullptr;
    }
    if (audioBufMem) {
        free(audioBufMem);
        audioBufMem = nullptr;
    }
    if (audioSrc) {
        delete audioSrc;
        audioSrc = nullptr;
    }
    if (mp3Out) {
        delete mp3Out;
        mp3Out = nullptr;
    }
    dac_output_disable(DAC_CHANNEL_1);
    rtc_gpio_deinit(GPIO_NUM_25);
    gpio_reset_pin(GPIO_NUM_25);
    gpio_set_direction(GPIO_NUM_25, GPIO_MODE_OUTPUT);
    gpio_set_level(GPIO_NUM_25, 0);
    audioState = AUDIO_IDLE;
    playingSurah = -1;
}

static bool prevWifiConnected = false;

static String resolveTargetSsid() {
    // Handle iOS curly-apostrophe (U+2019) & capitalization differences (e.g. "Ahsan’s iPhone" vs "Ahsan's Iphone")
    auto normalize = [](String s) {
        s.replace("\xE2\x80\x99", "");
        s.replace("\xE2\x80\x98", "");
        s.replace("'", "");
        s.replace(" ", "");
        s.toLowerCase();
        return s;
    };
    String want = normalize(wifiSsid);
    int n = WiFi.scanNetworks(false, false, false, 200);
    Serial.printf("[WiFi] Scanned %d 2.4GHz networks\n", n);
    String matched = wifiSsid;
    for (int i = 0; i < n; i++) {
        String ssid = WiFi.SSID(i);
        Serial.printf("  - '%s' (%d dBm)\n", ssid.c_str(), WiFi.RSSI(i));
        if (normalize(ssid) == want) {
            matched = ssid;
        }
    }
    WiFi.scanDelete();
    return matched;
}

static bool ensureWifiConnected() {
    if (WiFi.status() == WL_CONNECTED) return true;
    if (wifiSsid.length() == 0) return false;

    WiFi.mode(WIFI_STA);
    String target = resolveTargetSsid();
    Serial.printf("[WiFi] Connecting to '%s'...\n", target.c_str());
    WiFi.begin(target.c_str(), wifiPass.c_str());

    uint32_t start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - start) < 12000) {
        delay(100);
    }
    bool ok = (WiFi.status() == WL_CONNECTED);
    Serial.printf("[WiFi] %s (IP: %s)\n", ok ? "CONNECTED" : "FAILED",
                  ok ? WiFi.localIP().toString().c_str() : "none");
    return ok;
}

static void drawUI(); // forward declaration

static void startSurahAudio(int surahIdx) {
    stopAudio();
    const SurahMeta& s = SURAHS[surahIdx];

    // 1. Try offline microSD first
    if (!sdReady) {
        sdReady = SD.begin(PIN_SD_CS);
        if (sdReady) loadWifiFromSD();
    }

    char sdPath[32] = "";
    if (sdReady) {
        snprintf(sdPath, sizeof(sdPath), "/surahs/%03d.mp3", s.number);
        if (!SD.exists(sdPath)) {
            snprintf(sdPath, sizeof(sdPath), "/%03d.mp3", s.number);
            if (!SD.exists(sdPath)) {
                sdPath[0] = '\0';
            }
        }
    }

    bool useSD = (sdPath[0] != '\0');
    if (useSD) {
        audioSrc = new AudioFileSourceSD(sdPath);
    } else {
        // 2. Fall back to Wi-Fi streaming (Mishary Rashid Alafasy)
        audioState = AUDIO_CONNECTING;
        drawUI();
        if (!ensureWifiConnected()) {
            audioState = AUDIO_ERROR;
            errorClearAt = millis() + 2500;
            drawUI();
            return;
        }
        WiFi.setSleep(false); // Prevent Wi-Fi DTIM sleep stalls during MP3 streaming
        char url[128];
        snprintf(url, sizeof(url), ALAFASY_URL_FMT, s.number);
        auto* httpSrc = new AudioFileSourceHTTPStream(url);
        httpSrc->SetReconnect(3, 500);
        audioSrc = httpSrc;
        // Prefer 32 KB buffer in ODROID-GO's 4 MB PSRAM for glitch-free streaming
        uint32_t bufBytes = 32768;
        audioBufMem = ps_malloc(bufBytes);
        if (!audioBufMem) {
            bufBytes = 16384;
            audioBufMem = malloc(bufBytes);
        }
        if (audioBufMem) {
            audioBuf = new AudioFileSourceBuffer(audioSrc, audioBufMem, bufBytes);
        }
    }

    mp3Out = new AudioOutputOdroidDAC();
    mp3Out->SetGain(SOUND_GAINS[soundLevel]);

    mp3Gen = new AudioGeneratorMP3();
    AudioFileSource* feed = audioBuf ? static_cast<AudioFileSource*>(audioBuf) : audioSrc;

    if (mp3Gen->begin(feed, mp3Out)) {
        audioState = AUDIO_PLAYING;
        playingSurah = surahIdx;
    } else {
        stopAudio();
        audioState = AUDIO_ERROR;
        errorClearAt = millis() + 2500;
    }
    drawUI();
}

// ------------------------------------------------------------
// Minimalist Vector Icons
// ------------------------------------------------------------
static void drawSpeakerIcon(int x, int y, int level, uint16_t col) {
    // Speaker body
    tft.fillRect(x, y + 4, 4, 6, col);
    tft.fillTriangle(x + 4, y + 4, x + 9, y, x + 9, y + 13, col);
    if (level == 0) {
        // X for muted
        tft.drawLine(x + 12, y + 4, x + 17, y + 9, COL_MUTED);
        tft.drawLine(x + 17, y + 4, x + 12, y + 9, COL_MUTED);
    } else {
        // Sound waves
        if (level >= 1) tft.drawFastVLine(x + 12, y + 5, 4, col);
        if (level >= 2) tft.drawFastVLine(x + 15, y + 3, 8, col);
        if (level >= 3) tft.drawFastVLine(x + 18, y + 1, 12, col);
    }
}

static void drawBrightnessIcon(int x, int y, int level, uint16_t col) {
    // Soft sun dot + indicator bars
    tft.fillCircle(x + 5, y + 7, 3, col);
    for (int i = 0; i < 3; i++) {
        uint16_t c = (i < level) ? COL_GOLD : COL_BORDER;
        tft.fillRect(x + 12 + i * 5, y + 9 - i * 2, 3, 4 + i * 2, c);
    }
}

static void drawSourceBadge(int x, int y) {
    bool hasWifi = (WiFi.status() == WL_CONNECTED);
    uint16_t dotCol = (sdReady || hasWifi) ? COL_ACCENT : COL_BORDER;
    tft.fillCircle(x, y + 7, 4, dotCol);
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(COL_MUTED, COL_CARD);
    if (sdReady)       tft.drawString("SD", x + 8, y + 7, 1);
    else if (hasWifi)  tft.drawString("WiFi", x + 8, y + 7, 1);
}

static void drawKeyBadge(int cx, int cy, const char* letter, uint16_t ringCol, uint16_t bgCol) {
    tft.fillCircle(cx, cy, 10, bgCol);
    tft.drawCircle(cx, cy, 10, ringCol);
    tft.setTextDatum(MC_DATUM);
    tft.setTextColor(COL_TEXT, bgCol);
    tft.drawString(letter, cx, cy + 1, 2);
}

// ------------------------------------------------------------
// Main Screen UI
// ------------------------------------------------------------
static void drawTopBar() {
    const SurahMeta& s = SURAHS[currentSurah];
    tft.fillRect(0, 0, 320, 32, COL_CARD);

    // Makki / Madani Arabic pill on the left
    uint16_t badgeCol = s.isMeccan ? COL_BADGE_MK : COL_BADGE_MD;
    tft.fillRoundRect(10, 4, 54, 24, 6, badgeCol);
    drawArabicCentered(s.isMeccan ? LBL_MAKKI : LBL_MADANI, 37, 16, COL_TEXT, badgeCol);

    // Subtle source + sound + brightness icons on the right
    drawSourceBadge(188, 9);
    drawSpeakerIcon(232, 9, soundLevel, soundLevel > 0 ? COL_TEXT : COL_MUTED);
    drawBrightnessIcon(274, 9, brightnessIdx, COL_GOLD);
}

static void drawBottomPills() {
    const SurahMeta& s = SURAHS[currentSurah];

    // --- Left Pill: Button B -> Reveal / Hide Verse Count ---
    int lx = 12, ly = 194, lw = 144, lh = 38;
    if (showAyahs) {
        tft.fillRoundRect(lx, ly, lw, lh, 10, COL_ACCENT);
        drawKeyBadge(lx + 18, ly + 19, "B", COL_GOLD, COL_ACCENT);

        // Big bold verse number + Arabic "آيَات" (3..10) or "آيَة" (11+)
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

    // --- Right Pill: Button A -> Play / Stop Mishary Alafasy ---
    int rx = 164, ry = 194, rw = 144, rh = 38;
    if (audioState == AUDIO_PLAYING && playingSurah == currentSurah) {
        tft.fillRoundRect(rx, ry, rw, rh, 10, COL_PLAY_BG);
        tft.drawRoundRect(rx, ry, rw, rh, 10, COL_GOLD);
        // Stop square icon
        tft.fillRect(rx + 14, ry + 13, 12, 12, COL_GOLD);
        drawArabicCentered(LBL_PLAYING, rx + 84, ry + 19, COL_TEXT, COL_PLAY_BG);
    } else if (audioState == AUDIO_CONNECTING) {
        tft.fillRoundRect(rx, ry, rw, rh, 10, COL_WARN_BG);
        drawArabicCentered(LBL_CONNECTING, rx + rw / 2, ry + 19, COL_TEXT, COL_WARN_BG);
    } else if (audioState == AUDIO_ERROR) {
        tft.fillRoundRect(rx, ry, rw, rh, 10, COL_CARD);
        tft.drawRoundRect(rx, ry, rw, rh, 10, COL_GOLD);
        drawArabicCentered(LBL_NO_AUDIO, rx + rw / 2, ry + 19, COL_GOLD, COL_CARD);
    } else {
        tft.fillRoundRect(rx, ry, rw, rh, 10, COL_CARD);
        tft.drawRoundRect(rx, ry, rw, rh, 10, COL_BORDER);
        // Play triangle icon
        tft.fillTriangle(rx + 14, ry + 11, rx + 14, ry + 27, rx + 27, ry + 19, COL_GOLD);
        drawArabicCentered(LBL_RECITER, rx + 84, ry + 19, COL_TEXT, COL_CARD);
    }
}

static void drawUI() {
    const SurahMeta& s = SURAHS[currentSurah];

    tft.fillScreen(COL_BG);
    drawTopBar();

    // Main Surah Card
    tft.fillRoundRect(12, 38, 296, 148, 12, COL_CARD);
    tft.drawRoundRect(12, 38, 296, 148, 12, COL_BORDER);

    // Big readable Surah Chapter Number (Font 6 = 48px bold digits) + Arabic "سُورَة"
    char numStr[8];
    snprintf(numStr, sizeof(numStr), "%d", s.number);
    int numW = tft.textWidth(numStr, 6);
    int gap = 10;
    int totalHeaderW = numW + gap + LBL_SURAH.width;
    int headerX = 160 - totalHeaderW / 2;

    tft.setTextDatum(TL_DATUM);
    tft.setTextColor(COL_GOLD, COL_CARD);
    tft.drawString(numStr, headerX, 46, 6);
    drawArabicBitmap(LBL_SURAH, headerX + numW + gap, 54, COL_MUTED, COL_CARD);

    // Subtle divider inside card
    tft.drawFastHLine(36, 101, 248, COL_BORDER);

    // Huge, crisp Mushaf Arabic Surah Name (with harakat)
    drawArabicCentered(s.nameBmp, 160, 143, COL_TEXT, COL_CARD);

    drawBottomPills();
}

// ------------------------------------------------------------
// Input Reading
// ------------------------------------------------------------
static int readJoyAxis(int pin) {
    int v = analogRead(pin);
    if (v > 3000) return -1;      // Up (Y) or Left (X)
    if (v > 1200) return +1;      // Down (Y) or Right (X)
    return 0;
}

// ------------------------------------------------------------
// Setup & Loop
// ------------------------------------------------------------
void setup() {
    Serial.begin(115200);
    // Keep blue status LED off
    pinMode(PIN_STATUS_LED, OUTPUT);
    digitalWrite(PIN_STATUS_LED, LOW);

    // Keep speaker amp completely off until playing audio
    pinMode(PIN_SPK_EN, OUTPUT);
    digitalWrite(PIN_SPK_EN, LOW);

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

    drawUI();

    // Connect to Wi-Fi at boot (handles iPhone curly apostrophe / case automatically)
    if (wifiSsid.length() > 0) {
        if (ensureWifiConnected()) {
            prevWifiConnected = true;
            drawTopBar();
        }
    }
}

void loop() {
    // Handle on-device Wi-Fi Setup Captive Portal if active
    if (wifiPortalActive) {
        if (portalDns) portalDns->processNextRequest();
        if (portalServer) portalServer->handleClient();

        if (portalGotCreds) {
            delay(400);
            stopWifiPortal();
            saveWifiConfig(portalSavedSsid, portalSavedPass);
            drawWifiPortalScreen("Connecting...");
            ensureWifiConnected();
            prevWifiConnected = (WiFi.status() == WL_CONNECTED);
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

    // Keep MP3 audio streaming smoothly (decode several frames per pass)
    if (audioState == AUDIO_PLAYING && mp3Gen) {
        for (int i = 0; i < 6; i++) {
            if (mp3Gen->isRunning()) {
                if (!mp3Gen->loop()) {
                    stopAudio();
                    drawBottomPills();
                    break;
                }
            } else {
                stopAudio();
                drawBottomPills();
                break;
            }
        }
    }

    // Throttle button & analog D-pad polling during playback to prevent ADC1/I2S jitter
    uint32_t nowMs = millis();
    if (audioState == AUDIO_PLAYING && (nowMs - lastInputPoll) < 25) {
        return;
    }
    lastInputPoll = nowMs;

    // Update top bar if Wi-Fi connection status changes
    bool nowWifi = (WiFi.status() == WL_CONNECTED);
    if (nowWifi != prevWifiConnected) {
        prevWifiConnected = nowWifi;
        drawTopBar();
    }

    // Clear temporary error banner
    if (audioState == AUDIO_ERROR && millis() >= errorClearAt) {
        audioState = AUDIO_IDLE;
        drawBottomPills();
    }

    // Read digital buttons (active LOW)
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

    // VOL: cycle gentle sound level (MUTE -> SOFT -> MED -> LOUD)
    if (pVol) {
        soundLevel = (soundLevel + 1) % 4;
        if (audioState == AUDIO_PLAYING && mp3Out) {
            mp3Out->SetGain(SOUND_GAINS[soundLevel]);
        }
        drawTopBar();
    }

    // START: open on-device Wi-Fi Setup Portal ("Quran-GO-Setup")
    if (pStart) {
        startWifiPortal();
        return;
    }

    // B: toggle showing the number of verses (ayahs)
    if (pB) {
        showAyahs = !showAyahs;
        drawBottomPills();
    }

    // A: Play / Stop current Surah (Mishary Rashid Alafasy)
    if (pA) {
        if (audioState == AUDIO_PLAYING && playingSurah == currentSurah) {
            stopAudio();
            drawBottomPills();
        } else {
            startSurahAudio(currentSurah);
        }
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
        showAyahs = false; // Hide verse count on each new Surah
        drawUI();
    }

    if (audioState != AUDIO_PLAYING) {
        delay(12);
    }
}
