# esp32_web Examples

Complete pieces of application code for [esp32_web](README.md). Each one compiles as it stands; the functions
marked "the app's" are placeholders for what a product has.

- [A module in the web shell](#a-module-in-the-web-shell)
- [Trusting the device's access point](#trusting-the-devices-access-point)

## A module in the web shell

A lamp with a switch and a brightness, an uptime on the overview, and a Blink button whose work runs in a task of its
own, so the server keeps answering meanwhile. The module serves the HTTP/JSON contract on its own routes and adds an
entry to the shell. Settings:

```
CONFIG_WEB_SHELL=y
CONFIG_WEB_PASSWORD="change-me-now"
CONFIG_CJSON_NESTING_LIMIT=16
```

The component holding this code parses JSON, so it declares `espressif/cjson` in its own `idf_component.yml`.

```c
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "cJSON.h"
#include "esp_check.h"
#include "esp_timer.h"
#include "esp32_web.h"

#define TAG "lamp"
#define BODY_MAX 256
#define MEMBERS_MAX 8

/* The app's: sets the lamp. */
void lamp_apply(bool on, int level);

/* Written by the server task only. */
static bool s_on;
static int s_level = 50;
/* Set by the server task, cleared by the blink task. */
static volatile bool s_blinking;
static TaskHandle_t s_blink_task;

static const char UI[] =
    "{\"schema\":1,\"sections\":["
    "{\"type\":\"status\",\"poll\":2000,\"fields\":["
    "{\"key\":\"uptime\",\"label\":\"Uptime\",\"unit\":\"s\",\"summary\":true},"
    "{\"key\":\"blinking\",\"label\":\"Blinking\"}]},"
    "{\"type\":\"form\",\"title\":\"Lamp\",\"fields\":["
    "{\"key\":\"on\",\"label\":\"On\",\"widget\":\"switch\"},"
    "{\"key\":\"level\",\"label\":\"Brightness\",\"widget\":\"number\",\"min\":0,\"max\":100,\"unit\":\"%\"}]},"
    "{\"type\":\"action\",\"key\":\"blink\",\"label\":\"Blink\"}]}";

static esp_err_t send_json(httpd_req_t* req, const char* status, const char* body)
{
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

/* {"ok":false,"key":...,"error":...}, with the key escaped: it comes from the request. */
static esp_err_t send_refusal(httpd_req_t* req, const char* key, const char* error)
{
    cJSON* json = cJSON_CreateObject();
    char* text = NULL;

    if (json && cJSON_AddFalseToObject(json, "ok") && cJSON_AddStringToObject(json, "key", key) &&
        cJSON_AddStringToObject(json, "error", error))
    {
        text = cJSON_PrintUnformatted(json);
    }
    cJSON_Delete(json);
    esp_err_t err = send_json(req, "400 Bad Request", text ? text : "{\"ok\":false}");
    cJSON_free(text);
    return err;
}

/* One receive timeout ends the request: retrying would hold every other request for another one. */
static esp_err_t read_body(httpd_req_t* req, char* buf, size_t size)
{
    size_t got = 0;

    if (req->content_len >= size)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    while (got < req->content_len)
    {
        int n = httpd_req_recv(req, buf + got, req->content_len - got);
        if (n <= 0)
        {
            return ESP_FAIL;
        }
        got += (size_t)n;
    }
    buf[got] = '\0';
    return ESP_OK;
}

/* One object with no nested array or object and at most MEMBERS_MAX members, checked before
 * cJSON (which recurses on nesting) sees it. Strings are skipped. */
static bool flat_object(const char* s)
{
    int depth = 0;
    int members = 0;
    bool in_string = false;

    for (; *s; s++)
    {
        if (in_string)
        {
            if (*s == '\\' && s[1])
            {
                s++;
            }
            else if (*s == '"')
            {
                in_string = false;
            }
        }
        else if (*s == '"')
        {
            in_string = true;
        }
        else if (*s == '{' || *s == '[')
        {
            if (++depth > 1)
            {
                return false;
            }
        }
        else if (*s == '}' || *s == ']')
        {
            depth--;
        }
        else if (*s == ':' && ++members > MEMBERS_MAX)
        {
            return false;
        }
    }
    return true;
}

static esp_err_t lamp_ui(httpd_req_t* req)
{
    return send_json(req, "200 OK", UI);
}

static esp_err_t lamp_get(httpd_req_t* req)
{
    char body[96];

    snprintf(body, sizeof(body), "{\"on\":%s,\"level\":%d,\"uptime\":%" PRId64 ",\"blinking\":%s}",
             s_on ? "true" : "false", s_level, esp_timer_get_time() / 1000000, s_blinking ? "true" : "false");
    return send_json(req, "200 OK", body);
}

/* Checks every key before applying any, as the contract asks. */
static esp_err_t lamp_post(httpd_req_t* req)
{
    char body[BODY_MAX];
    esp_err_t err = read_body(req, body, sizeof(body));

    if (err == ESP_ERR_INVALID_SIZE)
    {
        send_json(req, "413 Payload Too Large", "{\"ok\":false,\"error\":\"Request too long\"}");
        /* A body within the TCP receive window is already here: after ESP_OK the server discards it and the
         * answer arrives. A larger one is not read in the server task: ESP_FAIL closes the connection, and
         * the client may then see it reset instead of the answer. */
        return req->content_len > CONFIG_LWIP_TCP_WND_DEFAULT ? ESP_FAIL : ESP_OK;
    }
    if (err != ESP_OK)
    {
        return ESP_FAIL;
    }

    cJSON* json = flat_object(body) ? cJSON_Parse(body) : NULL;
    if (!cJSON_IsObject(json))
    {
        cJSON_Delete(json);
        return send_json(req, "400 Bad Request", "{\"ok\":false,\"error\":\"not a flat JSON object\"}");
    }

    bool on = s_on;
    int level = s_level;
    const cJSON* bad = NULL;
    for (const cJSON* item = json->child; item && !bad; item = item->next)
    {
        if (strcmp(item->string, "on") == 0 && cJSON_IsBool(item))
        {
            on = cJSON_IsTrue(item);
        }
        else if (strcmp(item->string, "level") == 0 && cJSON_IsNumber(item) && item->valuedouble >= 0 &&
                 item->valuedouble <= 100)
        {
            level = (int)item->valuedouble;
        }
        else
        {
            bad = item;
        }
    }
    if (bad)
    {
        err = send_refusal(req, bad->string, "Unknown key or value out of range");
    }
    else
    {
        s_on = on;
        s_level = level;
        lamp_apply(on, level);
        err = send_json(req, "200 OK", "{\"ok\":true}");
    }
    cJSON_Delete(json);
    return err;
}

/* An action answers at once; the page polls GET /api/lamp and sees "blinking" end. */
static esp_err_t lamp_blink(httpd_req_t* req)
{
    if (s_blinking)
    {
        return send_json(req, "503 Service Unavailable", "{\"ok\":false,\"error\":\"Already blinking\"}");
    }
    s_blinking = true;
    xTaskNotifyGive(s_blink_task);
    return send_json(req, "200 OK", "{\"ok\":true}");
}

static void blink_task(void* arg)
{
    for (;;)
    {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        for (int i = 0; i < 6; i++)
        {
            lamp_apply(i % 2 == 0, 100);
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        lamp_apply(s_on, s_level);
        s_blinking = false;
    }
}

static const httpd_uri_t s_routes[] = {
    { .uri = "/api/lamp", .method = HTTP_GET, .handler = lamp_get },
    { .uri = "/api/lamp", .method = HTTP_POST, .handler = lamp_post },
    { .uri = "/api/lamp/ui", .method = HTTP_GET, .handler = lamp_ui },
    { .uri = "/api/lamp/blink", .method = HTTP_POST, .handler = lamp_blink },
};

/* Before or after web_init(). */
esp_err_t lamp_web_start(void)
{
    static const web_module_info_t info = { .id = "lamp", .title = "Lamp", .icon = "power", .api = "/api/lamp" };

    ESP_RETURN_ON_FALSE(xTaskCreate(blink_task, "blink", 2048, NULL, 5, &s_blink_task) == pdPASS, ESP_ERR_NO_MEM,
                        TAG, "task");
    ESP_RETURN_ON_ERROR(web_add_routes(s_routes, sizeof(s_routes) / sizeof(s_routes[0]), WEB_AUTH), TAG, "routes");
    return web_add_module(&info);
}
```

## Trusting the device's access point

A device set up through its own access point would otherwise ask a phone that just joined it for a password it does
not know yet. Stations on the access point have passed its Wi-Fi password, so the app may let their requests reach
`WEB_AUTH` routes without a login. The check below recognises them by the local address the request was sent to,
which works whatever subnet the access point uses and does not let in a home network that happens to use the same
subnet. A network library that offers such a check can be passed to `web_set_trusted()` instead.

The access point then needs a WPA2 password in a product: whoever joins it gets the protected pages.

```c
#include <stdbool.h>
#include <string.h>
#include <sys/socket.h>
#include "esp_netif.h"
#include "esp32_web.h"

/* Whether the request reached the device through its access point: the address it was sent to. */
static bool from_ap(httpd_req_t* req)
{
    esp_netif_t* ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t ip;
    struct sockaddr_storage local;
    socklen_t len = sizeof(local);
    uint32_t addr;

    if (ap == NULL || !esp_netif_is_netif_up(ap) || esp_netif_get_ip_info(ap, &ip) != ESP_OK ||
        getsockname(httpd_req_to_sockfd(req), (struct sockaddr*)&local, &len) != 0)
    {
        return false;
    }
    if (local.ss_family == AF_INET)
    {
        addr = ((struct sockaddr_in*)&local)->sin_addr.s_addr;
    }
#if CONFIG_LWIP_IPV6
    else if (local.ss_family == AF_INET6)
    {
        /* An IPv6 listening socket sees IPv4 clients as ::ffff:a.b.c.d. */
        static const uint8_t mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF };
        const uint8_t* a6 = ((struct sockaddr_in6*)&local)->sin6_addr.s6_addr;

        if (memcmp(a6, mapped, sizeof(mapped)) != 0)
        {
            return false;
        }
        memcpy(&addr, a6 + 12, sizeof(addr));
    }
#endif
    else
    {
        return false;
    }
    return addr == ip.ip.addr;
}

/* Any time; the server calls from_ap() for every WEB_AUTH request from then on. */
void web_trust_ap(void)
{
    web_set_trusted(from_ap);
}
```
