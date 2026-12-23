// SPDX-License-Identifier: MIT
#ifndef _auth_h_
#define _auth_h_

#include <stdbool.h>
#include "esp_err.h"
#include "esp_http_server.h"

/* Between the component's own files only. */

/* Module part of the log tags: each file defines TAG as WEB_TAG "[<feature>]", the core as WEB_TAG. */
#define WEB_TAG "[web]"

#define AUTH_ROUTE_N 3

extern const httpd_uri_t auth_routes[AUTH_ROUTE_N];

esp_err_t auth_init(void);
/*
 * Answers a request that must not go on, and then returns true with the answer's result in sent:
 * a Host that is not an IP address or a .local name (DNS rebinding; a GET is redirected to the
 * address it reached), or a request other than GET whose Origin is not this Host. Checked before
 * trust and sessions, so it holds for trusted requests too.
 */
bool auth_refuse_foreign(httpd_req_t* req, esp_err_t* sent);
/* Trusted by the app's check, or carrying a live session (which this keeps alive). */
bool auth_allowed(httpd_req_t* req);
/* Browsers asking for a page are sent to the login page; anything else gets 401. */
esp_err_t auth_deny(httpd_req_t* req);
/* Someone can log in: a saved password or CONFIG_WEB_PASSWORD. */
bool auth_has_password(void);
/*
 * Answers a password change with JSON: current is checked whenever a password exists (counted with
 * failed logins); then every browser but the caller's is logged out.
 */
esp_err_t auth_change_password(httpd_req_t* req, const char* current, const char* pass);
/* The whole body into buf, NUL-terminated; ESP_ERR_INVALID_SIZE when it does not fit (nothing is
 * read), ESP_FAIL when the connection fails or the body does not arrive in time (see the definition). */
esp_err_t auth_read_body(httpd_req_t* req, char* buf, size_t size);
/* After an answer that did not need the rest of the body: sent, or ESP_FAIL (close the connection)
 * when the rest is too large or too slow to read (see the definition). */
esp_err_t auth_discard_body(httpd_req_t* req, esp_err_t sent);

#endif
