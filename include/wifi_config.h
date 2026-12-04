#pragma once

// Optional local credentials file (gitignored).
// Create include/wifi_secrets.h with DEFAULT_WIFI_SSID_VALUE / DEFAULT_WIFI_PASS_VALUE,
// or configure Wi-Fi directly on the ODROID-GO via the START button ("Quran-GO-Setup").
#if __has_include("wifi_secrets.h")
#include "wifi_secrets.h"
#endif

#ifndef DEFAULT_WIFI_SSID_VALUE
#define DEFAULT_WIFI_SSID_VALUE ""
#endif

#ifndef DEFAULT_WIFI_PASS_VALUE
#define DEFAULT_WIFI_PASS_VALUE ""
#endif

static constexpr const char* DEFAULT_WIFI_SSID = DEFAULT_WIFI_SSID_VALUE;
static constexpr const char* DEFAULT_WIFI_PASS = DEFAULT_WIFI_PASS_VALUE;

// Mishary Rashid Alafasy (128 kbps MP3, Surahs 1..114)
static constexpr const char* ALAFASY_URL_FMT =
    "http://cdn.islamic.network/quran/audio-surah/128/ar.alafasy/%d.mp3";
