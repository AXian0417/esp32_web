// SPDX-License-Identifier: MIT
/**
 * @file shell.c
 * @author A Xian (axian0417@gmail.com)
 *
 * @brief Serves the shell's files: the page, the script and the stylesheets, gzipped at build time.
 * @details The CMakeLists gzips and embeds the files (tools/pack_shell.py); each is sent with an ETag
 *          from its CRC-32, so an unchanged file answers 304. Also lists the shell's routes, including
 *          those of modules.c and password.c.
 *
 * @copyright Copyright (c) 2026 A Xian
 *
 */
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "esp_rom_crc.h"
#include "esp32_web.h"
#include "shell.h"

/* Gzipped by the component's CMakeLists at build time. */
extern const uint8_t index_start[] asm("_binary_shell_index_html_gz_start");
extern const uint8_t index_end[] asm("_binary_shell_index_html_gz_end");
extern const uint8_t app_start[] asm("_binary_shell_app_js_gz_start");
extern const uint8_t app_end[] asm("_binary_shell_app_js_gz_end");
extern const uint8_t base_start[] asm("_binary_shell_base_css_gz_start");
extern const uint8_t base_end[] asm("_binary_shell_base_css_gz_end");
extern const uint8_t theme_start[] asm("_binary_shell_theme_css_gz_start");
extern const uint8_t theme_end[] asm("_binary_shell_theme_css_gz_end");

typedef struct
{
    const uint8_t* start;
    const uint8_t* end;
    const char* type;
    char etag[11];  /* "%08x" of the content's CRC-32, quoted; empty until the first request */
} file_t;

static file_t s_index = { .start = index_start, .end = index_end, .type = "text/html" };
static file_t s_app = { .start = app_start, .end = app_end, .type = "text/javascript" };
static file_t s_base = { .start = base_start, .end = base_end, .type = "text/css" };
static file_t s_theme = { .start = theme_start, .end = theme_end, .type = "text/css" };

/*
 * The files change with the firmware: the browser revalidates (no-cache) and the ETag lets an
 * unchanged file answer 304 without its body. The gzip output is reproducible (mtime 0), so a
 * firmware update that leaves a file alone keeps its ETag. Only the server task runs this.
 */
static esp_err_t file_get(httpd_req_t* req)
{
    file_t* f = req->user_ctx;
    char seen[64];

    if (!f->etag[0])
    {
        snprintf(f->etag, sizeof(f->etag), "\"%08" PRIx32 "\"", esp_rom_crc32_le(0, f->start, f->end - f->start));
    }
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "ETag", f->etag);
    /* A list of tags, or a weak one ("W/..."), still contains ours. */
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", seen, sizeof(seen)) == ESP_OK && strstr(seen, f->etag))
    {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, NULL, 0);
    }
    httpd_resp_set_type(req, f->type);
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char*)f->start, f->end - f->start);
}

const httpd_uri_t shell_routes[SHELL_ROUTE_N] = {
    { .uri = "/", .method = HTTP_GET, .handler = file_get, .user_ctx = (void*)&s_index },
    { .uri = "/app.js", .method = HTTP_GET, .handler = file_get, .user_ctx = (void*)&s_app },
    { .uri = "/base.css", .method = HTTP_GET, .handler = file_get, .user_ctx = (void*)&s_base },
    { .uri = "/theme.css", .method = HTTP_GET, .handler = file_get, .user_ctx = (void*)&s_theme },
    { .uri = "/api/modules", .method = HTTP_GET, .handler = modules_get },
    { .uri = "/api/web/password", .method = HTTP_POST, .handler = password_post },
};
