// Setup portal: served only while the "Harwell-Setup" access point is up.
//   - captive DNS: answers every A query with the AP's address (192.168.4.1)
//   - HTTP: setup page, /status, /scan, /save, /forget, /appass
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_wifi.h"
#include "esp_http_server.h"
#include "lwip/sockets.h"
#include "app.h"

static const char *TAG = "portal";
static httpd_handle_t server;
static TaskHandle_t dns_task_handle;
static volatile bool dns_run;
static int dns_sock = -1;

// ---------------------------------------------------------------- DNS
static void dns_task(void *arg)
{
    dns_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(53), .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (dns_sock < 0 || bind(dns_sock, (struct sockaddr *)&a, sizeof(a)) < 0) {
        ESP_LOGE(TAG, "DNS socket failed");
        if (dns_sock >= 0) close(dns_sock);
        dns_sock = -1;
        dns_task_handle = NULL;
        vTaskDelete(NULL);
    }
    struct timeval tv = { .tv_sec = 1 };
    setsockopt(dns_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t buf[512];
    while (dns_run) {
        struct sockaddr_in from;
        socklen_t fl = sizeof(from);
        int n = recvfrom(dns_sock, buf, sizeof(buf) - 16, 0, (struct sockaddr *)&from, &fl);
        if (n < 12) continue;
        // find end of the (single) question name
        int p = 12;
        while (p < n && buf[p]) p += buf[p] + 1;
        if (p + 5 > n) continue;
        uint16_t qtype = (uint16_t)(buf[p + 1] << 8 | buf[p + 2]);
        int qend = p + 5;
        buf[2] = 0x81; buf[3] = 0x80;                 // response, recursion available, no error
        buf[6] = 0; buf[7] = (qtype == 1) ? 1 : 0;    // ANCOUNT
        buf[8] = buf[9] = buf[10] = buf[11] = 0;      // NSCOUNT, ARCOUNT
        int len = qend;
        if (qtype == 1) {
            const uint8_t ans[] = { 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 192, 168, 4, 1 };
            memcpy(buf + len, ans, sizeof(ans));
            len += sizeof(ans);
        }
        sendto(dns_sock, buf, len, 0, (struct sockaddr *)&from, fl);
    }
    close(dns_sock);
    dns_sock = -1;
    dns_task_handle = NULL;
    vTaskDelete(NULL);
}

// ---------------------------------------------------------------- helpers
static void json_str(char *dst, size_t n, const char *s)
{
    size_t o = 0;
    if (o < n) dst[o++] = '"';
    for (; *s && o + 7 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { dst[o++] = '\\'; dst[o++] = (char)c; }
        else if (c < 0x20) o += (size_t)snprintf(dst + o, n - o, "\\u%04x", c);
        else dst[o++] = (char)c;
    }
    if (o < n) dst[o++] = '"';
    dst[o < n ? o : n - 1] = 0;
}

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

// Read a urlencoded POST body and extract one field (decoded).
static bool form_field(const char *body, const char *key, char *out, size_t outlen)
{
    char tmp[200];
    if (httpd_query_key_value(body, key, tmp, sizeof(tmp)) != ESP_OK) return false;
    url_decode(tmp);
    strlcpy(out, tmp, outlen);
    return true;
}

static int read_body(httpd_req_t *req, char *buf, size_t n)
{
    if (req->content_len >= n) return -1;
    int got = 0;
    while (got < (int)req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - (size_t)got);
        if (r <= 0) return -1;
        got += r;
    }
    buf[got] = 0;
    return got;
}

// ---------------------------------------------------------------- page
static const char PAGE[] =
"<!doctype html><html><head><meta charset=utf-8>"
"<meta name=viewport content='width=device-width,initial-scale=1'>"
"<title>Harwell WiFi setup</title><style>"
"body{font-family:system-ui,sans-serif;max-width:32em;margin:0 auto;padding:1em;background:#111;color:#eee}"
"h1{font-size:1.3em;color:#f90}h2{font-size:1.05em;margin-top:1.5em}"
"button,input{font-size:1em;padding:.5em;border-radius:6px;border:1px solid #555;background:#222;color:#eee}"
"button{background:#f90;color:#111;border:0;cursor:pointer}input{width:100%;box-sizing:border-box;margin:.3em 0}"
".net{display:flex;justify-content:space-between;padding:.5em;border-bottom:1px solid #333;cursor:pointer}"
".net:hover{background:#222}.muted{color:#999;font-size:.9em}#msg{margin:.5em 0;color:#fc6}"
"table{border-collapse:collapse}td{padding:.15em .6em .15em 0;vertical-align:top}"
"</style></head><body>"
"<h1>Harwell clock WiFi setup</h1>"
"<table id=st><tr><td>Status</td><td id=s_state>&hellip;</td></tr></table>"
"<h2>Choose a network</h2><button onclick=scan()>Scan</button> <span class=muted id=scanmsg></span>"
"<div id=nets></div>"
"<h2>Network settings</h2>"
"<label>Network name (SSID)<input id=ssid maxlength=32 autocomplete=off></label>"
"<label>Password<input id=pw type=password maxlength=64></label>"
"<label class=muted><input type=checkbox style='width:auto' onclick=\"pw.type=this.checked?'text':'password'\"> show password</label><br>"
"<button onclick=save()>Save and connect</button><div id=msg></div>"
"<p class=muted>Settings saved here take priority over the SD card's wifi.ini "
"(the clock's own WiFi report will still show the SD card's network name).</p>"
"<button onclick=forget() style='background:#444;color:#eee'>Forget, use the SD card settings</button>"
"<h2>Setup network password</h2>"
"<input id=appw type=password minlength=8 maxlength=63 placeholder='new password, 8+ characters'>"
"<button onclick=appass() style='background:#444;color:#eee'>Change</button>"
"<script>"
"const $=id=>document.getElementById(id);"
"function row(k,v){return '<tr><td>'+k+'</td><td></td></tr>'}"
"async function status(){try{const s=await (await fetch('/status')).json();"
"const t=$('st');t.innerHTML='';"
"const add=(k,v)=>{const r=t.insertRow();r.insertCell().textContent=k;r.insertCell().textContent=v};"
"add('Status',s.state+(s.connected?' ('+s.ip+', '+s.rssi+' dBm)':''));"
"add('Network',s.ssid_in_use+(s.from_web?' (set here)':' (from SD card)'));"
"if(s.from_web)add('SD card network',s.clock_ssid);"
"if(!s.connected&&s.last_reason)add('Last error',s.last_reason_text+' ('+s.last_reason+')');"
"}catch(e){}}"
"async function scan(){$('scanmsg').textContent='scanning\\u2026';"
"try{const l=await (await fetch('/scan')).json();const d=$('nets');d.innerHTML='';"
"if(l.error){$('scanmsg').textContent=l.error;return}"
"l.forEach(n=>{const e=document.createElement('div');e.className='net';"
"const a=document.createElement('span');a.textContent=n.ssid||'(hidden)';"
"const b=document.createElement('span');b.className='muted';b.textContent=n.rssi+' dBm'+(n.open?' open':' \\u{1F512}');"
"e.append(a,b);e.onclick=()=>{$('ssid').value=n.ssid;$('pw').focus()};d.append(e)});"
"$('scanmsg').textContent=l.length+' found'}catch(e){$('scanmsg').textContent='scan failed, try again'}}"
"async function post(u,b){const r=await fetch(u,{method:'POST',body:new URLSearchParams(b)});return r.text()}"
"async function save(){$('msg').textContent='saving\\u2026';"
"$('msg').textContent=await post('/save',{ssid:$('ssid').value,pw:$('pw').value})}"
"async function forget(){$('msg').textContent=await post('/forget',{})}"
"async function appass(){$('msg').textContent=await post('/appass',{pw:$('appw').value})}"
"status();setInterval(status,3000);scan();"
"</script></body></html>";

// ---------------------------------------------------------------- handlers
static esp_err_t h_root(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, PAGE, sizeof(PAGE) - 1);
}

static esp_err_t h_status(httpd_req_t *req)
{
    app_status_t s;
    app_get_status(&s);
    char a[80], b[80], buf[400];
    json_str(a, sizeof(a), s.ssid_in_use);
    json_str(b, sizeof(b), s.clock_ssid);
    snprintf(buf, sizeof(buf),
             "{\"state\":\"%s\",\"connected\":%s,\"ip\":\"%s\",\"rssi\":%d,\"ssid_in_use\":%s,"
             "\"from_web\":%s,\"clock_ssid\":%s,\"last_reason\":%d,\"last_reason_text\":\"%s\"}",
             s.state, s.connected ? "true" : "false", s.ip, s.rssi, a, s.from_web ? "true" : "false", b,
             s.last_reason, app_reason_text(s.last_reason));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t h_scan(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    wifi_scan_config_t sc = { .show_hidden = false };
    esp_err_t e = ESP_FAIL;
    for (int i = 0; i < 3 && e != ESP_OK; i++) {
        e = esp_wifi_scan_start(&sc, true);
        if (e != ESP_OK) vTaskDelay(pdMS_TO_TICKS(1500));   // busy connecting; try again
    }
    if (e != ESP_OK) return httpd_resp_sendstr(req, "{\"error\":\"busy, try again in a moment\"}");
    uint16_t n = 0;
    esp_wifi_scan_get_ap_num(&n);
    if (n > 25) n = 25;
    wifi_ap_record_t *r = calloc(n ? n : 1, sizeof(*r));
    if (!r) { esp_wifi_clear_ap_list(); return httpd_resp_sendstr(req, "[]"); }
    esp_wifi_scan_get_ap_records(&n, r);
    httpd_resp_sendstr_chunk(req, "[");
    char item[160], name[80];
    int sent = 0;
    for (int i = 0; i < n; i++) {
        bool dup = false;                            // one entry per SSID (strongest first)
        for (int j = 0; j < i; j++) if (!strcmp((char *)r[i].ssid, (char *)r[j].ssid)) dup = true;
        if (dup || !r[i].ssid[0]) continue;
        json_str(name, sizeof(name), (char *)r[i].ssid);
        snprintf(item, sizeof(item), "%s{\"ssid\":%s,\"rssi\":%d,\"ch\":%d,\"open\":%s}", sent ? "," : "",
                 name, r[i].rssi, r[i].primary, r[i].authmode == WIFI_AUTH_OPEN ? "true" : "false");
        httpd_resp_sendstr_chunk(req, item);
        sent++;
    }
    free(r);
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

static esp_err_t h_save(httpd_req_t *req)
{
    char body[400], ssid[33] = "", pw[65] = "";
    if (read_body(req, body, sizeof(body)) < 0) return httpd_resp_sendstr(req, "Request too long.");
    form_field(body, "ssid", ssid, sizeof(ssid));
    form_field(body, "pw", pw, sizeof(pw));
    if (!ssid[0]) return httpd_resp_sendstr(req, "Please enter a network name.");
    if (pw[0] && strlen(pw) < 8) return httpd_resp_sendstr(req, "WPA passwords are at least 8 characters.");
    app_save_credentials(ssid, pw);
    return httpd_resp_sendstr(req, "Saved. Connecting… watch the status above (this takes up to 30 seconds).");
}

static esp_err_t h_forget(httpd_req_t *req)
{
    app_forget_credentials();
    return httpd_resp_sendstr(req, "Web settings cleared. Using the SD card's network again.");
}

static esp_err_t h_appass(httpd_req_t *req)
{
    char body[200], pw[65] = "";
    if (read_body(req, body, sizeof(body)) < 0) return httpd_resp_sendstr(req, "Request too long.");
    form_field(body, "pw", pw, sizeof(pw));
    if (!app_set_ap_password(pw)) return httpd_resp_sendstr(req, "Use 8 to 63 characters.");
    return httpd_resp_sendstr(req, "Setup network password changed. It takes effect the next time the setup network starts.");
}

// Anything else (phone captive-portal probes etc.): redirect to the page.
static esp_err_t h_404(httpd_req_t *req, httpd_err_code_t err)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    return httpd_resp_send(req, "", 0);
}

void portal_start(void)
{
    if (server) return;
    httpd_config_t c = HTTPD_DEFAULT_CONFIG();
    c.max_uri_handlers = 8;
    c.lru_purge_enable = true;
    c.stack_size = 6144;
    if (httpd_start(&server, &c) != ESP_OK) { server = NULL; ESP_LOGE(TAG, "HTTP server failed"); return; }
    const httpd_uri_t u[] = {
        { .uri = "/",       .method = HTTP_GET,  .handler = h_root },
        { .uri = "/status", .method = HTTP_GET,  .handler = h_status },
        { .uri = "/scan",   .method = HTTP_GET,  .handler = h_scan },
        { .uri = "/save",   .method = HTTP_POST, .handler = h_save },
        { .uri = "/forget", .method = HTTP_POST, .handler = h_forget },
        { .uri = "/appass", .method = HTTP_POST, .handler = h_appass },
    };
    for (size_t i = 0; i < sizeof(u) / sizeof(u[0]); i++) httpd_register_uri_handler(server, &u[i]);
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, h_404);
    dns_run = true;
    if (!dns_task_handle) xTaskCreate(dns_task, "dns", 3072, NULL, 4, &dns_task_handle);
    ESP_LOGI(TAG, "setup portal running at http://192.168.4.1/");
}

void portal_stop(void)
{
    dns_run = false;
    if (server) { httpd_stop(server); server = NULL; }
    ESP_LOGI(TAG, "setup portal stopped");
}
