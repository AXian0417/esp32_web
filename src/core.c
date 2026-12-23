// SPDX-License-Identifier: MIT
/**
 * @file core.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief Core of esp32_web: the one HTTP server of the firmware, route registration and the login gate.
 * @details Modules hand their routes over as IDF httpd_uri_t entries with web_add_routes(), before or after
 *          web_init(). Routes added before are counted to size the server's handler table;
 *          CONFIG_WEB_EXTRA_HANDLERS leaves room for later ones. WEB_AUTH routes are registered behind
 *          gate(), which refuses requests by a foreign Host or Origin and checks the session or the
 *          app's trust callback before the module's handler runs.
 *
 *          auth.c keeps the password and the sessions and serves the login page. With CONFIG_WEB_SHELL,
 *          shell.c serves the web UI, modules.c the list of modules it renders, and password.c the
 *          password change.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp32_web.h"
#include "auth.h"
#if CONFIG_WEB_SHELL
#include "shell.h"
#endif

/* httpd needs three more sockets than connections (listen and control); it checks this only at run time. */
_Static_assert(CONFIG_WEB_MAX_SOCKETS <= CONFIG_LWIP_MAX_SOCKETS - 3,
               "CONFIG_WEB_MAX_SOCKETS must be at most CONFIG_LWIP_MAX_SOCKETS - 3");

typedef struct group
{
    struct group* next;
    const httpd_uri_t* routes;
    size_t n;
    web_access_t access;
} group_t;

/* A WEB_AUTH route is registered with gate() and this as user_ctx, so its own user_ctx stays its own. */
typedef struct
{
    esp_err_t (*handler)(httpd_req_t* req);
    void* user_ctx;
} gate_t;

#define TAG WEB_TAG

/* Added before web_init(), in order; kept until it succeeds, so a failed one can be called again. */
static group_t* s_groups;
static group_t** s_groups_end = &s_groups;
/* Sized by web_init(): the WEB_AUTH routes added before it plus CONFIG_WEB_EXTRA_HANDLERS. */
static gate_t* s_gates;
static size_t s_gate_n;
static size_t s_gate_max;
static httpd_handle_t s_server;
/* Set while web_init() runs, so a second call cannot free what the first one is using. */
static bool s_starting;
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

/* Refused or answered, what is left of the body is dropped here within its time limit (see
 * auth_discard_body()), also when the module's handler did not read it. */
static esp_err_t gate(httpd_req_t* req)
{
    const gate_t* g = req->user_ctx;
    esp_err_t sent;

    if (!auth_refuse_foreign(req, &sent))
    {
        if (auth_allowed(req))
        {
            req->user_ctx = g->user_ctx;
            sent = g->handler(req);
        }
        else
        {
            sent = auth_deny(req);
        }
    }
    return auth_discard_body(req, sent);
}

static esp_err_t register_route(httpd_handle_t server, const httpd_uri_t* route, web_access_t access)
{
    httpd_uri_t copy = *route;

    if (access == WEB_AUTH)
    {
        taskENTER_CRITICAL(&s_lock);
        gate_t* g = (s_gate_n < s_gate_max) ? &s_gates[s_gate_n++] : NULL;
        taskEXIT_CRITICAL(&s_lock);
        if (!g)
        {
            return ESP_ERR_HTTPD_HANDLERS_FULL;
        }
        *g = (gate_t){ .handler = route->handler, .user_ctx = route->user_ctx };
        copy.handler = gate;
        copy.user_ctx = g;
    }
    esp_err_t err = httpd_register_uri_handler(server, &copy);
    if (err != ESP_OK && copy.handler == gate)
    {
        /* Only the last slot can go back; one taken since by a racing web_add_routes() stays used. */
        taskENTER_CRITICAL(&s_lock);
        if (copy.user_ctx == &s_gates[s_gate_n - 1])
        {
            s_gate_n--;
        }
        taskEXIT_CRITICAL(&s_lock);
    }
    return err;
}

static esp_err_t register_group(httpd_handle_t server, const httpd_uri_t* routes, size_t n, web_access_t access)
{
    for (size_t i = 0; i < n; i++)
    {
        esp_err_t err = register_route(server, &routes[i], access);
        if (err != ESP_OK)
        {
            /* The routes added before web_init() always fit: only later ones can find it full. */
            ESP_LOGE(TAG, "%s: %s%s", routes[i].uri, esp_err_to_name(err),
                     err == ESP_ERR_HTTPD_HANDLERS_FULL
                         ? " (routes added after web_init(): raise CONFIG_WEB_EXTRA_HANDLERS)" : "");
            return err;
        }
    }
    return ESP_OK;
}

/* After a failed web_init(), which sizes the table again when called again. */
static void drop_gates(void)
{
    free(s_gates);
    s_gates = NULL;
    s_gate_max = 0;
}

/* Once web_init() has registered them: web_add_routes() no longer appends once the server runs. */
static void free_groups(void)
{
    group_t* g = s_groups;

    s_groups = NULL;
    s_groups_end = &s_groups;
    while (g)
    {
        group_t* next = g->next;
        free(g);
        g = next;
    }
}

static esp_err_t start(void)
{
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    httpd_handle_t server = NULL;
    esp_err_t err;

    err = auth_init();
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "auth: %s", esp_err_to_name(err));
        return err;
    }

    size_t routes = AUTH_ROUTE_N + CONFIG_WEB_EXTRA_HANDLERS;
    size_t gates = CONFIG_WEB_EXTRA_HANDLERS;
#if CONFIG_WEB_SHELL
    routes += SHELL_ROUTE_N;
    gates += SHELL_ROUTE_N;
#endif
    taskENTER_CRITICAL(&s_lock);
    for (const group_t* g = s_groups; g; g = g->next)
    {
        routes += g->n;
        gates += g->access == WEB_AUTH ? g->n : 0;
    }
    taskEXIT_CRITICAL(&s_lock);
    s_gates = gates ? calloc(gates, sizeof(gate_t)) : NULL;
    if (gates && !s_gates)
    {
        ESP_LOGE(TAG, "routes: %s", esp_err_to_name(ESP_ERR_NO_MEM));
        return ESP_ERR_NO_MEM;
    }
    s_gate_max = gates;
    s_gate_n = 0;

    cfg.server_port = CONFIG_WEB_PORT;
    cfg.max_uri_handlers = routes;
    cfg.stack_size = CONFIG_WEB_STACK;
    cfg.max_open_sockets = CONFIG_WEB_MAX_SOCKETS;
    /* Clients that leave idle sockets open would otherwise use up the limit: drop the oldest. */
    cfg.lru_purge_enable = true;

    err = httpd_start(&server, &cfg);
    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "httpd_start: %s", esp_err_to_name(err));
        drop_gates();
        return err;
    }

    /* From here web_add_routes() registers directly and the list no longer grows. A group stored
     * after the count above, by a web_add_routes() racing this one, uses the room for later routes. */
    taskENTER_CRITICAL(&s_lock);
    s_server = server;
    taskEXIT_CRITICAL(&s_lock);

    err = register_group(server, auth_routes, AUTH_ROUTE_N, WEB_PUBLIC);
#if CONFIG_WEB_SHELL
    if (err == ESP_OK)
    {
        err = register_group(server, shell_routes, SHELL_ROUTE_N, WEB_AUTH);
    }
#endif
    for (const group_t* g = s_groups; g && err == ESP_OK; g = g->next)
    {
        err = register_group(server, g->routes, g->n, g->access);
    }
    if (err != ESP_OK)
    {
        taskENTER_CRITICAL(&s_lock);
        s_server = NULL;
        taskEXIT_CRITICAL(&s_lock);
        httpd_stop(server);
        drop_gates();
        return err;
    }
    free_groups();
    ESP_LOGI(TAG, "listening on port %d", CONFIG_WEB_PORT);
    return ESP_OK;
}

/**
 * @brief Start the one HTTP server of the firmware and register the routes added so far, the
 *        login pages and, with CONFIG_WEB_SHELL, the shell (behind login like WEB_AUTH).
 *
 * The server gets room for exactly the routes added so far, plus CONFIG_WEB_EXTRA_HANDLERS for
 * routes added after it starts.
 *
 * @return ESP_ERR_INVALID_STATE if already started or starting in another task; ESP_ERR_NO_MEM;
 *         the httpd error otherwise, including ESP_ERR_HTTPD_HANDLER_EXISTS when two modules claim
 *         the same URI and method. On failure the server is stopped.
 */
esp_err_t web_init(void)
{
    taskENTER_CRITICAL(&s_lock);
    bool busy = s_server || s_starting;
    if (!busy)
    {
        s_starting = true;
    }
    taskEXIT_CRITICAL(&s_lock);
    if (busy)
    {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = start();
    taskENTER_CRITICAL(&s_lock);
    s_starting = false;
    taskEXIT_CRITICAL(&s_lock);
    return err;
}

/**
 * @brief Hand routes to the server. Before web_init() they are kept and registered when it starts.
 *
 * The array is kept by pointer, not copied: it must stay valid (usually static const).
 *
 * @param access  WEB_AUTH: served only to logged-in browsers and to requests web_set_trusted()
 *                accepts. Either way a Host that is not an IP address or a .local name is refused
 *                (a GET is redirected to the device's address), and so is a request other than
 *                GET from another site. Browsers asking for a page are sent to /login, other
 *                clients get 401.
 * @return ESP_ERR_INVALID_ARG for an unknown access; ESP_ERR_NO_MEM before web_init() when out
 *         of memory; httpd errors once started, ESP_ERR_HTTPD_HANDLERS_FULL beyond
 *         CONFIG_WEB_EXTRA_HANDLERS.
 */
esp_err_t web_add_routes(const httpd_uri_t* routes, size_t n, web_access_t access)
{
    httpd_handle_t server;

    if (!routes || n == 0)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (access != WEB_PUBLIC && access != WEB_AUTH)
    {
        return ESP_ERR_INVALID_ARG;
    }

    taskENTER_CRITICAL(&s_lock);
    server = s_server;
    taskEXIT_CRITICAL(&s_lock);
    if (!server)
    {
        group_t* g = malloc(sizeof(*g));
        if (!g)
        {
            return ESP_ERR_NO_MEM;
        }
        *g = (group_t){ .routes = routes, .n = n, .access = access };
        taskENTER_CRITICAL(&s_lock);
        server = s_server;
        if (!server)
        {
            *s_groups_end = g;
            s_groups_end = &g->next;
        }
        taskEXIT_CRITICAL(&s_lock);
        if (!server)
        {
            return ESP_OK;
        }
        free(g);   /* web_init() started in between */
    }
    return register_group(server, routes, n, access);
}

/**
 * @brief The server handle, for advanced use; NULL before web_init().
 */
httpd_handle_t web_get_server(void)
{
    return s_server;
}
