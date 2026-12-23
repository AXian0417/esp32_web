// SPDX-License-Identifier: MIT
/**
 * @file modules.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief The shell's module list (CONFIG_WEB_SHELL): web_add_module() and GET /api/modules.
 * @details Modules added here appear in the shell's navigation. The list only grows, so a request
 *          reading it while a module is added sees that module whole or not at all.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp32_web.h"
#include "auth.h"
#include "shell.h"
#include "cJSON.h"

typedef struct module
{
    web_module_info_t info;
    struct module* next;
} module_t;

#define TAG WEB_TAG

/* Append-only: a reader walking the list while a module is added sees it or not, never half. */
static module_t* s_head;
static module_t** s_tail = &s_head;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

/* "password" is the shell's own page (#/password). */
static bool id_valid(const char* id)
{
    if (!id || !id[0] || strcmp(id, "password") == 0)
    {
        return false;
    }
    for (const char* c = id; *c; c++)
    {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '-' || *c == '_'))
        {
            return false;
        }
    }
    return true;
}

static const module_t* find(const char* id, size_t len)
{
    for (const module_t* m = s_head; m; m = m->next)
    {
        if (strlen(m->info.id) == len && memcmp(m->info.id, id, len) == 0)
        {
            return m;
        }
    }
    return NULL;
}

/**
 * @brief Show a module in the shell (CONFIG_WEB_SHELL). Callable before or after web_init().
 *
 * The structure is copied; the strings it points to are not and must stay valid (usually
 * literals). The module serves its own routes, added with web_add_routes(); the shell reads
 * `<api>/ui` and `<api>` from them.
 *
 * @param m  id: lowercase letters, digits, '-' and '_', used in the page address (#/<id>);
 *           "password" is taken by the shell.
 *           title: shown in the navigation. api: path of the module's JSON API, starting with '/'.
 *           icon: name of a shell icon (unknown names get a generic one); may be NULL.
 *           home: the module's own page, linked when the shell cannot render its UI; may be NULL.
 * @return ESP_ERR_INVALID_ARG for a missing or malformed field; ESP_ERR_INVALID_STATE when the id
 *         was already added; ESP_ERR_NO_MEM.
 *
 * @note Modules cannot be removed, nor can routes added with web_add_routes(): both are assembled at
 *       start-up and last for the program's lifetime. A module stopped at run time keeps answering
 *       its own routes, e.g. with 503, which the shell shows as an error.
 */
esp_err_t web_add_module(const web_module_info_t* m)
{
    if (!m || !id_valid(m->id) || !m->title || !m->title[0] || !m->api || m->api[0] != '/')
    {
        return ESP_ERR_INVALID_ARG;
    }
    module_t* node = calloc(1, sizeof(*node));
    if (!node)
    {
        return ESP_ERR_NO_MEM;
    }
    node->info = *m;

    taskENTER_CRITICAL(&s_lock);
    bool exists = find(m->id, strlen(m->id)) != NULL;
    if (!exists)
    {
        *s_tail = node;
        s_tail = &node->next;
    }
    taskEXIT_CRITICAL(&s_lock);

    if (exists)
    {
        free(node);
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

/* Index of the first entry equal to id in CONFIG_WEB_APP_ORDER, or -1. */
static int order_of(const char* id)
{
    const char* p = CONFIG_WEB_APP_ORDER;
    size_t len = strlen(id);

    for (int i = 0; *p; i++)
    {
        p += strspn(p, " ,");
        size_t n = strcspn(p, " ,");
        if (n == len && memcmp(p, id, n) == 0)
        {
            return i;
        }
        p += n;
    }
    return -1;
}

/* A name in WEB_APP_ORDER or WEB_APP_HOME that no module uses is a typo or a missing web_add_module(). */
static void warn_unknown_ids(void)
{
    static bool warned;
    const char* p = CONFIG_WEB_APP_ORDER;

    if (warned)
    {
        return;
    }
    warned = true;
    while (*p)
    {
        p += strspn(p, " ,");
        size_t n = strcspn(p, " ,");
        if (n && !find(p, n))
        {
            ESP_LOGW(TAG, "CONFIG_WEB_APP_ORDER: no module \"%.*s\"", (int)n, p);
        }
        p += n;
    }
    if (CONFIG_WEB_APP_HOME[0] && !find(CONFIG_WEB_APP_HOME, strlen(CONFIG_WEB_APP_HOME)))
    {
        ESP_LOGW(TAG, "CONFIG_WEB_APP_HOME: no module \"%s\"", CONFIG_WEB_APP_HOME);
    }
}

static void add_module(cJSON* arr, const web_module_info_t* m)
{
    cJSON* o = cJSON_CreateObject();

    cJSON_AddStringToObject(o, "id", m->id);
    cJSON_AddStringToObject(o, "title", m->title);
    cJSON_AddStringToObject(o, "icon", m->icon ? m->icon : "");
    cJSON_AddStringToObject(o, "api", m->api);
    cJSON_AddStringToObject(o, "home", m->home ? m->home : "");
    cJSON_AddItemToArray(arr, o);
}

esp_err_t modules_get(httpd_req_t* req)
{
    cJSON* json = cJSON_CreateObject();
    cJSON* arr;
    int max = -1;

    warn_unknown_ids();
    cJSON_AddStringToObject(json, "title", CONFIG_WEB_APP_TITLE);
    arr = cJSON_AddArrayToObject(json, "modules");
    for (const module_t* m = s_head; m; m = m->next)
    {
        int o = order_of(m->info.id);
        max = o > max ? o : max;
    }
    /* Listed ones in WEB_APP_ORDER's order, then the rest as added. */
    for (int i = 0; i <= max; i++)
    {
        for (const module_t* m = s_head; m; m = m->next)
        {
            if (order_of(m->info.id) == i)
            {
                add_module(arr, &m->info);
            }
        }
    }
    for (const module_t* m = s_head; m; m = m->next)
    {
        if (order_of(m->info.id) < 0)
        {
            add_module(arr, &m->info);
        }
    }
    /* "" lets the shell choose: the overview with several modules, else the only one. */
    cJSON_AddStringToObject(json, "home",
                            find(CONFIG_WEB_APP_HOME, strlen(CONFIG_WEB_APP_HOME)) ? CONFIG_WEB_APP_HOME : "");
    /* Whether a password change has to give the current one. */
    cJSON_AddBoolToObject(json, "password", auth_has_password());

    char* text = cJSON_PrintUnformatted(json);
    cJSON_Delete(json);
    if (!text)
    {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, NULL);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_sendstr(req, text);
    cJSON_free(text);
    return err;
}
