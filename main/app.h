// Shared state and hooks between main.c (clock link, WiFi station) and
// portal.c (setup access point, captive DNS, web page).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_wifi.h"

#define SETUP_AP_SSID         "Harwell-Setup"
#define SETUP_AP_DEFAULT_PASS "harwellsetup"

typedef struct {
    char ssid_in_use[33];   // effective SSID (web override or clock's)
    bool from_web;          // true if the web override is active
    char clock_ssid[33];    // what the clock (SD card wifi.ini) sent
    bool connected;         // associated and has an IP
    char ip[16];
    int  rssi;
    int  last_reason;       // last disconnect reason code (0 = none)
    const char *state;      // "connected", "joining", "failed", "idle"
} app_status_t;

void app_get_status(app_status_t *st);
// Store new credentials (web override) and start joining them.
void app_save_credentials(const char *ssid, const char *password);
// Drop the web override and go back to the clock's (SD card) settings.
void app_forget_credentials(void);
// Change the setup access point's password (min 8 chars). Returns false if invalid.
bool app_set_ap_password(const char *pw);
const char *app_reason_text(int reason);

// portal.c
void portal_start(void);   // HTTP server + captive DNS on the setup AP
void portal_stop(void);
