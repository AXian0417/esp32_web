// SPDX-License-Identifier: MIT
#ifndef _shell_h_
#define _shell_h_

#include "esp_err.h"
#include "esp_http_server.h"

/* Between core.c, shell.c and modules.c only (CONFIG_WEB_SHELL). */

#define SHELL_ROUTE_N 6

extern const httpd_uri_t shell_routes[SHELL_ROUTE_N];

esp_err_t modules_get(httpd_req_t* req);
esp_err_t password_post(httpd_req_t* req);

#endif
