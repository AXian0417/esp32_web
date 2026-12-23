#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build the shell's embedded files: check them, gzip them and skin the login page.

usage: pack_shell.py <web dir> <colors css> <style css> <out dir>

The skin is the colour file followed by the style file, served as theme.css. Writes
shell_index.html.gz, shell_app.js.gz, shell_base.css.gz, shell_theme.css.gz and login.html to
<out dir>. Fails (exit 1) when a checked file or the style file holds a colour literal, since
colours belong to the colour file; when the skin, or the login page's own default theme, lacks a
token the files use; or when the gzipped shell exceeds its budget. An id made only of hex letters (#add, #fade) reads as a
colour: name it otherwise. Standard library only.
"""
import gzip
import os
import re
import sys

BUDGET = 20 * 1024
SHELL = (('index.html', 'index.html'), ('app.js', 'app.js'), ('base.css', 'base.css'))
COLOUR = re.compile(r'#(?:[0-9a-fA-F]{8}|[0-9a-fA-F]{6}|[0-9a-fA-F]{3,4})\b|\b(?:rgba?|hsla?)\(')
# The login page keeps a default theme for builds without the shell; only that part may hold colours.
THEME = re.compile(r'/\*theme\*/.*?/\*/theme\*/', re.S)
USES = re.compile(r'var\((--[\w-]+)')
DEFINES = re.compile(r'(--[\w-]+)\s*:')


def colours(name, text):
    errors = []
    for n, line in enumerate(text.splitlines(), 1):
        for m in COLOUR.finditer(line):
            errors.append(f'{name}:{n}: colour literal "{m.group(0)}": use a token from the skin')
    return errors


def missing(theme_name, theme, users):
    defined = set(DEFINES.findall(theme))
    return [f'{theme_name} lacks {token}, used by {name}'
            for name, text in users for token in sorted(set(USES.findall(text)) - defined)]


def blank_theme(text):
    # Keeps line numbers of the rest of the file.
    return THEME.sub(lambda m: '\n' * m.group(0).count('\n'), text)


def main():
    web, colors, style, out = sys.argv[1:5]
    read = lambda path: open(path, encoding='utf-8').read()

    login = read(os.path.join(web, 'login.html'))
    if len(THEME.findall(login)) != 1:
        sys.exit('esp32_web: login.html needs exactly one /*theme*/ ... /*/theme*/ block')
    login_rest = blank_theme(login)
    shell = [(name, read(os.path.join(web, src))) for name, src in SHELL]
    theme = read(colors).strip() + '\n\n' + read(style).strip() + '\n'
    skin = f'the skin ({os.path.basename(colors)} + {os.path.basename(style)})'
    errors = colours('login.html', login_rest) + colours(os.path.basename(style), read(style))
    for name, text in shell:
        errors += colours(name, text)
    errors += missing(skin, theme, shell + [('login.html', login_rest), (os.path.basename(style), read(style))])
    errors += missing('the login page\'s default theme', THEME.search(login).group(0), [('login.html', login_rest)])
    if errors:
        sys.exit('esp32_web: ' + '\nesp32_web: '.join(errors))

    total = 0
    files = [(name, open(os.path.join(web, src), 'rb').read()) for name, src in SHELL]
    for name, raw in files + [('theme.css', theme.encode())]:
        # mtime=0 keeps the output identical for identical input.
        data = gzip.compress(raw, 9, mtime=0)
        total += len(data)
        with open(os.path.join(out, f'shell_{name}.gz'), 'wb') as f:
            f.write(data)
    if total > BUDGET:
        sys.exit(f'esp32_web: the gzipped shell is {total} bytes, over its {BUDGET} byte budget')

    with open(os.path.join(out, 'login.html'), 'w', encoding='utf-8') as f:
        f.write(THEME.sub(lambda m: theme.strip(), login, count=1))


if __name__ == '__main__':
    main()
