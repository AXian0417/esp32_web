// SPDX-License-Identifier: MIT
/**
 * @file password.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief The shell's password change: POST /api/web/password.
 * @details Checks the request's shape (one flat object with few members) before parsing it, then hands
 *          the change to auth.c.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include <string.h>
#include "esp32_web.h"
#include "auth.h"
#include "shell.h"
#include "cJSON.h"

/* cJSON parses nesting by recursion, about 64 bytes of stack per level: the default limit of 1000
 * lets a small body overflow any task stack. The request is shape-checked first (json_shape_ok());
 * this keeps every other parse in the firmware bounded too. */
#if CONFIG_CJSON_NESTING_LIMIT > 16
#error "Set CONFIG_CJSON_NESTING_LIMIT=16 (or less) in sdkconfig.defaults: deeper nesting can overflow the stack."
#endif

/* Two 64-character passwords, each character escaped at most to two. */
#define BODY_MAX 320
/* Members of the request object at most; it has two. */
#define REQUEST_ITEMS_MAX 8

/*
 * Whether text is a JSON object with no nested array or object and at most REQUEST_ITEMS_MAX
 * members, the only shape the request takes. Checked before parsing, whatever the characters: only
 * '[' and '{' nest in JSON, and strings are skipped. Anything else is left to the parser.
 */
static bool json_shape_ok(const char* s)
{
    int depth = 0;
    int items = 0;
    bool in_string = false;

    s += strspn(s, " \t\r\n");
    if (*s != '{')
    {
        return false;
    }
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
        else if (*s == ',' && ++items >= REQUEST_ITEMS_MAX)
        {
            return false;
        }
    }
    return true;
}

static void wipe(cJSON* item)
{
    if (cJSON_IsString(item))
    {
        explicit_bzero(item->valuestring, strlen(item->valuestring));
    }
}

/* POST /api/web/password {"current": "...", "new": "..."}; "current" may be left out when no password exists. */
esp_err_t password_post(httpd_req_t* req)
{
    char body[BODY_MAX + 1];
    esp_err_t err = auth_read_body(req, body, sizeof(body));

    if (err != ESP_OK)
    {
        explicit_bzero(body, sizeof(body));
        return err == ESP_ERR_INVALID_SIZE ? httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Request too long") : err;
    }

    cJSON* json = json_shape_ok(body) ? cJSON_Parse(body) : NULL;
    explicit_bzero(body, sizeof(body));
    cJSON* current = cJSON_GetObjectItemCaseSensitive(json, "current");
    cJSON* pass = cJSON_GetObjectItemCaseSensitive(json, "new");
    if (!cJSON_IsString(pass) || (current && !cJSON_IsString(current)))
    {
        err = httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Expected {\"current\", \"new\"}");
    }
    else
    {
        err = auth_change_password(req, current ? current->valuestring : NULL, pass->valuestring);
    }
    wipe(current);
    wipe(pass);
    cJSON_Delete(json);
    return err;
}
