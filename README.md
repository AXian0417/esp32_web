# esp32_web

`esp32_web` runs the one HTTP server of an ESP32-family firmware. Modules and the app hand it their routes as ESP-IDF
`httpd_uri_t` tables, each with an access level; the library registers them, asks for a login on the protected ones and
keeps the sessions. Optionally it serves a web shell: a single-page interface that builds each module's page from a
JSON description the module serves, in a skin chosen in menuconfig.

The library knows no module: it receives only routes and, with the shell, a short entry per module; the HTTP/JSON
format described below is the only agreement between the shell and the modules.

It is an ESP-IDF component and depends on ESP-IDF throughout: `esp_http_server` for the server, NVS for the saved
password, PSA crypto (mbedTLS) for the password hash, `esp_timer` for session times, and with the shell the
`espressif/cjson` package and ESP-IDF's Python at build time.

Complete application code for further cases is in [EXAMPLES.md](EXAMPLES.md).

## Features

- **One server for every module**: routes can be handed over before or after `web_init()`; the server's handler table
  is sized for the routes added before it starts, plus a reserve for later ones.
- **Login**: one password, stored as a salted PBKDF2-SHA256 hash in NVS; sessions in an `HttpOnly`, `SameSite=Strict`
  cookie; a lockout after repeated failures; cross-site writes and requests by another site's name (DNS rebinding)
  refused. An app-provided check can let some requests in without a login, for example those arriving on the device's
  own access point.
- **Web shell** (`CONFIG_WEB_SHELL`): pages, navigation, an overview and a password page built from each module's
  JSON description; plain JavaScript without a framework, usable offline (no CDN), gzipped to at most 20 KB.
- **Skins**: a colour file and a style file chosen separately in menuconfig, or files of the project's own; the build
  checks that the pages use only skin tokens and that the skin defines all of them.
- **Development tools**: a local server that runs the shell from the source files against a device or sample data, and
  a skin editor.

## Requirements

- **ESP-IDF v6.1.** Other versions are not yet tested.
- **The TCP/IP stack initialised before `web_init()`** (`esp_netif_init()`, usually done by the network module):
  without it `web_init()` stops the program with an lwIP assertion ("Invalid mbox").
- **NVS initialised** (`nvs_flash_init()`) for a saved password: without it `web_init()` still starts, `web_set_password()` returns
  `ESP_ERR_NVS_NOT_INITIALIZED`, and logins use `CONFIG_WEB_PASSWORD` only.
- **`CONFIG_WEB_PASSWORD` empty or 8-64 characters**, checked at build time. Empty builds with a warning and nobody can
  log in: `WEB_AUTH` routes then answer only requests the `web_set_trusted()` check accepts.
- **`CONFIG_WEB_MAX_SOCKETS` at most `CONFIG_LWIP_MAX_SOCKETS` - 3**, checked at build time (the server uses three more
  sockets of its own). Other servers in the firmware share lwIP's sockets: the app keeps the total within
  `CONFIG_LWIP_MAX_SOCKETS`.
- **Web shell** (`CONFIG_WEB_SHELL`):
  - `CONFIG_CJSON_NESTING_LIMIT=16` (or less) in the app's `sdkconfig.defaults`, otherwise the build fails: cJSON
    parses nesting by recursion, about 64 bytes of stack per level.
  - `espressif/cjson` is added by the component's `idf_component.yml`. The component manager decides from the
    configuration of the previous build, so after the shell is turned on by editing `sdkconfig` by hand the next build
    stops at configure time with "build again"; the build after it succeeds.
  - A custom colour or style file named in menuconfig must exist, or the build fails.

## Installation & Integration

The component's `Kconfig.projbuild` adds the "Web Config" menu to menuconfig as soon as the component is part of the
build, by any of these three ways:

1. **In the project's `components/` directory**: copy or clone the `esp32_web` directory there.

   ```
   my_project/
   ├── CMakeLists.txt
   ├── components/
   │   └── esp32_web/
   │       ├── CMakeLists.txt
   │       ├── Kconfig.projbuild
   │       ├── idf_component.yml
   │       ├── LICENSE
   │       ├── include/
   │       │   └── esp32_web.h
   │       ├── src/
   │       ├── tools/
   │       └── web/
   ├── main/
   │   ├── CMakeLists.txt
   │   └── main.c
   └── sdkconfig.defaults
   ```

2. **Elsewhere on disk**: name the directory that contains `esp32_web` in the project's top-level `CMakeLists.txt`,
   before `project()`:

   ```cmake
   cmake_minimum_required(VERSION 3.22)
   set(EXTRA_COMPONENT_DIRS "../shared/components")
   include($ENV{IDF_PATH}/tools/cmake/project.cmake)
   project(my_project)
   ```

3. **Through the component manager**: declare it in `main/idf_component.yml`, as a local path or from a git
   repository:

   ```yaml
   dependencies:
     esp32_web:
       path: ../../shared/components/esp32_web
   ```

   ```yaml
   dependencies:
     esp32_web:
       git: https://github.com/AXian0417/esp32_web.git
   ```

   or add it with `idf.py add-dependency --git https://github.com/AXian0417/esp32_web.git esp32_web`. Without a
   version the default branch is used; `version:` (or `--git-ref`) with a tag or a commit pins it.

The component that calls the library names it in its `CMakeLists.txt`; `esp32_web.h` includes `esp_http_server.h`,
which comes with it:

```cmake
idf_component_register(SRCS "main.c"
                       PRIV_REQUIRES esp32_web nvs_flash esp_netif)
```

## Usage Example

An app with one public route and one behind the login. A browser that opens `/status` without a session is sent to
`/login` and back after logging in; other clients get 401.

```c
#include <inttypes.h>
#include <stdio.h>
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "esp32_web.h"

#define TAG "app"

/* The app's: brings up the network (and with it the TCP/IP stack). */
void network_start(void);

static esp_err_t health_get(httpd_req_t* req)
{
    return httpd_resp_sendstr(req, "ok");
}

/* Runs only for a logged-in browser: the library checked the session before calling it. */
static esp_err_t status_get(httpd_req_t* req)
{
    char body[48];
    snprintf(body, sizeof(body), "{\"uptime_s\":%" PRId64 "}", esp_timer_get_time() / 1000000);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, body);
}

/* Kept by pointer: static. */
static const httpd_uri_t s_public[] = {
    { .uri = "/health", .method = HTTP_GET, .handler = health_get },
};
static const httpd_uri_t s_private[] = {
    { .uri = "/status", .method = HTTP_GET, .handler = status_get },
};

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    network_start();

    /* Before web_init(): kept and registered when the server starts, which sizes its table for them. */
    ESP_ERROR_CHECK(web_add_routes(s_public, 1, WEB_PUBLIC));
    ESP_ERROR_CHECK(web_add_routes(s_private, 1, WEB_AUTH));

    err = web_init();
    if (err != ESP_OK)
    {
        /* For example ESP_ERR_HTTPD_HANDLER_EXISTS: two tables claim the same URI and method. */
        ESP_LOGE(TAG, "web_init: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "listening; log in with CONFIG_WEB_PASSWORD until a password is saved");
}
```

Further examples in [EXAMPLES.md](EXAMPLES.md):

- [A module in the web shell](EXAMPLES.md#a-module-in-the-web-shell): a JSON API with its UI description, an action
  that runs in the background, and the module's entry in the shell.
- [Trusting the device's access point](EXAMPLES.md#trusting-the-devices-access-point): requests arriving on the
  device's own access point reach `WEB_AUTH` routes without a login.

## Configuration

The options are in menuconfig → **Web Config** (top level, not under Component config).

### Server

| Option | Default | Effect |
|---|---|---|
| `CONFIG_WEB_PORT` | 80 | HTTP port. |
| `CONFIG_WEB_EXTRA_HANDLERS` | 4 | Room for routes added after `web_init()` (0-64, 12 bytes of RAM each). Routes added before it, the login's and the shell's always fit; beyond the reserve `web_add_routes()` fails with `ESP_ERR_HTTPD_HANDLERS_FULL`. |
| `CONFIG_WEB_MAX_SOCKETS` | 7 | Open connections (1-16); when full, the oldest is dropped. A browser opens up to 6 per page and a phone's captive-portal checks more (an iPhone held 7 while showing the shell); fewer load pages slowly or incompletely. |
| `CONFIG_WEB_STACK` | 6144 | Server task stack in bytes (4096-16384). |
| `CONFIG_WEB_BODY_TIMEOUT_S` | 10 | Seconds (1-60) for a body this library reads (login, password change) or drops (refused requests, and what a `WEB_AUTH` handler leaves unread) to arrive; then the connection is closed. A slow client can still hold the server for this time plus the 5 s receive timeout. |

### Login

| Option | Default | Effect |
|---|---|---|
| `CONFIG_WEB_PASSWORD` | "" | Password until `web_set_password()` saves another: 8-64 printable characters. Empty: nobody can log in (the build warns). |
| `CONFIG_WEB_MAX_SESSIONS` | 4 | Logged-in browsers (1-16); when full, a new login replaces the session unused the longest. |
| `CONFIG_WEB_SESSION_IDLE_MIN` | 30 | A session unused this many minutes ends (1-1440). |
| `CONFIG_WEB_PASSWORD_ITER` | 2048 | PBKDF2 iterations for a saved password (1000-10000). Each saved password keeps its own count. About 0.1 ms per iteration on an ESP32-S3, computed in the server task: 2048 takes 0.2 s per login and twice that for a password change, during which no other request is answered. |
| `CONFIG_WEB_LOGIN_MAX_FAIL` | 5 | Failed logins before login is locked (1-100). |
| `CONFIG_WEB_LOGIN_LOCK_S` | 30 | Lock time in seconds (1-3600), counted for all clients together. Trusted requests are not affected. |

### Web shell

| Option | Default | Effect |
|---|---|---|
| `CONFIG_WEB_SHELL` | n | Serves the shell at `/`, the module list at `/api/modules` and password changes at `/api/web/password`. Modules that have their own fallback pages should turn those off. |
| `CONFIG_WEB_APP_TITLE` | `ESP32` | Product name in the header and the page title. |
| `CONFIG_WEB_APP_HOME` | "" | Module shown when the shell opens without a page in the address (for example in a captive-portal window). Empty or not added: the overview with several modules, else the only one. |
| `CONFIG_WEB_APP_ORDER` | "" | Comma-separated module ids, e.g. `wifi,ota`; modules not listed follow in the order they were added. |
| `CONFIG_WEB_COLORS_SKY` / `_EMERALD` / `_CUSTOM` | sky | Colour half of the skin. |
| `CONFIG_WEB_COLORS_PATH` | "" | With `_CUSTOM`: a `.css` file in the project, relative to the project directory (or absolute). |
| `CONFIG_WEB_STYLE_TERMINAL` / `_SOFT` / `_BRUTAL` / `_EDITORIAL` / `_PILL` / `_CUSTOM` | terminal | Style half of the skin: terminal (monospace, upper case, dashed lines), soft (sans-serif, shadowed cards, round corners), brutal (thick frames, hard offset shadows, square corners), editorial (serif headings, thin rules, wide spacing), pill (capsule controls, large spacing, deep shadows). |
| `CONFIG_WEB_STYLE_PATH` | "" | With `_CUSTOM`: as for colours. |

## API Reference

```c
#include "esp32_web.h"
```

### Server and routes

```c
esp_err_t web_init(void);
esp_err_t web_add_routes(const httpd_uri_t* routes, size_t n, web_access_t access);
httpd_handle_t web_get_server(void);
```

- `web_init()` starts the server and registers the routes added so far, the login routes and, with the shell, the
  shell's routes (behind the login like `WEB_AUTH`). The handler table holds exactly those plus
  `CONFIG_WEB_EXTRA_HANDLERS`. Returns `ESP_ERR_INVALID_STATE` when already started (or starting in another task),
  `ESP_ERR_NO_MEM`, or the `esp_http_server` error, including `ESP_ERR_HTTPD_HANDLER_EXISTS` when two tables claim the
  same URI and method. On failure the server is stopped and `web_init()` may be called again. Once started, the server
  runs for good: there is no function to stop it.
- `web_add_routes()` hands routes to the server: kept and registered by `web_init()` when called before it, registered
  at once after it. The table is kept by pointer, not copied: it must stay valid (usually `static const`). `access` is
  `WEB_PUBLIC` or `WEB_AUTH`. Returns `ESP_ERR_INVALID_ARG` for an unknown access, `ESP_ERR_NO_MEM` before
  `web_init()`, the `esp_http_server` error after it, `ESP_ERR_HTTPD_HANDLERS_FULL` beyond the reserve. Routes cannot be
  removed. May be called from any task.
- `web_get_server()` returns the server handle for advanced use (for example `httpd_register_err_handler()`); `NULL`
  before `web_init()`.

### Login

```c
typedef bool (*web_trust_cb_t)(httpd_req_t* req);

void web_set_trusted(web_trust_cb_t fn);
esp_err_t web_set_password(const char* pass);
```

- `web_set_trusted()` installs a check that lets some requests reach `WEB_AUTH` routes without logging in, usually one
  that recognises the device's own access point, whose stations have passed that network's password. `fn` is called
  from the server task for every `WEB_AUTH` request, before the session is checked; `NULL` trusts none. The checks of
  the `Host` and `Origin` headers (see [Routes and access](#routes-and-access)) come first and hold for trusted
  requests too: trust by network location alone would let a page of another site in through DNS rebinding.
- `web_set_password()` changes the password, saves its hash in NVS and logs every browser out. `pass`: 8-64 printable
  ASCII characters; `NULL` erases the saved one, returning to `CONFIG_WEB_PASSWORD`. Returns `ESP_ERR_INVALID_ARG` for
  a password outside the rule (nothing changes), or an NVS error. Takes as long as the hash (see
  `CONFIG_WEB_PASSWORD_ITER`).

### Web shell (requires `CONFIG_WEB_SHELL`)

```c
typedef struct
{
    const char* id;
    const char* title;
    const char* icon;
    const char* api;
    const char* home;
} web_module_info_t;

esp_err_t web_add_module(const web_module_info_t* m);
```

`web_add_module()` shows a module in the shell; callable before or after `web_init()`. The structure is copied, the
strings are not and must stay valid (usually literals). The module serves its own routes, added with `web_add_routes()`.

| Member | |
|---|---|
| `id` | lowercase letters, digits, `-` and `_`; used in the page address (`#/<id>`). `password` is the shell's own. |
| `title` | shown in the navigation and the overview |
| `icon` | `wifi`, `upload`, `settings`, `info`, `power`, `chart` or `x`; `NULL` or another name shows the title's first letter |
| `api` | path of the module's JSON API, starting with `/`; the shell reads `<api>/ui` and `<api>` |
| `home` | the module's own page, linked when the shell cannot render its description; may be `NULL` |

Returns `ESP_ERR_INVALID_ARG` for a missing or malformed member, `ESP_ERR_INVALID_STATE` for an id already added,
`ESP_ERR_NO_MEM`. Modules cannot be removed; a module stopped at run time keeps answering its routes (for example with
503), which the shell shows as an error.

### Types

| Type | Values |
|---|---|
| `web_access_t` | `WEB_PUBLIC`: anyone. `WEB_AUTH`: logged-in browsers and requests the trusted check accepts. |
| `web_trust_cb_t` | the check given to `web_set_trusted()`: `true` lets the request in without a login. |

## Routes and access

The library registers these routes itself; the app's and the modules' routes come on top:

| Route | With | Access | Does |
|---|---|---|---|
| `GET /login`, `POST /login` | always | public | the login form and the login |
| `POST /logout` | always | public | ends the session |
| `GET /`, `/app.js`, `/base.css`, `/theme.css` | `CONFIG_WEB_SHELL` | like `WEB_AUTH` | the shell's files |
| `GET /api/modules` | `CONFIG_WEB_SHELL` | like `WEB_AUTH` | the module list |
| `POST /api/web/password` | `CONFIG_WEB_SHELL` | like `WEB_AUTH` | password change |

- URIs are matched exactly (the server's default matcher): a route serves one path and one method.
- `WEB_AUTH` routes are wrapped: the library checks the request, then calls the route's own handler with its own
  `user_ctx`. The first two checks also apply to the login routes, and hold for trusted requests too.
  - The `Host` must be an IP address (IPv6 in brackets) or a `.local` name, with an optional port: a page whose own
    name is made to resolve to the device (DNS rebinding) sends that name, and the browser would treat its scripts as
    the device's own. A `GET` under any other name is redirected to the same path at the address the client connected
    to (for example `http://my-device.lan/` to `http://192.168.1.20/`, or a captive-portal probe for
    `captive.apple.com` to the access point's address); other methods get 403.
  - A request that is not `GET` and carries an `Origin` other than `http://<Host>` is refused with 403; so is an
    `Origin` too long to be read whole.
  - Without a valid session and not trusted: a browser asking for a page (`GET` with `Accept: text/html`) is
    redirected to `/login?next=<path>`; anything else gets 401.
  - After a `WEB_AUTH` route answers, refused or not, what is left of the body is read and dropped within
    `CONFIG_WEB_BODY_TIMEOUT_S`. A rest larger than the TCP receive window, or one that does not arrive in time, has
    its connection closed instead, so a refused large upload or a client sending its body slowly does not hold the
    server; the client may then see the connection reset rather than the answer.
- The library registers no 404 handler; the app may register one on `web_get_server()`. A server has one 404 handler.
- Routes added after `web_init()` use the reserve of `CONFIG_WEB_EXTRA_HANDLERS`; when it runs out, `web_add_routes()`
  fails and the log names the option to raise.

### Login and sessions

- `/login` (GET, POST) is a plain HTML form; `/logout` (POST) ends the session. With the shell the login page takes the
  skin's colours and style.
- A login starts a session: a 128-bit random `sid` cookie (`Path=/; HttpOnly; SameSite=Strict`) kept in RAM, so a reboot
  logs everyone out. Sessions end after `CONFIG_WEB_SESSION_IDLE_MIN` without use; when `CONFIG_WEB_MAX_SESSIONS` are in
  use, a new login replaces the one unused the longest.
- After `CONFIG_WEB_LOGIN_MAX_FAIL` failed logins, login is refused for `CONFIG_WEB_LOGIN_LOCK_S` (429), counted for
  all clients together.
- The password is `CONFIG_WEB_PASSWORD` until one is saved; a saved one is kept in the NVS namespace `web` as a salt,
  an iteration count and a PBKDF2-SHA256 hash. To protect it against a copy of the flash, use flash and NVS
  encryption.

### Writing handlers

The server has one task: while a handler runs, no other request is answered, from any module. A handler may wait
briefly (for example for a module's task to take a command); longer work goes elsewhere:

- A short request that starts long work: queue the work to the module's own task, answer at once, and let the page
  poll `GET <api>` for the result ([EXAMPLES.md](EXAMPLES.md#a-module-in-the-web-shell)).
- A request that is itself long (a large upload or download): hand it to the module's own task with
  `httpd_req_async_handler_begin()`; each such request holds a socket.
- Behind `WEB_AUTH`, what a handler that returns `ESP_OK` leaves of the body is dropped as above. A `WEB_PUBLIC`
  handler that leaves part of it makes the server read the rest in its task, with no time limit; to refuse a large
  body there, return `ESP_FAIL` (the connection closes).
- Read a body with one receive timeout and a limit on the whole: a retry holds every other request for another
  timeout, and a client sending a byte just within each timeout holds them for as long as its body lasts.
- Check the shape of a JSON body (one flat object, a bounded number of members) before parsing it, and answer 400
  otherwise.

## Web shell

`CONFIG_WEB_SHELL`. The shell is served from `/` (`index.html`, `app.js`, `base.css`, `theme.css`), gzipped with
`Cache-Control: no-cache` and an ETag, so an unchanged file answers 304. Its routes are behind the login like
`WEB_AUTH`.

- `GET /api/modules` gives the product name, the landing module, whether a password exists, and the modules in order.
  With one module the shell shows it without navigation; with several it adds an overview and navigation (a side bar on
  wide screens, tabs at the bottom on phones, "More" beyond 5).
- Each module page is built from `GET <api>/ui` and `GET <api>`. The overview shows one card per module with its
  status fields marked `summary`.
- The header holds the product name, Password and Log out. The password page (`#/password`) changes the password
  through `POST /api/web/password` (`{"current","new"}`; 403 for a wrong current password, 429 while locked, 400 for
  a new password outside the rule); every browser is logged out except the one that changed it, which gets a new session.
- Values from the device are inserted as text, never as HTML, and carry `translate="no"`, so a page translator leaves
  network names and addresses alone; labels stay translatable.
- Every API request that gets no answer within 10 s shows "Device not reachable" and gives back the button.
- The shell loads nothing from the Internet: it works while a phone is on the device's access point without
  Internet.

### HTTP/JSON contract

A module that appears in the shell serves:

| Endpoint | Answers |
|---|---|
| `GET <api>/ui` | the UI description (below); fixed, so it can be a string constant |
| `GET <api>` | the current values: `{"<key>": <value>, ...}`; `secret` fields are never sent |
| `POST <api>` | writes the keys it carries: `{"ok":true}`, or 400 with `{"ok":false,"key":"...","error":"..."}` |
| `POST <api>/<action>` | starts an action and answers at once: `{"ok":true}`, or 503 with `error` when it cannot start |

```json
{
  "schema": 1,
  "sections": [
    { "type": "status", "poll": 2000,
      "fields": [ { "key": "rssi", "label": "Signal strength", "unit": "dBm", "summary": true } ] },
    { "type": "form",
      "fields": [ { "key": "ssid", "label": "Network", "widget": "text" },
                  { "key": "pass", "label": "Password", "widget": "password", "secret": true },
                  { "key": "hostname", "label": "Host name", "widget": "text", "advanced": true } ] },
    { "type": "list", "key": "networks", "columns": ["ssid", "rssi"], "refresh": "scan", "select": "ssid" },
    { "type": "action", "key": "reconnect", "label": "Reconnect" }
  ]
}
```

| Element | Meaning |
|---|---|
| `schema` | format version, 1. Another version shows only the module's title and its `home` link. |
| section `type` | `status` (read-only fields, refreshed every `poll` ms), `form` (fields saved with Save), `list` (rows of an array value), `action` (a button), `custom` (an element of the module's own). Unknown types are skipped. |
| section `title` | card title; optional |
| field `widget` | `text`, `password`, `number` (`min`, `max`, `unit`), `select` (`options`: `[[value, label], ...]`), `switch` (boolean); `maxlength` and `pattern` are checked before sending, the module checks again |
| field `secret` | written only, never read back |
| field `advanced` | shown under Advanced |
| field `group` | when one field of the group changes, the whole group is sent; an empty `secret` field is not |
| field `summary` | shown on the overview |
| status field `options` | `[[value, label], ...]`: the value is shown as its label; booleans show Yes / No |
| list `columns` | keys, or `[key, label]`, or `[key, label, options]`; a boolean cell shows a check mark. Put long, free text in the first column. |
| list `refresh` / `select` | the action that refreshes the list; the form field filled when a row is clicked |
| list `actions` | per-row buttons `[{key, label, icon, arg, confirm}]`: `POST <api>/<key>` with `{"<arg>": <the row's arg value>}` |
| action `confirm` | the first press arms the button for 3 s, a second press sends (no dialog: captive-portal windows may not show one) |
| action `state` / `states` | the button follows a value of `GET <api>`: `states` is `[[value, label], ...]`, the button sends `POST <api>/<value>` with that label (`{key}` in it is replaced by that key's value), and is hidden for other values |
| status / form `actions` | buttons in the same card, in the format of an `action` section |
| `custom` | `{"type":"custom","tag":"<element>","src":"<script URL>","title"}`: the shell loads the script as a module once, creates the element with an `api` attribute, and refreshes the module when the element dispatches a bubbling `refresh` event |

- Values are strings, integers and booleans. Addresses are `"a.b.c.d"` strings, `""` meaning none; enumerations are
  strings.
- `POST <api>` carries only the keys to change. The module checks them all before applying any; an unknown key is
  invalid.
- An action's answer may carry `"values"` in the format of `GET <api>`, which the shell shows at once: for actions after
  which the device may be unreachable.
- Labels are plain English, written in normal case (the skin may set the case); the browser translates them.
- New optional elements are added to schema 1; older shells skip what they do not know.

### Skins

The skin is a colour file followed by a style file, served together as `/theme.css`. Both only set CSS custom
properties (tokens) on `:root`; the shell's components use nothing but these tokens.

- Colour files (`web/skins/colors/`) hold the colours, light and dark. Style files (`web/skins/styles/`) hold fonts,
  letter case, borders, shadows, sizes and spacing, and no colour values: where they need a colour they use a colour
  token.
- A custom file stays in the project: start from `web/skins/colors/sky.css` or `web/skins/styles/terminal.css` and
  select it with `CONFIG_WEB_COLORS_CUSTOM` / `CONFIG_WEB_STYLE_CUSTOM`.
- The build fails, naming file and line, when `base.css`, `app.js`, `index.html`, the login page or the style file
  holds a colour literal (`#rgb`, `#rrggbb`, `rgb(`, `rgba(`, `hsl(`, `hsla(`), or when the skin lacks a token the
  pages use. An element id made only of hex letters (`#add`) reads as a colour.
- System fonts only: the shell works offline and within its size budget.

### Development tools

`tools/` holds tools that use only Python's standard library and do not go into the firmware:

```
python3 components/esp32_web/tools/dev_server.py [<device>] [--port 8000] [--password PW] [--colors sky] [--style terminal]
```

- Serves the shell from `web/` on `127.0.0.1`, read on every request: save a file and reload the page. With a device
  address, the module APIs go to the device with a session this server logs in for; without one,
  `tools/sample_module.json` answers them and saves succeed without effect.
- `http://127.0.0.1:8000/_dev/skin` is the skin editor: adjust every token with a live preview of the shell and the
  login page, light and dark, desktop and phone width, and download the colour and style files for
  `CONFIG_WEB_COLORS_CUSTOM` / `CONFIG_WEB_STYLE_CUSTOM`.

## Limitations

- **One server task**: someone on the network can keep every page from answering, by sending headers one byte at a
  time just within the receive timeout (5 s; the server waits up to the 1024-byte header and 512-byte URI limits, about
  2 hours), or by sending a large body to a route that does not read it. Normal clients do not; a silent client (a
  phone that left) holds it for one receive timeout at most.
- **Password hashing blocks**: a login or a password change computes PBKDF2 in the server task (see
  `CONFIG_WEB_PASSWORD_ITER`).
- **One password**: there are no user accounts or roles.

## Compatibility

- **Developed with**: ESP-IDF v6.1. Other ESP-IDF versions: not yet tested.
- **Tested on hardware**: ESP32-S3 (login, sessions, the shell with two modules, skins, phones' captive-portal windows
  on iOS).
- **Build verified only**: ESP32, ESP32-S2, ESP32-C2, ESP32-C5, ESP32-C6 and ESP32-C61, with the shell; ESP32-C3 with
  and without it.
- **Other targets**: not yet tested.

## License

MIT — see [LICENSE](LICENSE).
