#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run the shell on this computer, with a device or offline.

usage: dev_server.py [<device>] [--port 8000] [--password PW] [--colors sky] [--style terminal]

The shell's files come from esp32_web/web, read on every request, so saving a file and reloading
the page shows the change without building. With a device, the module APIs go to it with a session
this server logs in for; without one, sample_module.json answers them and saves succeed without
effect. /_dev/skin is the skin editor. --colors and --style take a built-in name or a file path,
as Kconfig does. Listens on 127.0.0.1 only: the session it holds can change the device's settings.
Standard library only.
"""
import argparse
import getpass
import http.server
import json
import os
import re
import sys
import threading
import urllib.error
import urllib.parse
import urllib.request

# Importing a neighbour would otherwise leave __pycache__ in the component.
sys.dont_write_bytecode = True
from pack_shell import THEME  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
WEB = os.path.join(os.path.dirname(HERE), 'web')
SKINS = os.path.join(WEB, 'skins')
SHELL = {'/': ('index.html', 'text/html'), '/app.js': ('app.js', 'text/javascript'),
         '/base.css': ('base.css', 'text/css')}
# Hop-by-hop or rewritten here; the rest of the device's headers pass through.
SKIP_HEADERS = {'connection', 'keep-alive', 'transfer-encoding', 'content-length', 'set-cookie', 'server', 'date'}


class NoRedirect(urllib.request.HTTPRedirectHandler):
    # The browser follows the device's redirects itself.
    def redirect_request(self, *args, **kwargs):
        return None


class Device:
    def __init__(self, base, password):
        self.base = base
        self.password = password
        self.cookie = ''
        self.lock = threading.Lock()
        self.opener = urllib.request.build_opener(NoRedirect)

    def login(self):
        body = urllib.parse.urlencode({'password': self.password}).encode()
        try:
            r = self.opener.open(urllib.request.Request(self.base + '/login', data=body), timeout=10)
        except urllib.error.HTTPError as e:
            r = e
        sid = self.sid(r.headers)
        if not sid:
            raise SystemExit(f'dev_server: login to {self.base} failed (HTTP {r.status}): check the password')
        self.cookie = sid

    @staticmethod
    def sid(headers):
        for value in headers.get_all('Set-Cookie') or []:
            m = re.match(r'\s*(sid=[^;]+)', value)
            if m:
                return m.group(1)
        return None

    def forward(self, method, path, body, headers):
        for attempt in (0, 1):
            req = urllib.request.Request(self.base + path, data=body, method=method)
            for name in ('Content-Type', 'Accept', 'Accept-Encoding', 'Origin'):
                if headers.get(name):
                    req.add_header(name, headers[name])
            if req.has_header('Origin'):
                # The device refuses cross-site writes; to it this server is the browser.
                req.add_header('Origin', self.base)
            req.add_header('Cookie', self.cookie)
            try:
                r = self.opener.open(req, timeout=30)
            except urllib.error.HTTPError as e:
                r = e
            # An expired session: log in again once, unless this request is the login itself.
            if r.status == 401 and attempt == 0 and not path.startswith('/login'):
                with self.lock:
                    self.login()
                continue
            # Changing the password logs out every other session and gives the caller a new one.
            sid = self.sid(r.headers)
            if sid:
                self.cookie = sid
            return r.status, r.headers, r.read()


def skin_file(kind, flag, value):
    path = os.path.join(SKINS, kind, value + '.css')
    if os.path.isfile(path):
        return path
    if os.path.isfile(value):
        return os.path.abspath(value)
    raise SystemExit(f'dev_server: {flag} "{value}": neither a built-in ({", ".join(builtins(kind))}) nor a file')


def builtins(kind):
    folder = os.path.join(SKINS, kind)
    return {f[:-4]: open(os.path.join(folder, f), encoding='utf-8').read()
            for f in sorted(os.listdir(folder)) if f.endswith('.css')}


class Sample:
    """Stands in for a device: the module descriptions and values of sample_module.json."""

    def __init__(self):
        self.data = json.load(open(os.path.join(HERE, 'sample_module.json'), encoding='utf-8'))

    def forward(self, method, path, body, headers):
        path = urllib.parse.urlsplit(path).path
        ok = (200, {'Content-Type': 'application/json'})
        if method == 'GET' and path == '/api/modules':
            return ok + (json.dumps(self.data['modules']).encode(),)
        api = self.data['apis'].get(path[:-3] if path.endswith('/ui') else path)
        if method == 'GET' and api:
            return ok + (json.dumps(api['ui'] if path.endswith('/ui') else api['values']).encode(),)
        if method == 'POST' and path in ('/login', '/logout'):
            return 303, {'Location': '/'}, b''
        if method == 'POST':
            return ok + (b'{"ok":true}',)
        return 404, {'Content-Type': 'text/plain'}, b'Not in the sample'


def make_handler(device, colors, style):
    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, fmt, *args):
            pass

        def send(self, status, ctype, data, extra=()):
            self.send_response(status)
            self.send_header('Content-Type', ctype)
            self.send_header('Content-Length', str(len(data)))
            self.send_header('Cache-Control', 'no-store')
            for name, value in extra:
                self.send_header(name, value)
            self.end_headers()
            self.wfile.write(data)

        def skin(self):
            return (open(colors, encoding='utf-8').read().strip() + '\n\n' +
                    open(style, encoding='utf-8').read().strip() + '\n')

        def local(self, path):
            if path == '/login':
                # The page the build would make, before the device fills in a message and the target.
                page = open(os.path.join(WEB, 'login.html'), encoding='utf-8').read()
                page = THEME.sub(lambda m: self.skin().strip(), page, count=1)
                return 'text/html', page.replace('<!--msg-->', '').replace('<!--next-->', '/').encode()
            if path in SHELL:
                name, ctype = SHELL[path]
                return ctype, open(os.path.join(WEB, name), 'rb').read()
            if path == '/theme.css':
                return 'text/css', self.skin().encode()
            if path == '/_dev/skin':
                return 'text/html', open(os.path.join(HERE, 'skin_editor.html'), 'rb').read()
            if path == '/_dev/skins':
                data = {'colors': builtins('colors'), 'styles': builtins('styles'),
                        'current': {'colors': open(colors, encoding='utf-8').read(),
                                    'style': open(style, encoding='utf-8').read()}}
                return 'application/json', json.dumps(data).encode()
            return None

        def handle_any(self):
            path = urllib.parse.urlsplit(self.path).path
            body = self.rfile.read(int(self.headers.get('Content-Length') or 0)) or None
            if self.command == 'GET':
                found = self.local(path)
                if found:
                    return self.send(200, *found)
            try:
                status, headers, data = device.forward(self.command, self.path, body, self.headers)
            except (urllib.error.URLError, OSError) as e:
                return self.send(502, 'text/plain', f'Device not reachable: {e}'.encode())
            extra = [(k, v) for k, v in headers.items() if k.lower() not in SKIP_HEADERS and k.lower() != 'content-type']
            self.send(status, headers.get('Content-Type', 'application/octet-stream'), data, extra)

        do_GET = do_POST = do_PUT = do_DELETE = handle_any

    return Handler


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument('device', nargs='?', help='device address, e.g. 192.168.1.50; left out: offline, with the sample module')
    ap.add_argument('--port', type=int, default=8000)
    ap.add_argument('--password', help='login password; asked for when left out')
    ap.add_argument('--colors', default='sky', help='built-in colour name or file path')
    ap.add_argument('--style', default='terminal', help='built-in style name or file path')
    args = ap.parse_args()

    colors = skin_file('colors', '--colors', args.colors)
    style = skin_file('styles', '--style', args.style)
    if args.device:
        base = args.device if '://' in args.device else 'http://' + args.device
        device = Device(base.rstrip('/'), args.password if args.password is not None else getpass.getpass('Device password: '))
        try:
            device.login()
        except (urllib.error.URLError, OSError) as e:
            raise SystemExit(f'dev_server: {base} not reachable: {e}')
    else:
        device = Sample()
        print('offline: module APIs answered by sample_module.json', flush=True)

    server = http.server.ThreadingHTTPServer(('127.0.0.1', args.port), make_handler(device, colors, style))
    print(f'shell:       http://localhost:{args.port}/', flush=True)
    print(f'skin editor: http://localhost:{args.port}/_dev/skin', flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
