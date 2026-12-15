// Harwell / Sgitheach ESP32-BIT WiFi plug-in: replacement firmware.
//
// Drop-in replacement for the Sgitheach "IDK 1.5.0" WiFi firmware, speaking
// the same serial protocol to the clock (see proto.h). Main difference:
// settings are taken from the length-delimited payload, so SSIDs, passwords
// and hostnames may contain spaces (IDK 1.5.0 truncates them at the first
// space).
//
// Links:  clock  <-> UART2, TX GPIO17 / RX GPIO16, 115200 8N1
//         console<-> UART0 (programming header): ESP log output, and it also
//                    accepts protocol frames, so commands can be typed there
//                    for testing; their replies go back to the console.

#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <time.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_idf_version.h"
#include "esp_mac.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "nvs_flash.h"
#include "driver/uart.h"
#include "lwip/netdb.h"
#include "lwip/inet.h"
#include "ping/ping_sock.h"
#include "proto.h"

#define FW_VERSION   "1.6.0-hw"
#define CLOCK_UART   UART_NUM_2
#define CLOCK_TX     17
#define CLOCK_RX     16
#define CON_UART     UART_NUM_0
#define BAUD         115200
#define JOIN_RETRIES 5

static const char *TAG = "harwell-wifi";

// ---------------------------------------------------------------- settings
static struct {
    char country[4];
    char dns0[16], dns1[16];
    char ip[16], gw[16], nm[16];
    char hostname[64];
    char ssid[33];
    char password[65];
    int  dhcp;                       // 1 = dynamic, 0 = static
    char ntp[3][64];
    char api_url[512];
    char ping_url[128];
    int  ping_count, ping_size;
} cfg = {
    .country = "01", .dns0 = "8.8.8.8", .dns1 = "8.8.4.4", .dhcp = 1,
    .hostname = "Harwell-Clock", .ntp = {"pool.ntp.org", "time.google.com", ""},
    .ping_url = "www.google.com", .ping_count = 5, .ping_size = 64,
};

// ---------------------------------------------------------------- state
static esp_netif_t *sta_netif;
static bool wifi_inited, sta_started, connected, have_ip, joining, no_reconnect;
static int  join_tries;
static SemaphoreHandle_t tx_lock;

typedef enum { SRC_CLOCK, SRC_CONSOLE } src_t;
typedef enum { JOB_JOIN, JOB_NTP, JOB_PING, JOB_API, JOB_SCAN, JOB_DIAG_SCAN } job_kind_t;
typedef struct { job_kind_t kind; src_t src; } job_t;
static QueueHandle_t jobs;

// ---------------------------------------------------------------- output
// Caller must hold tx_lock.
static void send_locked(src_t src, const char *name, const char *payload)
{
    static char frame[PROTO_MAX_PAYLOAD + 32];
    int n = proto_build(frame, sizeof(frame), name, payload);
    if (n > 0) {
        if (src == SRC_CLOCK) uart_write_bytes(CLOCK_UART, frame, (size_t)n);
        else                  uart_write_bytes(CON_UART, frame, (size_t)n);
        ESP_LOGI(TAG, "%s %.*s", src == SRC_CLOCK ? "->clock" : "->console", n - 2, frame);
    }
}
static void send_to(src_t src, const char *name, const char *payload)
{
    xSemaphoreTake(tx_lock, portMAX_DELAY);
    send_locked(src, name, payload);
    xSemaphoreGive(tx_lock);
}
static void sendf(src_t src, const char *name, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void sendf(src_t src, const char *name, const char *fmt, ...)
{
    static char buf[PROTO_MAX_PAYLOAD + 1];
    xSemaphoreTake(tx_lock, portMAX_DELAY);
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    send_locked(src, name, buf);
    xSemaphoreGive(tx_lock);
}
#define OKOK(src) send_to((src), "OKOK", "")
// Unsolicited events always go to the clock.
static void event_msg(int code, const char *text) { sendf(SRC_CLOCK, "WIFE", "%d,%s", code, text); }

// ---------------------------------------------------------------- helpers
static void copy_field(char *dst, size_t dstlen, const char *src)
{
    strlcpy(dst, src, dstlen);
}

// DHCP hostnames may only contain letters, digits and '-'.
static void sanitise_hostname(char *h)
{
    for (char *p = h; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '-') *p = '-';
}

static const char *build_date(void)
{
    // __DATE__ = "Mmm dd yyyy" (day space-padded) -> " d-Mmm-yyyy" like IDK
    static char d[16];
    const char *s = __DATE__;
    snprintf(d, sizeof(d), "%c%c-%.3s-%.4s", s[4], s[5], s, s + 7);
    return d;
}

// ---------------------------------------------------------------- WiFi
static void apply_ip_settings(void)
{
    esp_netif_set_hostname(sta_netif, cfg.hostname);
    esp_netif_dns_info_t dns = {0};
    if (!cfg.dhcp) {
        esp_netif_dhcpc_stop(sta_netif);
        esp_netif_ip_info_t ip = {0};
        esp_netif_str_to_ip4(cfg.ip, &ip.ip);
        esp_netif_str_to_ip4(cfg.gw, &ip.gw);
        esp_netif_str_to_ip4(cfg.nm, &ip.netmask);
        esp_netif_set_ip_info(sta_netif, &ip);
        if (cfg.dns0[0] && esp_netif_str_to_ip4(cfg.dns0, &dns.ip.u_addr.ip4) == ESP_OK) {
            dns.ip.type = ESP_IPADDR_TYPE_V4;
            esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_MAIN, &dns);
        }
        if (cfg.dns1[0] && esp_netif_str_to_ip4(cfg.dns1, &dns.ip.u_addr.ip4) == ESP_OK) {
            dns.ip.type = ESP_IPADDR_TYPE_V4;
            esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_BACKUP, &dns);
        }
    } else {
        esp_netif_dhcpc_start(sta_netif);     // ESP_ERR_..._ALREADY_STARTED is fine
        // Same as IDK: configured DNS servers as backup/fallback behind DHCP's.
        if (cfg.dns0[0] && esp_netif_str_to_ip4(cfg.dns0, &dns.ip.u_addr.ip4) == ESP_OK) {
            dns.ip.type = ESP_IPADDR_TYPE_V4;
            esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_BACKUP, &dns);
        }
        if (cfg.dns1[0] && esp_netif_str_to_ip4(cfg.dns1, &dns.ip.u_addr.ip4) == ESP_OK) {
            dns.ip.type = ESP_IPADDR_TYPE_V4;
            esp_netif_set_dns_info(sta_netif, ESP_NETIF_DNS_FALLBACK, &dns);
        }
    }
}

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            sta_started = true;
            event_msg(2, "WiFi station started");
            if (joining) esp_wifi_connect();
            break;
        case WIFI_EVENT_STA_STOP:
            sta_started = false;
            event_msg(3, "WiFi station stopped");
            break;
        case WIFI_EVENT_STA_CONNECTED:
            connected = true;
            join_tries = 0;
            event_msg(4, "Connected to AP");
            break;
        case WIFI_EVENT_STA_DISCONNECTED: {
            wifi_event_sta_disconnected_t *d = data;
            bool was_up = connected;
            connected = false;
            have_ip = false;
            ESP_LOGW(TAG, "disconnected: reason %d, rssi %d, ssid \"%.*s\"",
                     d->reason, d->rssi, d->ssid_len, (const char *)d->ssid);
            event_msg(5, "Disconnected from WiFi AP");
            if (no_reconnect || !sta_started) break;
            if (++join_tries <= JOIN_RETRIES) {
                vTaskDelay(pdMS_TO_TICKS(was_up ? 1000 : 500));
                esp_wifi_connect();
            } else {
                joining = false;
                sendf(SRC_CLOCK, "ERRR", "20,JOIN failed");
                if (d->reason == WIFI_REASON_NO_AP_FOUND) {
                    job_t j = { JOB_DIAG_SCAN, SRC_CLOCK };
                    xQueueSend(jobs, &j, 0);
                }
            }
            break;
        }
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *e = data;
        have_ip = true;
        joining = false;
        ESP_LOGI(TAG, "got IP " IPSTR, IP2STR(&e->ip_info.ip));
        event_msg(100, "Obtained IP address");
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP) {
        have_ip = false;
    }
}

static void wifi_init_once(void)
{
    if (wifi_inited) return;
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    sta_netif = esp_netif_create_default_wifi_sta();
    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    esp_err_t e = esp_wifi_set_country_code(cfg.country, false);
    ESP_LOGI(TAG, "country code %s: %s", cfg.country, esp_err_to_name(e));
    wifi_inited = true;
}

static void do_join(void)
{
    wifi_init_once();
    no_reconnect = false;
    joining = true;
    join_tries = 0;
    if (sta_started) {
        esp_wifi_disconnect();
        esp_wifi_stop();                     // fires STA_STOP -> WIFE 3
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    wifi_config_t wc = {0};
    memcpy(wc.sta.ssid, cfg.ssid, strnlen(cfg.ssid, sizeof(wc.sta.ssid)));
    memcpy(wc.sta.password, cfg.password, strnlen(cfg.password, sizeof(wc.sta.password)));
    wc.sta.threshold.authmode = WIFI_AUTH_OPEN;  // accept whatever the AP offers
    wc.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
    wc.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    wc.sta.pmf_cfg.capable = true;
    wc.sta.pmf_cfg.required = false;
    wc.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    ESP_LOGI(TAG, "joining \"%s\" (%d chars, password %d chars, %s)", cfg.ssid,
             (int)strlen(cfg.ssid), (int)strlen(cfg.password), cfg.dhcp ? "DHCP" : "static IP");
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wc));
    apply_ip_settings();
    ESP_ERROR_CHECK(esp_wifi_start());       // STA_START handler calls esp_wifi_connect()
}

static void do_scan(src_t src, bool diag)
{
    wifi_init_once();
    if (!sta_started) { esp_wifi_start(); vTaskDelay(pdMS_TO_TICKS(200)); }
    wifi_scan_config_t sc = { .show_hidden = true };
    if (esp_wifi_scan_start(&sc, true) != ESP_OK) {
        ESP_LOGE(TAG, "scan failed");
        if (!diag) sendf(src, "ERRR", "30,SCAN failed");
        return;
    }
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    wifi_ap_record_t *r = calloc(n ? n : 1, sizeof(*r));
    if (!r) { esp_wifi_clear_ap_list(); return; }
    esp_wifi_scan_get_ap_records(&n, r);
    ESP_LOGI(TAG, "%s: %u networks visible", diag ? "diagnostic scan after failed join" : "scan", n);
    ESP_LOGI(TAG, "  %-32s  ch  rssi  auth", "SSID");
    for (int i = 0; i < n; i++)
        ESP_LOGI(TAG, "  %-32s  %2d  %4d  %d", (char *)r[i].ssid, r[i].primary, r[i].rssi, r[i].authmode);
    free(r);
    if (!diag) OKOK(src);
}

// ---------------------------------------------------------------- SNTP
static void do_ntp(src_t src)
{
    if (!have_ip) { sendf(src, "ERRR", "21,SNTP not connected"); return; }
    esp_sntp_config_t sc = ESP_NETIF_SNTP_DEFAULT_CONFIG(cfg.ntp[0]);
    sc.num_of_servers = 0;
    for (int i = 0; i < 3 && i < CONFIG_LWIP_SNTP_MAX_SERVERS; i++)
        if (cfg.ntp[i][0]) sc.servers[sc.num_of_servers++] = cfg.ntp[i];
    if (sc.num_of_servers == 0) { sc.servers[0] = "pool.ntp.org"; sc.num_of_servers = 1; }
    ESP_LOGI(TAG, "SNTP fetch started");
    esp_netif_sntp_init(&sc);
    esp_err_t e = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(15000));
    esp_netif_sntp_deinit();
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "SNTP failed: %s", esp_err_to_name(e));
        sendf(src, "ERRR", "21,SNTP failed");
        return;
    }
    time_t now = time(NULL);
    struct tm t;
    gmtime_r(&now, &t);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &t);
    sendf(src, "NTPE", "%lld %s", (long long)now, ts);
}

// ---------------------------------------------------------------- ping
static src_t ping_src;
static SemaphoreHandle_t ping_done;

static void ping_ok(esp_ping_handle_t h, void *a)
{
    uint8_t ttl; uint16_t seq; uint32_t ms, size;
    esp_ping_get_profile(h, ESP_PING_PROF_SEQNO, &seq, sizeof(seq));
    esp_ping_get_profile(h, ESP_PING_PROF_TTL, &ttl, sizeof(ttl));
    esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &ms, sizeof(ms));
    esp_ping_get_profile(h, ESP_PING_PROF_SIZE, &size, sizeof(size));
    sendf(ping_src, "PNGE", "3,%lu,%u,%u,%lu", (unsigned long)size, seq, ttl, (unsigned long)ms);
}
static void ping_timeout(esp_ping_handle_t h, void *a)
{
    uint16_t seq;
    esp_ping_get_profile(h, ESP_PING_PROF_SEQNO, &seq, sizeof(seq));
    ESP_LOGW(TAG, "ping seq %u timed out", seq);   // IDK also only logs this
}
static void ping_end(esp_ping_handle_t h, void *a)
{
    uint32_t sent, recv, dur;
    esp_ping_get_profile(h, ESP_PING_PROF_REQUEST, &sent, sizeof(sent));
    esp_ping_get_profile(h, ESP_PING_PROF_REPLY, &recv, sizeof(recv));
    esp_ping_get_profile(h, ESP_PING_PROF_DURATION, &dur, sizeof(dur));
    sendf(ping_src, "PNGE", "4,%lu,%lu,%lu", (unsigned long)sent, (unsigned long)recv, (unsigned long)dur);
    xSemaphoreGive(ping_done);
}

static void do_ping(src_t src)
{
    if (!have_ip) { sendf(src, "ERRR", "22,PING not connected"); return; }
    struct addrinfo hint = { .ai_family = AF_INET }, *res = NULL;
    if (getaddrinfo(cfg.ping_url, NULL, &hint, &res) != 0 || !res) {
        ESP_LOGW(TAG, "DNS lookup of %s failed", cfg.ping_url);
        sendf(src, "ERRR", "22,DNS failed");
        return;
    }
    ip_addr_t target = {0};
    struct in_addr a4 = ((struct sockaddr_in *)res->ai_addr)->sin_addr;
    inet_addr_to_ip4addr(ip_2_ip4(&target), &a4);
    target.type = IPADDR_TYPE_V4;
    freeaddrinfo(res);
    sendf(src, "PNGE", "1,%s", inet_ntoa(a4));

    esp_ping_config_t pc = ESP_PING_DEFAULT_CONFIG();
    pc.target_addr = target;
    pc.count = cfg.ping_count > 0 ? (uint32_t)cfg.ping_count : 5;
    pc.data_size = cfg.ping_size > 0 ? (uint32_t)cfg.ping_size : 64;
    esp_ping_callbacks_t cb = { .on_ping_success = ping_ok, .on_ping_timeout = ping_timeout, .on_ping_end = ping_end };
    esp_ping_handle_t h;
    ping_src = src;
    if (esp_ping_new_session(&pc, &cb, &h) != ESP_OK) { sendf(src, "ERRR", "22,PING failed"); return; }
    esp_ping_start(h);
    xSemaphoreTake(ping_done, pdMS_TO_TICKS(60000));
    esp_ping_delete_session(h);
}

// ---------------------------------------------------------------- web API
static char *api_body;
static int api_len;

static esp_err_t http_evt(esp_http_client_event_t *e)
{
    if (e->event_id == HTTP_EVENT_ON_DATA && api_body) {
        int room = PROTO_MAX_PAYLOAD - 8 - api_len;
        int n = e->data_len < room ? e->data_len : room;
        if (n > 0) { memcpy(api_body + api_len, e->data, (size_t)n); api_len += n; }
    }
    return ESP_OK;
}

static void do_api(src_t src)
{
    if (!have_ip) { sendf(src, "ERRR", "23,API not connected"); return; }
    if (!cfg.api_url[0]) { sendf(src, "ERRR", "23,API no URL"); return; }
    api_body = calloc(1, PROTO_MAX_PAYLOAD);
    api_len = 0;
    esp_http_client_config_t hc = {
        .url = cfg.api_url, .event_handler = http_evt, .timeout_ms = 15000,
        .crt_bundle_attach = esp_crt_bundle_attach, .max_redirection_count = 5,
    };
    esp_http_client_handle_t c = esp_http_client_init(&hc);
    esp_err_t e = esp_http_client_perform(c);
    int status = esp_http_client_get_status_code(c);
    esp_http_client_cleanup(c);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "HTTP GET %s failed: %s", cfg.api_url, esp_err_to_name(e));
        sendf(src, "ERRR", "23,API failed");
    } else {
        for (int i = 0; i < api_len; i++)
            if (api_body[i] == '\r' || api_body[i] == '\n') api_body[i] = ' ';
        api_body[api_len] = 0;
        sendf(src, "APIE", "3,%d", status);
        sendf(src, "APIE", "4,%s", api_body);
    }
    free(api_body);
    api_body = NULL;
}

// ---------------------------------------------------------------- commands
static void cmd_verg(src_t src, int code)
{
    esp_chip_info_t ci;
    esp_chip_info(&ci);
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    switch (code) {
    case 1:  sendf(src, "VERG", "1,%s", FW_VERSION); break;
    case 2:  sendf(src, "VERG", "2,%s", build_date()); break;
    case 3:  sendf(src, "VERG", "3,%s", __TIME__); break;
    case 4:  sendf(src, "VERG", "4,%s", CONFIG_IDF_TARGET); break;
    case 5:  sendf(src, "VERG", "5,%d", (int)ci.model); break;
    case 6:  sendf(src, "VERG", "6,%d", ci.cores); break;
    case 7:  sendf(src, "VERG", "7,%lu", (unsigned long)ci.features); break;
    case 8:  sendf(src, "VERG", "8,%d", ci.revision / 100); break;
    case 9:  sendf(src, "VERG", "9,%lx", (unsigned long)flash); break;
    case 10: sendf(src, "VERG", "10,%lx", (unsigned long)esp_get_free_heap_size()); break;
    case 11: sendf(src, "VERG", "11,%lx", (unsigned long)esp_get_minimum_free_heap_size()); break;
    case 12: sendf(src, "VERG", "12,%s", esp_get_idf_version()); break;
    default: ESP_LOGW(TAG, "VERG: unknown code %d", code); break;
    }
}

static void cmd_wifg(src_t src, int code)
{
    switch (code) {
    case 11: {
        uint8_t m[6] = {0};
        esp_read_mac(m, ESP_MAC_WIFI_STA);
        sendf(src, "WIFG", "11,%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
        break;
    }
    case 12: {
        esp_netif_ip_info_t ip = {0};
        if (sta_netif) esp_netif_get_ip_info(sta_netif, &ip);
        char a[16], g[16], n[16];
        esp_ip4addr_ntoa(&ip.ip, a, sizeof(a));
        esp_ip4addr_ntoa(&ip.gw, g, sizeof(g));
        esp_ip4addr_ntoa(&ip.netmask, n, sizeof(n));
        sendf(src, "WIFG", "12,%s %s %s", a, g, n);
        break;
    }
    case 20: {
        // "connected,phy,auth,pairwise,group,primary,second,rssi" (IDK order)
        wifi_ap_record_t ap = {0};
        if (connected && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            int phy = (ap.phy_11b ? 1 : 0) | (ap.phy_11g ? 2 : 0) | (ap.phy_11n ? 4 : 0);
            sendf(src, "WIFG", "20,1,%d,%d,%d,%d,%d,%d,%d", phy, ap.authmode, ap.pairwise_cipher,
                  ap.group_cipher, ap.primary, ap.second, ap.rssi);
        } else {
            sendf(src, "WIFG", "20,0,0,0,0,0,0,0,0");
        }
        break;
    }
    case 22: sendf(src, "WIFG", "22,%d", have_ip ? 1 : 0); break;
    default: ESP_LOGW(TAG, "WIFG: unknown code %d", code); break;
    }
}

// "code,value" -> code, pointer to value (value may contain anything)
static bool split_code(const char *p, int *code, const char **val)
{
    char *end;
    long c = strtol(p, &end, 10);
    if (end == p) return false;
    *code = (int)c;
    *val = (*end == ',') ? end + 1 : end;
    return true;
}

static void cmd_wifs(src_t src, int code, const char *v)
{
    switch (code) {
    case 1:  copy_field(cfg.country, sizeof(cfg.country), v); break;
    case 2:  copy_field(cfg.dns0, sizeof(cfg.dns0), v); break;
    case 3:  copy_field(cfg.dns1, sizeof(cfg.dns1), v); break;
    case 4:  copy_field(cfg.ip, sizeof(cfg.ip), v); break;
    case 5:  copy_field(cfg.gw, sizeof(cfg.gw), v); break;
    case 6:  copy_field(cfg.nm, sizeof(cfg.nm), v); break;
    case 7:  copy_field(cfg.hostname, sizeof(cfg.hostname), v); sanitise_hostname(cfg.hostname); break;
    case 8:  copy_field(cfg.ssid, sizeof(cfg.ssid), v); break;
    case 9:  copy_field(cfg.password, sizeof(cfg.password), v); break;
    case 10: cfg.dhcp = atoi(v) ? 1 : 0; break;
    default:
        ESP_LOGW(TAG, "WIFS: unknown code %d", code);
        sendf(src, "ERRR", "10,Unknown WiFi code");
        return;
    }
    if (code == 9) ESP_LOGI(TAG, "password set (%d chars)", (int)strlen(cfg.password));
    else if (code == 7) ESP_LOGI(TAG, "hostname set to \"%s\"", cfg.hostname);
    else ESP_LOGI(TAG, "WiFi setting %d set to \"%s\"", code, v);
    OKOK(src);
}

static void queue_job(job_kind_t k, src_t src)
{
    job_t j = { k, src };
    if (xQueueSend(jobs, &j, 0) != pdTRUE) sendf(src, "ERRR", "1,WiFi is busy");
}

static void handle(src_t src, proto_msg_t *m)
{
    const char *p = m->payload;
    int code = 0;
    const char *v = "";
    bool has_code = split_code(p, &code, &v);

    if (!strcmp(m->name, "WIFS") && code == 9)
        ESP_LOGI(TAG, "%s WIFS,9,<password>", src == SRC_CLOCK ? "<-clock" : "<-console");
    else
        ESP_LOGI(TAG, "%s %s,%d,%s", src == SRC_CLOCK ? "<-clock" : "<-console", m->name, m->len, p);

    if      (!strcmp(m->name, "OKOK")) OKOK(src);
    else if (!strcmp(m->name, "SRST")) { vTaskDelay(pdMS_TO_TICKS(50)); esp_restart(); }
    else if (!strcmp(m->name, "VERG") && has_code) cmd_verg(src, code);
    else if (!strcmp(m->name, "WIFS") && has_code) cmd_wifs(src, code, v);
    else if (!strcmp(m->name, "WIFG") && has_code) cmd_wifg(src, code);
    else if (!strcmp(m->name, "NTPS") && has_code && code >= 1 && code <= 3) {
        copy_field(cfg.ntp[code - 1], sizeof(cfg.ntp[0]), v); OKOK(src);
    }
    else if (!strcmp(m->name, "APIS") && has_code && code == 1) { copy_field(cfg.api_url, sizeof(cfg.api_url), v); OKOK(src); }
    else if (!strcmp(m->name, "PNGS") && has_code) {
        if (code == 1) copy_field(cfg.ping_url, sizeof(cfg.ping_url), v);
        else if (code == 2) cfg.ping_count = atoi(v);
        else if (code == 3) cfg.ping_size = atoi(v);
        OKOK(src);
    }
    else if (!strcmp(m->name, "INIT")) { wifi_init_once(); cmd_wifg(src, 11); OKOK(src); }
    else if (!strcmp(m->name, "JOIN")) { OKOK(src); queue_job(JOB_JOIN, src); }
    else if (!strcmp(m->name, "WIFD")) { no_reconnect = true; joining = false; if (sta_started) esp_wifi_disconnect(); OKOK(src); }
    else if (!strcmp(m->name, "NTPA")) queue_job(JOB_NTP, src);
    else if (!strcmp(m->name, "PNGA")) queue_job(JOB_PING, src);
    else if (!strcmp(m->name, "APIA")) queue_job(JOB_API, src);
    else if (!strcmp(m->name, "SCAN")) queue_job(JOB_SCAN, src);
    else ESP_LOGW(TAG, "unhandled command %s (payload \"%s\")", m->name, p);
}

// ---------------------------------------------------------------- tasks
static void worker_task(void *arg)
{
    job_t j;
    for (;;) {
        if (xQueueReceive(jobs, &j, portMAX_DELAY) != pdTRUE) continue;
        switch (j.kind) {
        case JOB_JOIN:      do_join(); break;
        case JOB_NTP:       do_ntp(j.src); break;
        case JOB_PING:      do_ping(j.src); break;
        case JOB_API:       do_api(j.src); break;
        case JOB_SCAN:      do_scan(j.src, false); break;
        case JOB_DIAG_SCAN: do_scan(j.src, true); break;
        }
    }
}

static void uart_rx_task(void *arg)
{
    const src_t src = (src_t)(intptr_t)arg;
    const uart_port_t port = (src == SRC_CLOCK) ? CLOCK_UART : CON_UART;
    static proto_parser_t parsers[2];
    static proto_msg_t msgs[2];
    proto_parser_t *pp = &parsers[src];
    proto_msg_t *msg = &msgs[src];
    proto_parser_reset(pp);
    uint8_t buf[128];
    for (;;) {
        int n = uart_read_bytes(port, buf, sizeof(buf), pdMS_TO_TICKS(50));
        for (int i = 0; i < n; i++)
            if (proto_parser_feed(pp, (char)buf[i], msg)) handle(src, msg);
    }
}

void app_main(void)
{
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }
    tx_lock = xSemaphoreCreateMutex();
    ping_done = xSemaphoreCreateBinary();
    jobs = xQueueCreate(6, sizeof(job_t));

    uart_config_t uc = {
        .baud_rate = BAUD, .data_bits = UART_DATA_8_BITS, .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1, .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_driver_install(CLOCK_UART, 2048, 2048, 0, NULL, 0));
    ESP_ERROR_CHECK(uart_param_config(CLOCK_UART, &uc));
    ESP_ERROR_CHECK(uart_set_pin(CLOCK_UART, CLOCK_TX, CLOCK_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    // Console UART0 is already configured for logging; add a driver so we can read it.
    ESP_ERROR_CHECK(uart_driver_install(CON_UART, 1024, 0, 0, NULL, 0));

    ESP_LOGI(TAG, "Harwell WiFi replacement firmware %s (built %s %s, ESP-IDF %s)",
             FW_VERSION, build_date(), __TIME__, esp_get_idf_version());

    xTaskCreate(worker_task, "worker", 8192, NULL, 5, NULL);
    xTaskCreate(uart_rx_task, "rx_clock", 4096, (void *)(intptr_t)SRC_CLOCK, 10, NULL);
    xTaskCreate(uart_rx_task, "rx_con", 4096, (void *)(intptr_t)SRC_CONSOLE, 9, NULL);

    send_to(SRC_CLOCK, "REDY", "");          // same as IDK: announce readiness at boot
}
