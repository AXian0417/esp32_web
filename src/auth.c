// SPDX-License-Identifier: MIT
/**
 * @file auth.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief Login: the password, sessions, the login page and the Host and cross-site checks.
 * @details The password is the Kconfig one until web_set_password() or the password page sets another,
 *          kept in NVS as a PBKDF2 hash. A login starts a session cookie; core.c asks auth_allowed()
 *          for every WEB_AUTH request. The login page is embedded; with the shell it is built with the
 *          skin's colours.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "psa/crypto.h"
#include "esp32_web.h"
#include "auth.h"

_Static_assert(sizeof(CONFIG_WEB_PASSWORD) == 1 ||
                   (sizeof(CONFIG_WEB_PASSWORD) >= 9 && sizeof(CONFIG_WEB_PASSWORD) <= 65),
               "CONFIG_WEB_PASSWORD must be empty or 8-64 characters");

#define NAMESPACE "web"
#define KEY_PASS "pass"
#define RECORD_VERSION 1
#define SALT_LEN 16
#define HASH_LEN 32
#define TOKEN_LEN 16
#define PASS_MAX 64
#define NEXT_MAX 128
/* Room for a Host header the checks accept: a .local name, or an IPv6 address with a port. */
#define HOST_SIZE 64
#define COOKIE_ATTRS "; Path=/; HttpOnly; SameSite=Strict"
#define COOKIE_LEN (sizeof("sid=") - 1 + TOKEN_LEN * 2 + sizeof(COOKIE_ATTRS))
#define IDLE_US ((int64_t)CONFIG_WEB_SESSION_IDLE_MIN * 60 * 1000000)
#define LOCK_US ((int64_t)CONFIG_WEB_LOGIN_LOCK_S * 1000000)
#define BODY_US ((int64_t)CONFIG_WEB_BODY_TIMEOUT_S * 1000000)

typedef struct __attribute__((packed))
{
    uint8_t version;
    uint32_t iter;
    uint8_t salt[SALT_LEN];
    uint8_t hash[HASH_LEN];
} record_t;

typedef struct
{
    uint8_t token[TOKEN_LEN];
    int64_t used_us;
    bool live;
} session_t;

#define TAG WEB_TAG "[auth]"

extern const char login_html_start[] asm("_binary_login_html_start");

/* Shared by the server task and web_set_password() callers; each access is short. */
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static record_t s_record;
static bool s_saved;
static session_t s_sessions[CONFIG_WEB_MAX_SESSIONS];
static uint8_t s_fails;
static int64_t s_locked_until_us;
static volatile web_trust_cb_t s_trusted;

static bool equal_ct(const uint8_t* a, size_t a_len, const uint8_t* b, size_t b_len)
{
    uint8_t diff = (a_len != b_len);

    for (size_t i = 0; i < a_len && i < b_len; i++)
    {
        diff |= a[i] ^ b[i];
    }
    return diff == 0;
}

static bool derive(const char* pass, const uint8_t* salt, uint32_t iter, uint8_t* out)
{
    psa_key_derivation_operation_t op = PSA_KEY_DERIVATION_OPERATION_INIT;
    bool ok = psa_key_derivation_setup(&op, PSA_ALG_PBKDF2_HMAC(PSA_ALG_SHA_256)) == PSA_SUCCESS &&
              psa_key_derivation_input_integer(&op, PSA_KEY_DERIVATION_INPUT_COST, iter) == PSA_SUCCESS &&
              psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_SALT, salt, SALT_LEN) == PSA_SUCCESS &&
              psa_key_derivation_input_bytes(&op, PSA_KEY_DERIVATION_INPUT_PASSWORD, (const uint8_t*)pass,
                                             strlen(pass)) == PSA_SUCCESS &&
              psa_key_derivation_output_bytes(&op, out, HASH_LEN) == PSA_SUCCESS;

    psa_key_derivation_abort(&op);
    return ok;
}

static bool password_valid(const char* pass)
{
    size_t len = pass ? strnlen(pass, PASS_MAX + 1) : 0;

    if (len < 8 || len > PASS_MAX)
    {
        return false;
    }
    for (size_t i = 0; i < len; i++)
    {
        if (pass[i] < 0x20 || pass[i] > 0x7E)
        {
            return false;
        }
    }
    return true;
}

static bool login_possible(void)
{
    taskENTER_CRITICAL(&s_lock);
    bool saved = s_saved;
    taskEXIT_CRITICAL(&s_lock);
    return saved || sizeof(CONFIG_WEB_PASSWORD) > 1;
}

/*
 * ESP_OK when pass is the password, ESP_ERR_INVALID_ARG when it is not, ESP_FAIL when the hash could
 * not be computed (which says nothing about pass, so it is not counted as a failed attempt).
 */
static esp_err_t check_password(const char* pass)
{
    record_t r;
    uint8_t hash[HASH_LEN];

    taskENTER_CRITICAL(&s_lock);
    bool saved = s_saved;
    r = s_record;
    taskEXIT_CRITICAL(&s_lock);

    bool computed = true;
    bool match;
    if (saved)
    {
        computed = derive(pass, r.salt, r.iter, hash);
        match = computed && equal_ct(hash, HASH_LEN, r.hash, HASH_LEN);
    }
    else
    {
        match = sizeof(CONFIG_WEB_PASSWORD) > 1 &&
                equal_ct((const uint8_t*)pass, strlen(pass), (const uint8_t*)CONFIG_WEB_PASSWORD,
                         sizeof(CONFIG_WEB_PASSWORD) - 1);
    }
    explicit_bzero(hash, sizeof(hash));
    explicit_bzero(&r, sizeof(r));
    return !computed ? ESP_FAIL : match ? ESP_OK : ESP_ERR_INVALID_ARG;
}

static void logout_all(void)
{
    taskENTER_CRITICAL(&s_lock);
    memset(s_sessions, 0, sizeof(s_sessions));
    s_fails = 0;
    s_locked_until_us = 0;
    taskEXIT_CRITICAL(&s_lock);
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9')
    {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f')
    {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F')
    {
        return c - 'A' + 10;
    }
    return -1;
}

static bool parse_token(httpd_req_t* req, uint8_t* token)
{
    char hex[TOKEN_LEN * 2 + 1];
    size_t len = sizeof(hex);

    if (httpd_req_get_cookie_val(req, "sid", hex, &len) != ESP_OK || strlen(hex) != TOKEN_LEN * 2)
    {
        return false;
    }
    for (int i = 0; i < TOKEN_LEN; i++)
    {
        int hi = hex_value(hex[2 * i]);
        int lo = hex_value(hex[2 * i + 1]);
        if (hi < 0 || lo < 0)
        {
            return false;
        }
        token[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

/* The live session holding this token, or -1. Call with s_lock held. */
static int find_session(const uint8_t* token, int64_t now)
{
    for (int i = 0; i < CONFIG_WEB_MAX_SESSIONS; i++)
    {
        session_t* s = &s_sessions[i];
        if (s->live && now - s->used_us >= IDLE_US)
        {
            s->live = false;
        }
        if (s->live && equal_ct(s->token, TOKEN_LEN, token, TOKEN_LEN))
        {
            return i;
        }
    }
    return -1;
}

static void new_session(uint8_t* token)
{
    int64_t now = esp_timer_get_time();
    int slot = 0;

    esp_fill_random(token, TOKEN_LEN);
    taskENTER_CRITICAL(&s_lock);
    for (int i = 0; i < CONFIG_WEB_MAX_SESSIONS; i++)
    {
        if (!s_sessions[i].live)
        {
            slot = i;
            break;
        }
        if (s_sessions[i].used_us < s_sessions[slot].used_us)
        {
            slot = i;
        }
    }
    memcpy(s_sessions[slot].token, token, TOKEN_LEN);
    s_sessions[slot].used_us = now;
    s_sessions[slot].live = true;
    taskEXIT_CRITICAL(&s_lock);
}

/* Starts a session and writes its Set-Cookie value, which must outlive the response. */
static void start_session(char* cookie)
{
    uint8_t token[TOKEN_LEN];
    int n = snprintf(cookie, COOKIE_LEN, "sid=");

    new_session(token);
    for (int i = 0; i < TOKEN_LEN; i++)
    {
        n += snprintf(cookie + n, COOKIE_LEN - n, "%02x", token[i]);
    }
    snprintf(cookie + n, COOKIE_LEN - n, "%s", COOKIE_ATTRS);
}

/* Seconds until password checks are allowed again, or 0. */
static int locked_s(int64_t now)
{
    taskENTER_CRITICAL(&s_lock);
    int64_t left = s_locked_until_us - now;
    taskEXIT_CRITICAL(&s_lock);
    return left > 0 ? (int)(left / 1000000 + 1) : 0;
}

static void count_failure(int64_t now)
{
    taskENTER_CRITICAL(&s_lock);
    if (++s_fails >= CONFIG_WEB_LOGIN_MAX_FAIL)
    {
        s_fails = 0;
        s_locked_until_us = now + LOCK_US;
    }
    taskEXIT_CRITICAL(&s_lock);
}

/* Decodes application/x-www-form-urlencoded text in place. */
static void form_decode(char* s)
{
    char* out = s;

    for (; *s; s++)
    {
        if (*s == '+')
        {
            *out++ = ' ';
        }
        else if (*s == '%' && hex_value(s[1]) >= 0 && hex_value(s[2]) >= 0)
        {
            *out++ = (char)(hex_value(s[1]) << 4 | hex_value(s[2]));
            s += 2;
        }
        else
        {
            *out++ = *s;
        }
    }
    *out = '\0';
}

/*
 * Only a path on this server, of printable ASCII without spaces: "//host" and "/\host" would leave
 * it, and browsers drop tabs and line breaks from a URL before reading it, so "/<TAB>/host" would too.
 */
static bool next_valid(const char* next)
{
    size_t len = strnlen(next, NEXT_MAX + 1);

    if (len > NEXT_MAX || next[0] != '/' || next[1] == '/' || next[1] == '\\')
    {
        return false;
    }
    for (size_t i = 0; i < len; i++)
    {
        if ((unsigned char)next[i] < 0x21 || (unsigned char)next[i] > 0x7E)
        {
            return false;
        }
    }
    return true;
}

/* Runs of plain characters go out as one chunk: each chunk costs three socket writes. */
static void send_escaped(httpd_req_t* req, const char* s)
{
    const char* run = s;

    for (; *s; s++)
    {
        const char* e;
        switch (*s)
        {
            case '&':
                e = "&amp;";
                break;
            case '<':
                e = "&lt;";
                break;
            case '>':
                e = "&gt;";
                break;
            case '"':
                e = "&quot;";
                break;
            case '\'':
                e = "&#39;";
                break;
            default:
                continue;
        }
        if (s > run)
        {
            httpd_resp_send_chunk(req, run, s - run);
        }
        httpd_resp_sendstr_chunk(req, e);
        run = s + 1;
    }
    if (s > run)
    {
        httpd_resp_send_chunk(req, run, s - run);
    }
}

static esp_err_t send_page(httpd_req_t* req, const char* status, const char* msg, const char* next)
{
    static const char MSG[] = "<!--msg-->";
    static const char NEXT[] = "<!--next-->";
    const char* page = login_html_start;
    /* Embedded as text: _end also counts the NUL the build appends. */
    size_t len = strlen(page);
    const char* m = strstr(page, MSG);
    const char* n = strstr(page, NEXT);

    if (!m || !n || n < m)
    {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, NULL);
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_send_chunk(req, page, m - page);
    if (msg)
    {
        httpd_resp_sendstr_chunk(req, "<p class=\"err\">");
        send_escaped(req, msg);
        httpd_resp_sendstr_chunk(req, "</p>");
    }
    m += sizeof(MSG) - 1;
    httpd_resp_send_chunk(req, m, n - m);
    send_escaped(req, next_valid(next) ? next : "/");
    n += sizeof(NEXT) - 1;
    httpd_resp_send_chunk(req, n, page + len - n);
    return httpd_resp_send_chunk(req, NULL, 0);
}

/*
 * Whether host, a Host header, has a form DNS rebinding cannot produce: an IP address or an mDNS
 * name (.local), with an optional port. A page whose own name its owner resolves to this device
 * sends that name as Host, and to the browser its scripts are then same-origin with this server.
 * Browsers take a host of digits and dots, or one in brackets, as an address and never look it up;
 * .local names are resolved only on the local link.
 */
static bool host_valid(const char* host)
{
    static const char DIGITS[] = "0123456789";
    static const char LOCAL[] = ".local";
    const size_t local_len = sizeof(LOCAL) - 1;
    const char* port;

    if (host[0] == '[')
    {
        size_t n = strspn(host + 1, "0123456789abcdefABCDEF:.");
        if (n == 0 || host[1 + n] != ']')
        {
            return false;
        }
        port = host + 2 + n;
    }
    else
    {
        size_t n = strcspn(host, ":");
        bool ip = n > 0 && strspn(host, "0123456789.") == n;
        bool mdns = n > local_len &&
                    strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-.") == n;
        /* ASCII lower case by one bit, which leaves '.' alone: no locale tables linked for this. */
        for (size_t i = 0; mdns && i < local_len; i++)
        {
            mdns = (host[n - local_len + i] | 0x20) == LOCAL[i];
        }
        if (!ip && !mdns)
        {
            return false;
        }
        port = host + n;
    }
    size_t digits = port[0] == ':' ? strspn(port + 1, DIGITS) : 0;
    return port[0] == '\0' || (digits >= 1 && digits <= 5 && port[1 + digits] == '\0');
}

/*
 * A GET goes to the same path at the address the client connected to; anything else is refused.
 * The address is formatted here (IPv6 as eight groups, uncompressed but valid): lwIP's own
 * formatters would add more code than the rest of this check.
 */
static esp_err_t send_to_address(httpd_req_t* req)
{
    struct sockaddr_storage local;
    socklen_t len = sizeof(local);
    char location[192];
    int n = 0;

    if (req->method == HTTP_GET &&
        getsockname(httpd_req_to_sockfd(req), (struct sockaddr*)&local, &len) == 0)
    {
        const uint8_t* a4 = NULL;
        if (local.ss_family == AF_INET)
        {
            a4 = (const uint8_t*)&((struct sockaddr_in*)&local)->sin_addr.s_addr;
        }
#if CONFIG_LWIP_IPV6
        else if (local.ss_family == AF_INET6)
        {
            /* An IPv6 listening socket sees IPv4 clients as ::ffff:a.b.c.d. */
            static const uint8_t mapped[12] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF };
            const uint8_t* a6 = ((struct sockaddr_in6*)&local)->sin6_addr.s6_addr;
            if (memcmp(a6, mapped, sizeof(mapped)) == 0)
            {
                a4 = a6 + sizeof(mapped);
            }
            else
            {
                for (int i = 0; i < 8; i++)
                {
                    n += snprintf(location + n, sizeof(location) - n, i ? ":%x" : "http://[%x",
                                  a6[2 * i] << 8 | a6[2 * i + 1]);
                }
                n += snprintf(location + n, sizeof(location) - n, "]");
            }
        }
#endif
        if (a4)
        {
            n = snprintf(location, sizeof(location), "http://%d.%d.%d.%d", a4[0], a4[1], a4[2], a4[3]);
        }
    }
    if (n == 0)
    {
        return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Use the device's address");
    }
    if (CONFIG_WEB_PORT != 80)
    {
        n += snprintf(location + n, sizeof(location) - n, ":%d", CONFIG_WEB_PORT);
    }
    /* A path too long for the buffer goes to the root rather than cut short. */
    if (strlcpy(location + n, req->uri, sizeof(location) - n) >= sizeof(location) - n)
    {
        strlcpy(location + n, "/", sizeof(location) - n);
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, NULL, 0);
}

/* An Origin other than http://<host>. One that cannot be read whole cannot be host's, so it counts. */
static bool cross_site(httpd_req_t* req, const char* host)
{
    static const char SCHEME[] = "http://";
    char origin[sizeof(SCHEME) - 1 + HOST_SIZE];
    esp_err_t err = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));

    if (err == ESP_ERR_NOT_FOUND)
    {
        return false;
    }
    return err != ESP_OK || strncmp(origin, SCHEME, sizeof(SCHEME) - 1) != 0 ||
           strcmp(origin + sizeof(SCHEME) - 1, host) != 0;
}

bool auth_refuse_foreign(httpd_req_t* req, esp_err_t* sent)
{
    char host[HOST_SIZE];

    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK || !host_valid(host))
    {
        *sent = send_to_address(req);
        return true;
    }
    if (req->method != HTTP_GET && cross_site(req, host))
    {
        *sent = httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "Cross-site request");
        return true;
    }
    return false;
}

static const char* no_password_msg(void)
{
    return login_possible() ? NULL : "No password is set: use a trusted connection, such as the device's own Wi-Fi.";
}

/* The next= field, decoded; "/" when it is missing or longer than size (a cut one may be another path). */
static void read_next(const char* query, char* next, size_t size)
{
    if (httpd_query_key_value(query, "next", next, size) == ESP_OK)
    {
        form_decode(next);
    }
    else
    {
        strlcpy(next, "/", size);
    }
}

static esp_err_t login_get(httpd_req_t* req)
{
    char query[sizeof("next=") + NEXT_MAX * 3];
    char next[NEXT_MAX * 3 + 1] = "/";
    esp_err_t sent;

    if (auth_refuse_foreign(req, &sent))
    {
        return auth_discard_body(req, sent);
    }
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK)
    {
        read_next(query, next, sizeof(next));
    }
    return auth_discard_body(req, send_page(req, "200 OK", no_password_msg(), next));
}

#define LOGIN_BODY_SIZE (PASS_MAX * 3 + NEXT_MAX * 3 + 32)
#define LOGIN_PASS_SIZE (PASS_MAX * 3 + 1)

/* Reads the form into body and pass, which the caller wipes, and answers it. */
static esp_err_t answer_login(httpd_req_t* req, char* body, char* pass)
{
    char next[NEXT_MAX * 3 + 1] = "/";
    int64_t now = esp_timer_get_time();

    esp_err_t err = auth_read_body(req, body, LOGIN_BODY_SIZE);
    if (err != ESP_OK)
    {
        return err == ESP_ERR_INVALID_SIZE
                   ? auth_discard_body(req, httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Request too long"))
                   : err;
    }
    httpd_query_key_value(body, "password", pass, LOGIN_PASS_SIZE);
    form_decode(pass);
    read_next(body, next, sizeof(next));

    if (!login_possible())
    {
        return send_page(req, "403 Forbidden", no_password_msg(), next);
    }
    int wait_s = locked_s(now);
    if (wait_s > 0)
    {
        char msg[64];
        snprintf(msg, sizeof(msg), "Too many attempts: try again in %d s.", wait_s);
        return send_page(req, "429 Too Many Requests", msg, next);
    }
    err = check_password(pass);
    if (err == ESP_FAIL)
    {
        ESP_LOGE(TAG, "password check failed");
        return send_page(req, "500 Internal Server Error", "The password could not be checked.", next);
    }
    if (err != ESP_OK)
    {
        count_failure(now);
        ESP_LOGW(TAG, "failed login");
        return send_page(req, "401 Unauthorized", "Wrong password.", next);
    }

    char cookie[COOKIE_LEN];
    start_session(cookie);
    taskENTER_CRITICAL(&s_lock);
    s_fails = 0;
    taskEXIT_CRITICAL(&s_lock);

    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    httpd_resp_set_hdr(req, "Location", next_valid(next) ? next : "/");
    return httpd_resp_send(req, NULL, 0);
}

static esp_err_t login_post(httpd_req_t* req)
{
    char body[LOGIN_BODY_SIZE];
    char pass[LOGIN_PASS_SIZE] = "";
    esp_err_t err;

    if (auth_refuse_foreign(req, &err))
    {
        return auth_discard_body(req, err);
    }
    err = answer_login(req, body, pass);
    explicit_bzero(body, sizeof(body));
    explicit_bzero(pass, sizeof(pass));
    return err;
}

static esp_err_t logout_post(httpd_req_t* req)
{
    uint8_t token[TOKEN_LEN];
    esp_err_t sent;

    if (auth_refuse_foreign(req, &sent))
    {
        return auth_discard_body(req, sent);
    }
    if (parse_token(req, token))
    {
        taskENTER_CRITICAL(&s_lock);
        int i = find_session(token, esp_timer_get_time());
        if (i >= 0)
        {
            s_sessions[i].live = false;
        }
        taskEXIT_CRITICAL(&s_lock);
    }
    httpd_resp_set_status(req, "303 See Other");
    httpd_resp_set_hdr(req, "Set-Cookie", "sid=; Path=/; Max-Age=0; HttpOnly; SameSite=Strict");
    httpd_resp_set_hdr(req, "Location", "/login");
    return auth_discard_body(req, httpd_resp_send(req, NULL, 0));
}

/*
 * One read of the body, or -1 once its time (CONFIG_WEB_BODY_TIMEOUT_S) is up. The server has one
 * task, so a client sending a byte just within each receive timeout would otherwise hold every other
 * request for as long as its body lasts. A receive timeout (no data for the server's
 * recv_wait_timeout) also ends the body instead of being retried. Body bytes that came with the
 * headers make the server report the first timeout as a short read, so a client that stops after
 * them is dropped after two timeouts; one that sends no body at all, after one.
 */
static int recv_by(httpd_req_t* req, char* buf, size_t len, int64_t deadline)
{
    return esp_timer_get_time() < deadline ? httpd_req_recv(req, buf, len) : -1;
}

esp_err_t auth_read_body(httpd_req_t* req, char* buf, size_t size)
{
    int64_t deadline = esp_timer_get_time() + BODY_US;
    size_t got = 0;

    if (req->content_len >= size)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    while (got < req->content_len)
    {
        int r = recv_by(req, buf + got, req->content_len - got, deadline);
        if (r <= 0)
        {
            return ESP_FAIL;
        }
        got += (size_t)r;
    }
    buf[got] = '\0';
    return ESP_OK;
}

/*
 * Left unread, the rest of the body would be read by the server after the handler, in its only task
 * and with no time limit. A rest that fits the TCP receive window is already here or on its way and is
 * read at once; a larger one, or one that does not arrive in time, makes the connection close instead
 * (ESP_FAIL), so the client may see the connection reset rather than the answer.
 */
esp_err_t auth_discard_body(httpd_req_t* req, esp_err_t sent)
{
    int64_t deadline = esp_timer_get_time() + BODY_US;
    size_t left = CONFIG_LWIP_TCP_WND_DEFAULT + 1;
    char buf[128];
    int r = 0;

    if (sent != ESP_OK)
    {
        return sent;
    }
    while (left > 0 && (r = recv_by(req, buf, left < sizeof(buf) ? left : sizeof(buf), deadline)) > 0)
    {
        left -= (size_t)r;
    }
    return r == 0 ? sent : ESP_FAIL;
}

const httpd_uri_t auth_routes[AUTH_ROUTE_N] = {
    { .uri = "/login", .method = HTTP_GET, .handler = login_get },
    { .uri = "/login", .method = HTTP_POST, .handler = login_post },
    { .uri = "/logout", .method = HTTP_POST, .handler = logout_post },
};

esp_err_t auth_init(void)
{
    nvs_handle_t h;
    record_t r;
    size_t len = sizeof(r);
    bool saved = false;

    if (psa_crypto_init() != PSA_SUCCESS)
    {
        return ESP_FAIL;
    }
    if (nvs_open(NAMESPACE, NVS_READONLY, &h) == ESP_OK)
    {
        saved = nvs_get_blob(h, KEY_PASS, &r, &len) == ESP_OK && len == sizeof(r) && r.version == RECORD_VERSION;
        nvs_close(h);
    }
    taskENTER_CRITICAL(&s_lock);
    s_saved = saved;
    if (saved)
    {
        s_record = r;
    }
    taskEXIT_CRITICAL(&s_lock);
    explicit_bzero(&r, sizeof(r));
    if (!login_possible())
    {
        ESP_LOGW(TAG, "no login password: WEB_AUTH routes serve trusted requests only");
    }
    return ESP_OK;
}

bool auth_allowed(httpd_req_t* req)
{
    web_trust_cb_t trusted = s_trusted;
    uint8_t token[TOKEN_LEN];

    if (trusted && trusted(req))
    {
        return true;
    }
    if (!parse_token(req, token))
    {
        return false;
    }
    int64_t now = esp_timer_get_time();
    taskENTER_CRITICAL(&s_lock);
    int i = find_session(token, now);
    if (i >= 0)
    {
        s_sessions[i].used_us = now;
    }
    taskEXIT_CRITICAL(&s_lock);
    return i >= 0;
}

esp_err_t auth_deny(httpd_req_t* req)
{
    char accept[64] = "";
    char location[sizeof("/login?next=") + NEXT_MAX * 3];
    static const char SAFE[] = "-._~/";

    /* Only the start is needed, so a truncated Accept header still counts. */
    httpd_req_get_hdr_value_str(req, "Accept", accept, sizeof(accept));
    if (req->method != HTTP_GET || !strstr(accept, "text/html"))
    {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Login required");
    }
    int n = snprintf(location, sizeof(location), "/login");
    /* A path longer than the login page takes back leads to the root rather than cut short. */
    if (strlen(req->uri) <= NEXT_MAX)
    {
        n += snprintf(location + n, sizeof(location) - n, "?next=");
        for (const char* p = req->uri; *p; p++)
        {
            unsigned char c = (unsigned char)*p;
            bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || strchr(SAFE, c);
            n += keep ? snprintf(location + n, sizeof(location) - n, "%c", c)
                      : snprintf(location + n, sizeof(location) - n, "%%%02X", c);
        }
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", location);
    return httpd_resp_send(req, NULL, 0);
}

bool auth_has_password(void)
{
    return login_possible();
}

/* Error texts are fixed strings, so they need no JSON escaping. */
static esp_err_t send_json(httpd_req_t* req, const char* status, const char* key, const char* error)
{
    char body[128];

    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    if (!error)
    {
        return httpd_resp_sendstr(req, "{\"ok\":true}");
    }
    snprintf(body, sizeof(body), "{\"ok\":false%s%s%s,\"error\":\"%s\"}", key ? ",\"key\":\"" : "", key ? key : "",
             key ? "\"" : "", error);
    return httpd_resp_sendstr(req, body);
}

esp_err_t auth_change_password(httpd_req_t* req, const char* current, const char* pass)
{
    int64_t now = esp_timer_get_time();
    uint8_t token[TOKEN_LEN];
    char cookie[COOKIE_LEN];
    bool had_session = false;

    /* Same counter and lock as the login page: otherwise this would be an unlimited guess. */
    if (login_possible())
    {
        int wait_s = locked_s(now);
        if (wait_s > 0)
        {
            char msg[64];
            snprintf(msg, sizeof(msg), "Too many attempts: try again in %d s.", wait_s);
            return send_json(req, "429 Too Many Requests", "current", msg);
        }
        esp_err_t err = current ? check_password(current) : ESP_ERR_INVALID_ARG;
        if (err == ESP_FAIL)
        {
            ESP_LOGE(TAG, "password check failed");
            return send_json(req, "500 Internal Server Error", NULL, "The password could not be checked.");
        }
        if (err != ESP_OK)
        {
            count_failure(now);
            ESP_LOGW(TAG, "wrong current password");
            return send_json(req, "403 Forbidden", "current", "Wrong password.");
        }
    }
    if (!password_valid(pass))
    {
        return send_json(req, "400 Bad Request", "new", "Use 8 to 64 printable ASCII characters.");
    }
    if (parse_token(req, token))
    {
        taskENTER_CRITICAL(&s_lock);
        had_session = find_session(token, now) >= 0;
        taskEXIT_CRITICAL(&s_lock);
    }
    if (web_set_password(pass) != ESP_OK)
    {
        return send_json(req, "500 Internal Server Error", NULL, "The password could not be saved.");
    }
    /* Everyone else was logged out with the old password; the browser that changed it stays in. */
    if (had_session)
    {
        start_session(cookie);
        httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    }
    return send_json(req, "200 OK", NULL, NULL);
}

/**
 * @brief Let some requests reach WEB_AUTH routes without logging in.
 *
 * Usually the check of a network module that recognises its own access point, whose stations have
 * passed that network's password. Requests whose Host is not an IP address or a .local name, and
 * cross-site requests, are refused before this is asked (see auth_refuse_foreign()): trust by
 * network location alone would let a page of another site in through DNS rebinding.
 *
 * @param fn  Called from the server task for every WEB_AUTH request; NULL trusts none.
 */
void web_set_trusted(web_trust_cb_t fn)
{
    s_trusted = fn;
}

/* Hashes pass into r and saves it, or erases the saved password (NULL); r is the caller's to wipe. */
static esp_err_t save_password(const char* pass, record_t* r)
{
    nvs_handle_t h;

    if (pass)
    {
        esp_fill_random(r->salt, SALT_LEN);
        if (psa_crypto_init() != PSA_SUCCESS || !derive(pass, r->salt, r->iter, r->hash))
        {
            return ESP_FAIL;
        }
    }
    esp_err_t err = nvs_open(NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK)
    {
        return err;
    }
    err = pass ? nvs_set_blob(h, KEY_PASS, r, sizeof(*r)) : nvs_erase_key(h, KEY_PASS);
    if (err == ESP_ERR_NVS_NOT_FOUND)
    {
        err = ESP_OK;
    }
    if (err == ESP_OK)
    {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK)
    {
        return err;
    }
    taskENTER_CRITICAL(&s_lock);
    s_saved = pass != NULL;
    s_record = *r;
    taskEXIT_CRITICAL(&s_lock);
    return ESP_OK;
}

/**
 * @brief Change the login password, save it and log every browser out.
 *
 * Only a salted PBKDF2-SHA256 hash (CONFIG_WEB_PASSWORD_ITER iterations) is stored. Takes a moment
 * (the hash is computed here); NVS must be initialised.
 *
 * @param pass  8-64 printable ASCII characters; NULL erases the saved one, returning to
 *              CONFIG_WEB_PASSWORD.
 * @return ESP_ERR_INVALID_ARG when pass breaks the rule above; nothing is changed. NVS errors.
 */
esp_err_t web_set_password(const char* pass)
{
    record_t r = { .version = RECORD_VERSION, .iter = CONFIG_WEB_PASSWORD_ITER };

    if (pass && !password_valid(pass))
    {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = save_password(pass, &r);
    explicit_bzero(&r, sizeof(r));
    if (err != ESP_OK)
    {
        return err;
    }
    logout_all();
    ESP_LOGI(TAG, "login password %s", pass ? "changed" : "reset to the default");
    return ESP_OK;
}
