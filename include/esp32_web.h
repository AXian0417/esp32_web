// SPDX-License-Identifier: MIT
#ifndef _esp32_web_h_
#define _esp32_web_h_

#include <stdbool.h>
#include <stddef.h>
#include "sdkconfig.h"
#include "esp_err.h"
#include "esp_http_server.h"

/* Who may reach a group of routes handed to web_add_routes(). */
typedef enum
{
    WEB_PUBLIC, /* anyone; the routes' handlers run unchecked */
    WEB_AUTH /* logged-in browsers and requests the web_set_trusted() check accepts */
} web_access_t;

/* Whether a request may reach WEB_AUTH routes without a login; called from the server task. */
typedef bool (*web_trust_cb_t)(httpd_req_t* req);

esp_err_t web_init(void);
esp_err_t web_add_routes(const httpd_uri_t* routes, size_t n, web_access_t access);
httpd_handle_t web_get_server(void);
void web_set_trusted(web_trust_cb_t fn);
esp_err_t web_set_password(const char* pass);

#if CONFIG_WEB_SHELL
/* A module shown in the shell; the strings are kept by pointer and must stay valid. */
typedef struct
{
    const char* id; /* lowercase letters, digits, '-' and '_'; the page address #/<id>; "password" is taken */
    const char* title; /* shown in the navigation and the overview */
    const char* icon; /* wifi, upload, settings, info, power, chart or x; NULL or another: the title's first letter */
    const char* api; /* the module's JSON API, starting with '/'; the shell reads <api>/ui and <api> */
    const char* home; /* the module's own page, linked when its description cannot be rendered; may be NULL */
} web_module_info_t;

esp_err_t web_add_module(const web_module_info_t* m);
#endif

#endif
