#include "setup_mode.h"
#include "beacon_tracker.h"
#include "cellular_protocol.h"
#include "alert_message.h"
#include "positioning_preview.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_http_server.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "lwip/ip4_addr.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#include "lwip/err.h"
#include "lwip/sys.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include "esp_system.h"
#include "esp_system.h"

// External normally-open button between GPIO 38 and GND (internal pull-up).
// Freenove shares GPIO 38 with microSD CMD: keep the SD slot empty.
#define BUTTON_GPIO     GPIO_NUM_38
#define LED_GPIO        GPIO_NUM_2
#define WIFI_SSID       "Backseat Minder"
#define WIFI_PASS       ""
#define SETUP_IP        "192.168.4.1"

#define NVS_NAMESPACE   "bsm_cfg"
#define NVS_KEY_NAME    "name"
#define NVS_KEY_PHONE   "phone"
#define NVS_KEY_EC1     "ec1"
#define NVS_KEY_EC2     "ec2"
#define NVS_KEY_EC3     "ec3"
#define NVS_KEY_EMERG   "emerg_alerts"
#define NVS_KEY_CALL    "emerg_call"

#define MAX_PHONE_LEN   32
// Room for up to 63 four-byte UTF-8 characters plus the terminator.
#define MAX_NAME_LEN    253

static const char *TAG = "setup_mode";

// ─── State ─────────────────────────────────────────────────────────────
static volatile bool setup_confirmed = false;
static httpd_handle_t server = NULL;
static TaskHandle_t dns_task_handle = NULL;
static int s_dns_socket = -1;
static esp_netif_t *s_ap_netif = NULL;
static bool s_netif_inited = false;
static bool s_eventloop_inited = false;
static bool s_wifi_inited = false;
static bool s_wifi_started = false;
extern const char positioning_script[] asm("_binary_setup_positioning_js_start");
extern const char keyboard_script[] asm("_binary_setup_keyboard_js_start");

// ─── NVS Helpers ───────────────────────────────────────────────────────

typedef struct {
    char name[MAX_NAME_LEN];
    char phone[MAX_PHONE_LEN];
    char ec1[MAX_PHONE_LEN];
    char ec2[MAX_PHONE_LEN];
    char ec3[MAX_PHONE_LEN];
    char emergency_call_number[MAX_PHONE_LEN];
    bool emerg_alerts;
} bsm_config_t;

static void nvs_load_config(bsm_config_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->emerg_alerts = false;

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) return;

    size_t len;

    len = sizeof(cfg->name);
    nvs_get_str(h, NVS_KEY_NAME, cfg->name, &len);

    len = sizeof(cfg->phone);
    nvs_get_str(h, NVS_KEY_PHONE, cfg->phone, &len);

    len = sizeof(cfg->ec1);
    nvs_get_str(h, NVS_KEY_EC1, cfg->ec1, &len);

    len = sizeof(cfg->ec2);
    nvs_get_str(h, NVS_KEY_EC2, cfg->ec2, &len);

    len = sizeof(cfg->ec3);
    nvs_get_str(h, NVS_KEY_EC3, cfg->ec3, &len);

    len = sizeof(cfg->emergency_call_number);
    nvs_get_str(h, NVS_KEY_CALL, cfg->emergency_call_number, &len);

    uint8_t ea = 0;
    nvs_get_u8(h, NVS_KEY_EMERG, &ea);
    cfg->emerg_alerts = (ea == 1);

    nvs_close(h);
}

static esp_err_t nvs_save_config(const bsm_config_t *cfg)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open failed: %s", esp_err_to_name(err));
        return err;
    }

    err = nvs_set_str(h, NVS_KEY_NAME, cfg->name);
    if (err == ESP_OK) err = nvs_set_str(h, NVS_KEY_PHONE, cfg->phone);
    if (err == ESP_OK) err = nvs_set_str(h, NVS_KEY_EC1, cfg->ec1);
    if (err == ESP_OK) err = nvs_set_str(h, NVS_KEY_EC2, cfg->ec2);
    if (err == ESP_OK) err = nvs_set_str(h, NVS_KEY_EC3, cfg->ec3);
    if (err == ESP_OK) err = nvs_set_str(h, NVS_KEY_CALL, cfg->emergency_call_number);
    if (err == ESP_OK) err = nvs_set_u8(h, NVS_KEY_EMERG, cfg->emerg_alerts ? 1 : 0);
    if (err == ESP_OK) err = nvs_commit(h);
    if (err != ESP_OK)
        ESP_LOGE(TAG, "Saving configuration failed: %s", esp_err_to_name(err));

    nvs_close(h);
    return err;
}

// ─── URL Decode ────────────────────────────────────────────────────────

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static bool url_decode(const char *src, const char *end, char *dst, size_t dst_size)
{
    while (src < end && dst_size > 1) {
        if (*src == '%') {
            if (end - src < 3) break;
            const int hi = hex_digit(src[1]);
            const int lo = hex_digit(src[2]);
            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) break;
            *dst++ = static_cast<char>((hi << 4) | lo);
            src += 3;
        } else {
            *dst++ = *src == '+' ? ' ' : *src;
            ++src;
        }
        --dst_size;
    }
    *dst = '\0';
    return src == end;
}

// Extract a named field from an application/x-www-form-urlencoded body.
// A missing field is empty. Return false if the full value could not be decoded.
static bool form_get_field(const char *body, const char *key, char *out, size_t out_size)
{
    out[0] = '\0';
    size_t key_len = strlen(key);
    const char *p = body;

    while (*p) {
        const char *end = p + strcspn(p, "&");
        const char *eq = static_cast<const char *>(memchr(p, '=', end - p));
        if (eq && static_cast<size_t>(eq - p) == key_len && strncmp(p, key, key_len) == 0)
            return url_decode(eq + 1, end, out, out_size);
        p = *end ? end + 1 : end;
    }
    return true;
}

static void normalize_phone_number(char *number)
{
    char *out = number;
    for (const char *p = number; *p; ++p) {
        if (*p == ' ' || *p == '-' || *p == '(' || *p == ')' || *p == '.') continue;
        *out++ = *p;
    }
    *out = '\0';
}

// ─── HTML ──────────────────────────────────────────────────────────────

// We build the portal HTML dynamically to inject saved values.
// Heap-allocated in the handler; includes space for escaped saved values.
#define PORTAL_HTML_MAXLEN 10240

static std::string html_escape(const char *value)
{
    std::string escaped;
    for (; *value; ++value) {
        switch (*value) {
        case '&': escaped += "&amp;"; break;
        case '\'': escaped += "&#39;"; break;
        case '"': escaped += "&quot;"; break;
        case '<': escaped += "&lt;"; break;
        case '>': escaped += "&gt;"; break;
        default: escaped += *value; break;
        }
    }
    return escaped;
}

static bool build_portal_html(char *buf, size_t buf_size, const bsm_config_t *cfg)
{
    const int length = snprintf(buf, buf_size,
        "<!DOCTYPE html><html><head>"
        "<meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<meta charset='UTF-8'>"
        "<title>Backseat Minder Setup</title>"
        "<link rel='preconnect' href='https://fonts.googleapis.com'>"
        "<link rel='preconnect' href='https://fonts.gstatic.com' crossorigin>"
        "<link href='https://fonts.googleapis.com/css2?family=DM+Mono:wght@400;500&family=DM+Sans:wght@400;500;700&display=swap' rel='stylesheet'>"
        "<style>"
        ":root{"
          "--bg:#0a0a0a;--surface:#141414;--border:#2a2a2a;--border-focus:#4ecca3;"
          "--accent:#4ecca3;--accent-dim:#1a3d35;--text:#f0f0f0;--muted:#666;"
          "--danger:#ff6b6b;--radius:12px;"
        "}"
        "*{box-sizing:border-box;margin:0;padding:0;}"
        "[hidden]{display:none!important;}"
        "body{"
          "background:var(--bg);color:var(--text);"
          "font-family:'DM Sans',sans-serif;"
          "min-height:100vh;display:flex;flex-direction:column;"
          "align-items:center;justify-content:flex-start;"
          "padding:32px 20px 48px;"
        "}"
        ".card{"
          "background:var(--surface);border:1px solid var(--border);"
          "border-radius:20px;padding:32px 28px;width:100%%;max-width:420px;"
          "box-shadow:0 0 60px rgba(78,204,163,0.04);"
        "}"
        ".header{display:flex;align-items:center;gap:12px;margin-bottom:8px;}"
        ".dot{"
          "width:10px;height:10px;border-radius:50%%;background:var(--accent);"
          "flex-shrink:0;"
          "animation:pulse 1.8s ease-in-out infinite;"
        "}"
        "@keyframes pulse{0%%,100%%{opacity:1;box-shadow:0 0 0 0 rgba(78,204,163,0.4);}50%%{opacity:0.6;box-shadow:0 0 0 6px rgba(78,204,163,0);}}"
        "h1{font-size:1.25rem;font-weight:700;letter-spacing:-0.01em;}"
        ".subtitle{color:var(--muted);font-size:0.85rem;margin-bottom:28px;margin-top:6px;line-height:1.5;}"
        ".divider{border:none;border-top:1px solid var(--border);margin:24px 0;}"
        ".section-label{"
          "font-family:'DM Mono',monospace;font-size:0.7rem;letter-spacing:0.12em;"
          "text-transform:uppercase;color:var(--muted);margin-bottom:12px;"
        "}"
        ".field{margin-bottom:14px;}"
        ".field label{display:block;font-size:0.8rem;color:#aaa;margin-bottom:5px;font-weight:500;}"
        ".field input[type=tel],.field input[type=text]{"
          "width:100%%;background:#1a1a1a;border:1px solid var(--border);"
          "border-radius:var(--radius);padding:11px 14px;"
          "color:var(--text);font-family:'DM Sans',sans-serif;font-size:16px;"
          "outline:none;transition:border-color 0.2s,box-shadow 0.2s;"
          "appearance:none;"
        "}"
        ".field input[type=tel]:focus,.field input[type=text]:focus{"
          "border-color:var(--border-focus);"
          "box-shadow:0 0 0 3px rgba(78,204,163,0.12);"
        "}"
        ".field input::placeholder{color:#3a3a3a;}"
        ".optional-tag{"
          "font-family:'DM Mono',monospace;font-size:0.65rem;color:var(--muted);"
          "letter-spacing:0.05em;margin-left:6px;vertical-align:middle;"
        "}"
        ".toggle-row{"
          "display:flex;align-items:flex-start;gap:14px;"
          "background:#111;border:1px solid var(--border);"
          "border-radius:var(--radius);padding:14px 16px;cursor:pointer;"
          "transition:border-color 0.2s;"
        "}"
        ".toggle-row:has(input:checked){border-color:var(--accent-dim);background:var(--accent-dim);}"
        ".toggle-row input[type=checkbox]{accent-color:var(--accent);width:18px;height:18px;flex-shrink:0;margin-top:1px;cursor:pointer;}"
        ".toggle-text .label{font-size:0.9rem;font-weight:600;margin-bottom:3px;}"
        ".toggle-text .desc{font-size:0.78rem;color:var(--muted);line-height:1.45;}"
        ".toggle-text .desc em{color:var(--danger);font-style:normal;font-weight:600;}"
        ".positioning{margin-bottom:24px;}"
        ".preview{margin-top:12px;}"
        ".preview-frame{aspect-ratio:4/3;border-radius:var(--radius);background:#000;overflow:hidden;}"
        ".preview img{display:block;width:100%%;height:100%%;object-fit:contain;}"
        ".preview img[hidden]{display:block!important;visibility:hidden;}"
        ".preview p{font-size:0.78rem;color:#aaa;line-height:1.5;margin-top:8px;}"
        "button[type=submit]{"
          "width:100%%;margin-top:28px;"
          "background:var(--accent);color:#0a0a0a;"
          "border:none;border-radius:var(--radius);"
          "padding:15px;font-family:'DM Sans',sans-serif;"
          "font-size:0.95rem;font-weight:700;letter-spacing:0.01em;"
          "cursor:pointer;transition:opacity 0.15s,transform 0.1s;"
        "}"
        "button[type=submit]:hover{opacity:0.9;}"
        "button[type=submit]:active{transform:scale(0.98);}"
        ".required-note{font-size:0.72rem;color:var(--muted);margin-top:18px;text-align:center;}"
        "</style><script src='/keyboard.js' defer></script>"
        "<script src='/positioning.js' defer></script></head><body>"
        "<div class='card'>"
          "<div class='header'><div class='dot'></div><h1>Backseat Minder</h1></div>"
          "<p class='subtitle'>Configure your device. Settings are saved on-board<br>and restored after reboot.</p>"

          "<section class='positioning' aria-label='Camera positioning'>"
            "<label class='toggle-row' for='view-positioning'>"
              "<input type='checkbox' id='view-positioning' aria-controls='positioning-preview'>"
              "<div class='toggle-text'>"
                "<div class='label'>View positioning</div>"
                "<div class='desc'>Show the camera view to check where your device is pointing.</div>"
              "</div>"
            "</label>"
            "<div class='preview' id='positioning-preview' hidden>"
              "<div class='preview-frame'>"
                "<img id='positioning-image' width='320' height='240' hidden alt='Live camera positioning preview'>"
              "</div>"
              "<p id='positioning-status' role='status' aria-live='polite'>Waiting for camera...</p>"
              "<p>Adjust the device until the back seats are in view. Preview refreshes once per second.</p>"
            "</div>"
          "</section>"

          "<form action='/confirm' method='POST'>"

          "<p class='section-label'>Your details</p>"
          "<div class='field'>"
            "<label for='name'>Name <span style='color:#ff6b6b'>*</span></label>"
            "<input type='text' id='name' name='name' autocomplete='name' enterkeyhint='done' maxlength='63' required placeholder='Your name' value='%s'>"
            "<small>Use letters without accents. Spaces, apostrophes and hyphens are welcome.</small>"
          "</div>"
          "<div class='field'>"
            "<label for='phone'>Mobile number <span style='color:#ff6b6b'>*</span></label>"
            "<input type='tel' id='phone' name='phone' enterkeyhint='done' placeholder='+1 555 000 0000' value='%s'>"
          "</div>"

          "<hr class='divider'>"

          "<p class='section-label'>Emergency contacts <span class='optional-tag'>optional</span></p>"
          "<div class='field'>"
            "<label for='ec1'>Contact 1</label>"
            "<input type='tel' id='ec1' name='ec1' enterkeyhint='done' placeholder='+1 555 000 0001' value='%s'>"
          "</div>"
          "<div class='field'>"
            "<label for='ec2'>Contact 2</label>"
            "<input type='tel' id='ec2' name='ec2' enterkeyhint='done' placeholder='+1 555 000 0002' value='%s'>"
          "</div>"
          "<div class='field'>"
            "<label for='ec3'>Contact 3</label>"
            "<input type='tel' id='ec3' name='ec3' enterkeyhint='done' placeholder='+1 555 000 0003' value='%s'>"
          "</div>"

          "<hr class='divider'>"

          "<p class='section-label'>Alerts</p>"
          "<label class='toggle-row'>"
            "<input type='checkbox' name='emerg_alerts' value='1' %s>"
            "<div class='toggle-text'>"
              "<div class='label'>Emergency alerts</div>"
              "<div class='desc'>Enable voice calls to the number below.</div>"
            "</div>"
          "</label>"
          "<div class='field'>"
            "<label for='emerg_call'>Emergency call number</label>"
            "<input type='tel' id='emerg_call' name='emerg_call' enterkeyhint='done' maxlength='%u' placeholder='+1 555 000 0004' value='%s'>"
            "<small>Used for Test Call and automatic escalation. Leave blank to skip voice calls.</small>"
          "</div>"

          "<button type='submit'>Confirm &amp; Start</button>"
          "<p class='required-note'>* required</p>"

          "</form>"
        "</div>"
        "</body></html>",
        html_escape(cfg->name).c_str(),
        html_escape(cfg->phone).c_str(),
        html_escape(cfg->ec1).c_str(),
        html_escape(cfg->ec2).c_str(),
        html_escape(cfg->ec3).c_str(),
        cfg->emerg_alerts ? "checked" : "",
        MAX_PHONE_LEN - 1u,
        html_escape(cfg->emergency_call_number).c_str()
    );
    return length >= 0 && static_cast<size_t>(length) < buf_size;
}

static const char *CONFIRM_HTML =
    "<!DOCTYPE html><html><head>"
    "<meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<meta charset='UTF-8'>"
    "<title>All Set</title>"
    "<link href='https://fonts.googleapis.com/css2?family=DM+Sans:wght@400;700&display=swap' rel='stylesheet'>"
    "<style>"
    "body{margin:0;min-height:100vh;display:flex;flex-direction:column;"
    "align-items:center;justify-content:center;"
    "background:#0a0a0a;color:#f0f0f0;font-family:'DM Sans',sans-serif;"
    "text-align:center;padding:24px;box-sizing:border-box;}"
    ".icon{font-size:3rem;margin-bottom:16px;color:#4ecca3;}"
    "h1{font-size:1.5rem;margin-bottom:8px;color:#4ecca3;}"
    "p{color:#666;font-size:0.9rem;line-height:1.6;}"
    "</style></head><body>"
    "<div class='icon'>&#10003;</div>"
    "<h1>All Set!</h1>"
    "<p>Backseat Minder is now active.<br>Your settings have been saved.<br>You can close this page.</p>"
    "</body></html>";

// ─── DNS HIJACK TASK ────────────────────────────────────────────────

static void dns_server_task(void *pvParameters)
{
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    s_dns_socket = sock;

    struct sockaddr_in server_addr{};
    server_addr.sin_family = AF_INET;
    server_addr.sin_port = htons(53);
    server_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    bind(sock, (struct sockaddr *)&server_addr, sizeof(server_addr));

    uint8_t buffer[512];

    while (true)
    {
        struct sockaddr_in client_addr{};
        socklen_t len = sizeof(client_addr);

        int recv_len = recvfrom(sock, buffer, sizeof(buffer), 0,
                                (struct sockaddr *)&client_addr, &len);

        if (recv_len < 12) continue;

        buffer[2] |= 0x80;
        buffer[7] = buffer[5];

        int idx = recv_len;

        buffer[idx++] = 0xC0; buffer[idx++] = 0x0C;
        buffer[idx++] = 0x00; buffer[idx++] = 0x01;
        buffer[idx++] = 0x00; buffer[idx++] = 0x01;
        buffer[idx++] = 0x00; buffer[idx++] = 0x00;
        buffer[idx++] = 0x00; buffer[idx++] = 0x3C;
        buffer[idx++] = 0x00; buffer[idx++] = 0x04;
        buffer[idx++] = 192;  buffer[idx++] = 168;
        buffer[idx++] = 4;    buffer[idx++] = 1;

        sendto(sock, buffer, idx, 0,
               (struct sockaddr *)&client_addr, len);
    }
}

// ─── HTTP HANDLERS ────────────────────────────────────────────────

static esp_err_t root_get_handler(httpd_req_t *req)
{
    bsm_config_t cfg;
    nvs_load_config(&cfg);

    char *html = (char *)malloc(PORTAL_HTML_MAXLEN);
    if (!html) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    if (!build_portal_html(html, PORTAL_HTML_MAXLEN, &cfg)) {
        free(html);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);

    free(html);
    return ESP_OK;
}

static esp_err_t positioning_script_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/javascript; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, positioning_script, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t keyboard_script_get_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/javascript; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, keyboard_script, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t positioning_get_handler(httpd_req_t *req)
{
    size_t length = 0;
    uint8_t *jpeg = positioning_preview_snapshot(&length);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!jpeg) {
        // Capture is asynchronous: never wait here and hold up the setup form.
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_hdr(req, "Retry-After", "1");
        return httpd_resp_send(req, "Camera frame not ready", HTTPD_RESP_USE_STRLEN);
    }
    httpd_resp_set_type(req, "image/jpeg");
    const esp_err_t result = httpd_resp_send(req, reinterpret_cast<const char *>(jpeg), length);
    free(jpeg); // No preview/cache lock is held while serving a slow client.
    return result;
}

static esp_err_t confirm_post_handler(httpd_req_t *req)
{
    // Read POST body
    int total_len = req->content_len;
    if (total_len <= 0 || total_len > 2048) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Please submit the setup form with a name.");
        return ESP_FAIL;
    }

    char *body = (char *)malloc(total_len + 1);
    if (!body) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    int received = 0;
    while (received < total_len) {
        int ret = httpd_req_recv(req, body + received, total_len - received);
        if (ret <= 0) break;
        received += ret;
    }
    body[received] = '\0';
    if (received != total_len || strlen(body) != static_cast<size_t>(total_len)) {
        free(body);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Incomplete setup form. Please try again.");
        return ESP_FAIL;
    }

    bsm_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));

    form_get_field(body, "name", cfg.name, sizeof(cfg.name));
    form_get_field(body, "phone", cfg.phone, sizeof(cfg.phone));
    form_get_field(body, "ec1",   cfg.ec1,   sizeof(cfg.ec1));
    form_get_field(body, "ec2",   cfg.ec2,   sizeof(cfg.ec2));
    form_get_field(body, "ec3",   cfg.ec3,   sizeof(cfg.ec3));
    bool call_number_ok = form_get_field(body, "emerg_call", cfg.emergency_call_number,
                                         sizeof(cfg.emergency_call_number));
    if (cfg.emergency_call_number[0]) {
        normalize_phone_number(cfg.emergency_call_number);
        call_number_ok = call_number_ok && cellular::valid_call_number(cfg.emergency_call_number);
    }

    char ea_val[4] = {};
    form_get_field(body, "emerg_alerts", ea_val, sizeof(ea_val));
    cfg.emerg_alerts = (strcmp(ea_val, "1") == 0);

    free(body);

    if (!call_number_ok) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req,
            "<!DOCTYPE html><meta name='viewport' content='width=device-width,initial-scale=1'>"
            "<h1>Check the emergency call number</h1>"
            "<p>Enter a phone number with 7 to 15 digits and an optional leading +, "
            "a supported short code (911 or 933), or leave the field blank.</p>"
            "<p><a href='/'>Return to setup</a></p>", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }

    char alert[cellular::MAX_MESSAGE + 1];
    if (!build_alert_message(cfg.name, alert, sizeof(alert))) {
        httpd_resp_set_status(req, "400 Bad Request");
        httpd_resp_set_type(req, "text/html");
        httpd_resp_send(req,
            "<!DOCTYPE html><meta name='viewport' content='width=device-width,initial-scale=1'>"
            "<h1>Please enter your name</h1>"
            "<p>A name is required. Use up to 63 characters without accents, "
            "and avoid special symbols. Spaces, apostrophes and hyphens are allowed.</p>"
            "<p><a href='/'>Return to setup</a></p>", HTTPD_RESP_USE_STRLEN);
        return ESP_FAIL;
    }
    if (nvs_save_config(&cfg) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Contact configuration saved");
    positioning_preview_set_active(false);

    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, CONFIRM_HTML, HTTPD_RESP_USE_STRLEN);
    setup_confirmed = true;
    return ESP_OK;
}

static esp_err_t redirect_handler(httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// ─── HTTP SERVER ────────────────────────────────────────────────

static httpd_handle_t start_webserver(void)
{
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.recv_wait_timeout = 10;
    config.send_wait_timeout = 10;
    config.max_uri_handlers = 20;

    httpd_handle_t hdl = NULL;
    if (httpd_start(&hdl, &config) != ESP_OK) return NULL;

    // ── Core handlers ──────────────────────────────────────────
    httpd_uri_t root    = { "/",       HTTP_GET,  root_get_handler,     NULL };
    httpd_uri_t confirm = { "/confirm",HTTP_POST, confirm_post_handler, NULL };
    httpd_uri_t preview = { "/positioning.jpg", HTTP_GET, positioning_get_handler, NULL };
    httpd_uri_t script = { "/positioning.js", HTTP_GET, positioning_script_get_handler, NULL };
    httpd_uri_t keyboard = { "/keyboard.js", HTTP_GET, keyboard_script_get_handler, NULL };

    // ── Captive portal detection endpoints ─────────────────────
    // Android / Chrome
    httpd_uri_t and1 = { "/generate_204",                    HTTP_GET, redirect_handler, NULL };
    httpd_uri_t and2 = { "/gen_204",                         HTTP_GET, redirect_handler, NULL };
    httpd_uri_t and3 = { "/connectivitycheck.gstatic.com",   HTTP_GET, redirect_handler, NULL };
    // iOS / macOS
    httpd_uri_t ios1 = { "/hotspot-detect.html",             HTTP_GET, redirect_handler, NULL };
    httpd_uri_t ios2 = { "/library/test/success.html",       HTTP_GET, redirect_handler, NULL };
    httpd_uri_t ios3 = { "/bag",                             HTTP_GET, redirect_handler, NULL };
    // Windows
    httpd_uri_t win1 = { "/connecttest.txt",                 HTTP_GET, redirect_handler, NULL };
    httpd_uri_t win2 = { "/ncsi.txt",                        HTTP_GET, redirect_handler, NULL };
    httpd_uri_t win3 = { "/redirect",                        HTTP_GET, redirect_handler, NULL };
    // Firefox
    httpd_uri_t ff1  = { "/canonical.html",                  HTTP_GET, redirect_handler, NULL };
    httpd_uri_t ff2  = { "/success.txt",                     HTTP_GET, redirect_handler, NULL };

    // ── Catch-all wildcard — MUST be registered last ───────────
    // Redirects any URL not matched above, so the portal always
    // pops up regardless of which probe URL the OS tries first.
    httpd_uri_t wild = { "/*",         HTTP_GET,  redirect_handler,     NULL };

    httpd_register_uri_handler(hdl, &root);
    httpd_register_uri_handler(hdl, &confirm);
    httpd_register_uri_handler(hdl, &preview);
    httpd_register_uri_handler(hdl, &script);
    httpd_register_uri_handler(hdl, &keyboard);
    httpd_register_uri_handler(hdl, &and1);
    httpd_register_uri_handler(hdl, &and2);
    httpd_register_uri_handler(hdl, &and3);
    httpd_register_uri_handler(hdl, &ios1);
    httpd_register_uri_handler(hdl, &ios2);
    httpd_register_uri_handler(hdl, &ios3);
    httpd_register_uri_handler(hdl, &win1);
    httpd_register_uri_handler(hdl, &win2);
    httpd_register_uri_handler(hdl, &win3);
    httpd_register_uri_handler(hdl, &ff1);
    httpd_register_uri_handler(hdl, &ff2);
    httpd_register_uri_handler(hdl, &wild);

    return hdl;
}

// ─── AP START ────────────────────────────────────────────────

static esp_err_t start_ap(void)
{
    // esp_netif_init and esp_event_loop_create_default are one-time inits —
    // calling them again after teardown causes silent failures on ESP-IDF v5.
    // We track whether they have been called and skip if already done.
    if (!s_netif_inited) {
        const esp_err_t err = esp_netif_init();
        if (err != ESP_OK) return err;
        s_netif_inited = true;
    }
    if (!s_eventloop_inited) {
        const esp_err_t err = esp_event_loop_create_default();
        if (err != ESP_OK) return err;
        s_eventloop_inited = true;
    }

    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_ap_netif) return ESP_ERR_NO_MEM;
    esp_netif_t *ap_netif = s_ap_netif;

    esp_netif_ip_info_t ip_info;
    ip_info.ip.addr      = ipaddr_addr(SETUP_IP);
    ip_info.gw.addr      = ipaddr_addr(SETUP_IP);
    ip_info.netmask.addr = ipaddr_addr("255.255.255.0");

    esp_err_t err = esp_netif_dhcps_stop(ap_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) return err;
    err = esp_netif_set_ip_info(ap_netif, &ip_info);
    if (err != ESP_OK) return err;
    err = esp_netif_dhcps_start(ap_netif);
    if (err != ESP_OK) return err;

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    // This AP serves a setup form and occasional preview frames. Bound its
    // buffers so the camera and network tasks retain internal RAM headroom.
    cfg.static_rx_buf_num = 6;
    cfg.dynamic_rx_buf_num = 16;
    cfg.dynamic_tx_buf_num = 16;
    cfg.rx_ba_win = 6;
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) return err;
    s_wifi_inited = true;
    err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err != ESP_OK) return err;

    wifi_config_t wifi_config = {};
    strncpy((char *)wifi_config.ap.ssid,     WIFI_SSID, sizeof(wifi_config.ap.ssid));
    strncpy((char *)wifi_config.ap.password, WIFI_PASS, sizeof(wifi_config.ap.password));

    wifi_config.ap.ssid_len       = strlen(WIFI_SSID);
    wifi_config.ap.max_connection = 4;
    wifi_config.ap.authmode       = WIFI_AUTH_OPEN;

    err = esp_wifi_set_config(WIFI_IF_AP, &wifi_config);
    if (err != ESP_OK) return err;
    err = esp_wifi_start();
    if (err != ESP_OK) return err;
    s_wifi_started = true;

    if (xTaskCreate(dns_server_task, "dns_server", 4096, NULL, 5,
                    &dns_task_handle) != pdPASS) return ESP_ERR_NO_MEM;

    ESP_LOGI(TAG, "AP + DNS started");
    return ESP_OK;
}

static void stop_ap()
{
    if (dns_task_handle) {
        vTaskDelete(dns_task_handle);
        dns_task_handle = NULL;
    }
    if (s_dns_socket >= 0) {
        close(s_dns_socket);
        s_dns_socket = -1;
    }
    if (server) {
        httpd_stop(server);
        server = NULL;
    }
    if (s_wifi_started) {
        esp_wifi_stop();
        s_wifi_started = false;
    }
    if (s_wifi_inited) {
        esp_wifi_deinit();
        s_wifi_inited = false;
    }
    if (s_ap_netif) {
        esp_netif_destroy_default_wifi(s_ap_netif);
        s_ap_netif = NULL;
    }
}

// ─── PUBLIC API ────────────────────────────────────────────────

bool setup_mode_get_name(char *buffer, size_t capacity)
{
    if (!buffer || capacity == 0) return false;
    buffer[0] = '\0';
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) return false;
    size_t length = capacity;
    const esp_err_t result = nvs_get_str(handle, NVS_KEY_NAME, buffer, &length);
    nvs_close(handle);
    if (result != ESP_OK || !buffer[0]) {
        buffer[0] = '\0';
        return false;
    }
    return true;
}

static bool get_saved_number(const char *key, char *buffer, size_t capacity,
                             bool (*valid_number)(const char *))
{
    if (!buffer || capacity == 0) return false;
    buffer[0] = '\0';
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) return false;
    char saved[MAX_PHONE_LEN] = {};
    size_t length = sizeof(saved);
    const esp_err_t result = nvs_get_str(handle, key, saved, &length);
    nvs_close(handle);
    if (result != ESP_OK) return false;

    normalize_phone_number(saved);
    if (!valid_number(saved)) return false;
    const size_t count = strlen(saved) + 1;
    if (count > capacity) return false;
    memcpy(buffer, saved, count);
    return true;
}

bool setup_mode_get_contact(unsigned index, char *buffer, size_t capacity)
{
    const char *keys[] = {NVS_KEY_PHONE, NVS_KEY_EC1, NVS_KEY_EC2, NVS_KEY_EC3};
    if (index >= sizeof(keys) / sizeof(keys[0])) {
        if (buffer && capacity) buffer[0] = '\0';
        return false;
    }
    return get_saved_number(keys[index], buffer, capacity, cellular::valid_number);
}

bool setup_mode_get_phone_number(char *buffer, size_t capacity) {
    return setup_mode_get_contact(0, buffer, capacity);
}
bool setup_mode_get_emergency_call_number(char *buffer, size_t capacity) {
    return get_saved_number(NVS_KEY_CALL, buffer, capacity, cellular::valid_call_number);
}
bool setup_mode_emergency_alerts_enabled() {
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) return false;
    uint8_t enabled = 0;
    nvs_get_u8(handle, NVS_KEY_EMERG, &enabled);
    nvs_close(handle);
    return enabled == 1;
}

void setup_mode_init()
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ESP_ERROR_CHECK(nvs_flash_init());
    }

    gpio_reset_pin(BUTTON_GPIO);
    gpio_set_direction(BUTTON_GPIO, GPIO_MODE_INPUT);
    gpio_set_pull_mode(BUTTON_GPIO, GPIO_PULLUP_ONLY);
}

bool setup_mode_button_pressed()
{
    if (gpio_get_level(BUTTON_GPIO) != 0) return false;
    vTaskDelay(pdMS_TO_TICKS(50));
    return gpio_get_level(BUTTON_GPIO) == 0;
}

void enter_setup_mode()
{
    ESP_LOGI(TAG, "Entering setup mode");

    // Setup runs on the monitoring task and can wait for the user indefinitely.
    const bool watchdog_active = esp_task_wdt_status(nullptr) == ESP_OK;
    constexpr int64_t LED_BLINK_INTERVAL_US = 200000;
    static bool led_state;
    led_state = true;
    gpio_set_level(LED_GPIO, led_state);

    // Keep flashing while BLE shuts down and the setup portal starts.
    esp_timer_handle_t led_timer = nullptr;
    esp_timer_create_args_t led_timer_args{};
    led_timer_args.callback = [](void *) {
        led_state = !led_state;
        gpio_set_level(LED_GPIO, led_state);
    };
    led_timer_args.name = "setup_led";
    esp_err_t led_err = esp_timer_create(&led_timer_args, &led_timer);
    if (led_err == ESP_OK) {
        led_err = esp_timer_start_periodic(led_timer, LED_BLINK_INTERVAL_US);
        if (led_err != ESP_OK) {
            esp_timer_delete(led_timer);
            led_timer = nullptr;
        }
    }
    if (led_err != ESP_OK) {
        ESP_LOGW(TAG, "Could not start setup LED timer: %s", esp_err_to_name(led_err));
    }

    setup_confirmed = false;
    // Setup blocks the monitoring loop and reboots on completion, so scanning
    // is unnecessary here. Deinitialize BLE before Wi-Fi needs internal RAM.
    ESP_LOGI(TAG, "Internal RAM before BLE shutdown: %u bytes",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    const bool beacon_stopped = beacon_tracker_stop();
    ESP_LOGI(TAG, "Internal RAM available for setup: %u bytes (largest block %u)",
             static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
             static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    esp_err_t err = beacon_stopped ? start_ap() : ESP_FAIL;
    if (err == ESP_OK) {
        server = start_webserver();
        if (!server) err = ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Setup startup failed: %s; returning to monitoring",
                 esp_err_to_name(err));
        if (led_timer) {
            esp_timer_stop(led_timer);
            esp_timer_delete(led_timer);
        }
        gpio_set_level(LED_GPIO, 0);
        stop_ap();
        beacon_tracker_init();
        // One failed attempt per press; holding the button must not retry in
        // a tight loop and repeatedly allocate network resources.
        while (gpio_get_level(BUTTON_GPIO) == 0) {
            if (watchdog_active) esp_task_wdt_reset();
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        return;
    }
    positioning_preview_set_active(true);
    ESP_LOGI(TAG, "Setup ready: join '%s' and open http://%s", WIFI_SSID, SETUP_IP);

    // The entry hold must be released before a new press can exit setup.
    bool exit_button_armed = false;

    while (!setup_confirmed)
    {
        if (!exit_button_armed) {
            if (gpio_get_level(BUTTON_GPIO) != 0) {
                vTaskDelay(pdMS_TO_TICKS(50));
                exit_button_armed = gpio_get_level(BUTTON_GPIO) != 0;
            }
        } else if (setup_mode_button_pressed()) {
            ESP_LOGI(TAG, "Setup button pressed again; exiting with saved settings");
            break;
        }
        if (!led_timer) {
            led_state = !led_state;
            gpio_set_level(LED_GPIO, led_state);
        }
        if (watchdog_active) esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    positioning_preview_set_active(false);
    stop_ap();
    // Do NOT call esp_event_loop_delete_default() or esp_netif_deinit() here.
    // These are one-time inits on ESP-IDF v5 and cannot be safely re-initialized
    // in the same session. The event loop and netif stack stay up between
    // setup mode sessions; only the wifi driver and AP netif are torn down.

    while (gpio_get_level(BUTTON_GPIO) == 0) {
        if (watchdog_active) esp_task_wdt_reset();
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    ESP_LOGI(TAG, "Exiting setup mode — rebooting");
    vTaskDelay(pdMS_TO_TICKS(500)); // flush logs before reboot
    esp_restart();
}
