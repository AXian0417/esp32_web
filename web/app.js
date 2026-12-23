// SPDX-License-Identifier: MIT
'use strict';

/*
 * Renders modules from their JSON APIs (HTTP/JSON contract, schema 1). Data from the device is only
 * ever inserted as text, never as HTML. Values get translate="no" so a page translator leaves
 * SSIDs and addresses alone; labels stay translatable. Not every translator honours it on inputs
 * (Safari rewrites their values), so what is sent never comes from a control the user has not
 * edited.
 */

const $main = document.getElementById('main');
let info = null;
let current = null;
let uid = 0;

function el(tag, attrs, ...kids) {
    const e = document.createElement(tag);
    for (const [k, v] of Object.entries(attrs || {})) {
        if (v == null || v === false) {
            continue;
        }
        if (k.startsWith('on')) {
            e.addEventListener(k.slice(2), v);
        } else {
            e.setAttribute(k, v === true ? '' : v);
        }
    }
    e.append(...kids.flat(Infinity).filter(c => c != null));
    return e;
}

/*
 * The symbols of index.html's sprite that modules may name, for the navigation and for row actions.
 * Other names fall back: the title's first letter in the navigation, the label on a row action.
 */
const ICONS = ['wifi', 'upload', 'settings', 'info', 'power', 'chart', 'x'];

function icon(name) {
    const ns = 'http://www.w3.org/2000/svg';
    const svg = document.createElementNS(ns, 'svg');
    const use = document.createElementNS(ns, 'use');
    svg.setAttribute('class', 'icon');
    svg.setAttribute('aria-hidden', 'true');
    use.setAttribute('href', '#i-' + name);
    svg.append(use);
    return svg;
}

function navIcon(item) {
    if (item.icon && (ICONS.includes(item.icon) || item.icon === 'overview')) {
        return icon(item.icon);
    }
    return el('span', { class: 'icon letter', 'aria-hidden': 'true', translate: 'no' }, (item.title || item.id).charAt(0));
}

const words = key => key.charAt(0).toUpperCase() + key.slice(1).replace(/_/g, ' ');

const eq = (a, b) => a === b || (Number.isNaN(a) && Number.isNaN(b));

class LoginNeeded extends Error {}

/*
 * A device that left the network (e.g. it switched to another one) never answers or resets the
 * connection, so without a limit a request would wait for as long as the browser does.
 */
const REQUEST_TIMEOUT_MS = 10000;

async function api(method, url, body) {
    const ctl = new AbortController();
    const timer = setTimeout(() => ctl.abort(), REQUEST_TIMEOUT_MS);
    let r;
    let json = null;
    try {
        try {
            r = await fetch(url, {
                method,
                cache: 'no-store',
                headers: body ? { 'Content-Type': 'application/json' } : undefined,
                body: body ? JSON.stringify(body) : undefined,
                signal: ctl.signal,
            });
        } catch (e) {
            throw new Error('Device not reachable');
        }
        if (r.status === 401) {
            location.href = '/login?next=' + encodeURIComponent(location.pathname + location.hash);
            throw new LoginNeeded();
        }
        try {
            json = await r.json();
        } catch (e) {
            /* Not JSON: an error page of the server. */
        }
        if (ctl.signal.aborted) {
            throw new Error('Device not reachable');
        }
    } finally {
        clearTimeout(timer);
    }
    if (!r.ok) {
        const err = new Error((json && json.error) || r.status + ' ' + r.statusText);
        err.key = json && json.key;
        throw err;
    }
    return json;
}

let toastTimer = 0;
function toast(msg, kind) {
    const t = document.getElementById('toast');
    t.textContent = msg;
    t.className = 'show ' + (kind || '');
    clearTimeout(toastTimer);
    toastTimer = setTimeout(() => { t.className = ''; }, 3000);
}

function fail(e) {
    if (!(e instanceof LoginNeeded)) {
        toast(e.message, 'error');
    }
}

function display(f, v) {
    if (v == null || v === '') {
        return '—';
    }
    if (typeof v === 'boolean') {
        return v ? 'Yes' : 'No';
    }
    const o = (f.options || []).find(o => o[0] === v);
    if (o) {
        return o[1];
    }
    return el('span', { translate: 'no' }, String(v) + (f.unit ? ' ' + f.unit : ''));
}

/*
 * `confirm` on an action: the first press arms the button for 3 s and only a second press sends.
 * No dialog: captive-portal windows may not show window.confirm() and then act as if cancelled.
 * An icon button has no room for the prompt: it goes to the toast and the accessible name.
 */
const ARMED = 'Press again to confirm';

function confirmed(button, run) {
    const iconOnly = button.classList.contains('btn-icon');
    let timer = 0;
    let label = '';
    const reset = () => {
        clearTimeout(timer);
        timer = 0;
        if (iconOnly) {
            button.setAttribute('aria-label', label);
        } else {
            button.textContent = label;
        }
        button.classList.remove('armed');
    };
    return () => {
        if (!timer) {
            if (iconOnly) {
                label = button.getAttribute('aria-label');
                button.setAttribute('aria-label', ARMED);
                toast(ARMED);
            } else {
                label = button.textContent;
                button.textContent = ARMED;
            }
            button.classList.add('armed');
            timer = setTimeout(reset, 3000);
            return;
        }
        reset();
        run();
    };
}

/* Polls rewrite only what changed, so an unchanged poll costs no repaint. */
function showValue(dd, f, v) {
    const key = JSON.stringify(v === undefined ? null : v);
    if (dd.dataset.v !== key) {
        dd.dataset.v = key;
        dd.replaceChildren(display(f, v));
    }
}

function makeField(f) {
    const id = 'f' + ++uid;
    const x = { f, focus: () => x.input.focus() };
    let control;

    switch (f.widget) {
        case 'password': {
            x.input = el('input', { id, type: 'password', translate: 'no', maxlength: f.maxlength, pattern: f.pattern,
                                    autocomplete: 'new-password', placeholder: 'Not shown' });
            const eye = el('button', { type: 'button', 'aria-label': 'Show password' }, icon('eye'));
            eye.addEventListener('click', () => {
                const show = x.input.type === 'password';
                x.input.type = show ? 'text' : 'password';
                eye.replaceChildren(icon(show ? 'eye-off' : 'eye'));
            });
            control = el('div', { class: 'pw' }, x.input, eye);
            break;
        }
        case 'number':
            x.input = el('input', { id, type: 'number', translate: 'no', min: f.min, max: f.max, step: 1, required: true,
                                    inputmode: 'numeric' });
            control = f.unit ? el('div', { class: 'with-unit' }, x.input, el('span', { class: 'unit', translate: 'no' }, f.unit))
                             : x.input;
            x.get = () => (x.input.value === '' ? NaN : Number(x.input.value));
            break;
        case 'select':
            x.input = el('select', { id }, (f.options || []).map(([v, label]) => el('option', { value: v }, label)));
            control = x.input;
            break;
        case 'switch':
            x.input = el('input', { id, type: 'checkbox' });
            x.row = el('label', { class: 'field switch' }, el('span', {}, f.label), x.input, el('span', { class: 'knob' }));
            x.get = () => x.input.checked;
            x.set = v => {
                if (x.input.checked !== !!v) {
                    x.input.checked = !!v;
                }
            };
            return finishField(x);
        default:
            x.input = el('input', { id, type: 'text', translate: 'no', maxlength: f.maxlength, pattern: f.pattern, autocomplete: 'off',
                                    autocapitalize: 'none', spellcheck: 'false' });
            control = x.input;
    }
    x.row = el('div', { class: 'field' }, el('label', { for: id }, f.label), control);
    x.get = x.get || (() => x.input.value);
    x.set = v => {
        const text = v == null ? '' : String(v);
        if (x.input.value !== text) {
            x.input.value = text;
        }
    };
    return finishField(x);
}

/*
 * `shown` is what the device last put in the field, as the control holds it. Only user input marks a
 * field edited; a translator rewriting the control fires no events, so its text is never sent.
 */
function finishField(x) {
    x.shown = x.get();
    x.edited = false;
    const mark = () => { x.edited = true; };
    x.input.addEventListener('input', mark);
    x.input.addEventListener('change', mark);
    x.changed = () => x.edited && !eq(x.get(), x.shown);
    x.value = () => (x.changed() ? x.get() : x.shown);
    x.load = v => {
        x.set(v);
        x.shown = x.get();
        x.edited = false;
    };
    x.saved = () => {
        x.shown = x.value();
        x.edited = false;
    };
    return x;
}

/*
 * A boolean is a tick or nothing, which keeps its column narrow; screen readers still hear Yes / No.
 * A value the column's options name shows that text, translatable like a status field's; other
 * values are data and stay untranslated.
 */
function cell(v, options) {
    if (typeof v === 'boolean') {
        return el('td', {}, el('span', { role: 'img', 'aria-label': v ? 'Yes' : 'No' }, v ? icon('check') : null));
    }
    const o = (options || []).find(o => o[0] === v);
    if (o) {
        return el('td', {}, o[1]);
    }
    return el('td', { translate: 'no' }, v == null ? '' : String(v));
}

/*
 * A row action posts { <arg>: the row's <arg> value } to <api>/<key>; it does not pick the row.
 * With a known `icon` it is a small icon button named by its label.
 */
function rowAction(a, r, page) {
    const label = a.label || words(a.key);
    const b = ICONS.includes(a.icon)
        ? el('button', { type: 'button', class: 'btn-secondary btn-icon', 'aria-label': label, title: label }, icon(a.icon))
        : el('button', { type: 'button', class: 'btn-secondary btn-sm' }, label);
    const send = () => page.action(a.key, b, a.arg ? { [a.arg]: r[a.arg] } : undefined);
    const run = a.confirm ? confirmed(b, send) : send;
    b.addEventListener('click', e => {
        e.stopPropagation();
        run();
    });
    return b;
}

/*
 * An action button. With `state` it follows the device: the value of that key picks the entry of
 * `states` ([[key, label], …]) whose key it posts and whose label it shows, `{name}` in the label
 * standing for that value; any other value hides it. Busy or armed, it keeps its label until the
 * next update.
 */
function actionButton(a, page) {
    const b = el('button', { type: 'button', class: 'btn-secondary' }, a.label || words(a.key));
    let key = a.key;
    const send = () => page.action(key, b);
    b.addEventListener('click', a.confirm ? confirmed(b, send) : send);
    if (a.state) {
        b.hidden = true;
        page.updaters.push(values => {
            const st = (a.states || []).find(([k]) => k === values[a.state]);
            b.hidden = !st;
            if (!st || b.disabled || b.classList.contains('armed')) {
                return;
            }
            key = st[0];
            const label = st[1].replace(/\{(\w+)\}/g, (m, k) => (values[k] == null ? '' : String(values[k])));
            if (b.textContent !== label) {
                b.textContent = label;
            }
        });
    }
    return b;
}

/* A card's row of action buttons; null without any. */
function actionRow(acts, page) {
    return acts && acts.length ? el('div', { class: 'actions' }, acts.map(a => actionButton(a, page))) : null;
}

const SECTIONS = {
    status(s, page) {
        const rows = (s.fields || []).map(f => [f, el('dd')]);
        page.updaters.push(values => rows.forEach(([f, dd]) => showValue(dd, f, values[f.key])));
        if (s.poll > 0) {
            page.poll = page.poll ? Math.min(page.poll, s.poll) : s.poll;
        }
        return el('section', { class: 'card' }, el('h2', {}, s.title || 'Status'),
                  el('dl', { class: 'status' }, rows.map(([f, dd]) => [el('dt', {}, f.label), dd])),
                  actionRow(s.actions, page));
    },

    list(s, page) {
        const cols = (s.columns || []).map(c => (Array.isArray(c) ? c : [c, words(c)]));
        const acts = s.actions || [];
        const body = el('tbody');
        const head = el('div', { class: 'card-head' }, el('h2', {}, s.title || words(s.key)));
        let last = null;

        if (s.refresh) {
            const b = el('button', { type: 'button', class: 'btn-secondary btn-sm' }, words(s.refresh));
            b.addEventListener('click', () => page.action(s.refresh, b));
            head.append(b);
        }
        page.updaters.push(values => {
            const rows = values[s.key] || [];
            const text = JSON.stringify(rows);
            if (text === last) {
                return;
            }
            last = text;
            body.replaceChildren(...(rows.length
                ? rows.map(r => el('tr', s.select ? { class: 'pick', onclick: () => page.fill(s.select, r[s.select]) } : {},
                                   cols.map(([k, , options]) => cell(r[k], options)),
                                   acts.length ? el('td', { class: 'row-actions' }, acts.map(a => rowAction(a, r, page))) : null))
                : [el('tr', {}, el('td', { class: 'empty', colspan: cols.length + (acts.length ? 1 : 0) },
                                   s.refresh ? 'Nothing listed yet. Press ' + words(s.refresh) + '.' : 'Nothing listed.'))]));
        });
        return el('section', { class: 'card' }, head,
                  el('div', { class: 'table-wrap' },
                     el('table', {}, el('thead', {}, el('tr', {}, cols.map(([, label]) => el('th', {}, label)),
                                                        acts.length ? el('th') : null)), body)));
    },

    form(s, page) {
        const fields = (s.fields || []).map(makeField);
        const basic = fields.filter(x => !x.f.advanced).map(x => x.row);
        const advanced = fields.filter(x => x.f.advanced).map(x => x.row);
        const save = el('button', { type: 'submit', class: 'btn-save' }, 'Save');
        const form = el('form', { class: 'card' }, s.title ? el('h2', {}, s.title) : null, basic,
                        advanced.length ? el('details', {}, el('summary', {}, 'Advanced'), advanced) : null, save,
                        actionRow(s.actions, page));

        /* The browser cannot point at an invalid field inside a closed <details>. */
        form.addEventListener('invalid', e => {
            const d = e.target.closest('details');
            if (d) {
                d.open = true;
            }
        }, true);
        form.addEventListener('submit', async e => {
            e.preventDefault();
            /* Changed fields, whole groups, and secrets only when typed. */
            const typed = x => x.edited && x.get() !== '';
            const send = new Set(fields.filter(x => (x.f.secret ? typed(x) : x.changed())));
            for (const x of [...send]) {
                fields.filter(y => x.f.group && y.f.group === x.f.group).forEach(y => send.add(y));
            }
            const body = {};
            for (const x of send) {
                if (!x.f.secret || typed(x)) {
                    body[x.f.key] = x.value();
                }
            }
            if (!Object.keys(body).length) {
                toast('Nothing changed');
                return;
            }
            fields.forEach(x => x.input.removeAttribute('aria-invalid'));
            save.disabled = true;
            try {
                await api('POST', page.mod.api, body);
                /* Sent values are the device's now; from here they follow it again. */
                send.forEach(x => (x.f.secret ? x.load('') : x.saved()));
                toast('Saved', 'success');
                await page.refresh();
            } catch (err) {
                const x = fields.find(y => y.f.key === err.key);
                if (x) {
                    x.input.setAttribute('aria-invalid', 'true');
                    const d = x.row.closest('details');
                    if (d) {
                        d.open = true;
                    }
                    x.focus();
                }
                if (!(err instanceof LoginNeeded)) {
                    toast((x ? x.f.label + ': ' : '') + err.message, 'error');
                }
            } finally {
                save.disabled = false;
            }
        });
        fields.forEach(x => {
            x.form = form;
            page.fields.push(x);
        });
        return form;
    },

    action(s, page) {
        return actionRow([s], page);
    },

    /* The element renders itself from the `api` attribute; the script is loaded once per page load. */
    custom(s, page) {
        const card = el('section', { class: 'card' }, s.title ? el('h2', {}, s.title) : null);
        if (!/^[a-z][a-z0-9._]*-[a-z0-9._-]*$/.test(s.tag || '') || typeof s.src !== 'string') {
            card.append(el('p', {}, 'This part cannot be shown.'));
            return card;
        }
        const x = document.createElement(s.tag);
        x.setAttribute('api', page.mod.api);
        /* The element changed the module's state (e.g. an upload): show the new values now. */
        x.addEventListener('refresh', () => page.refresh());
        card.append(x);
        /* Layout waits for this so the card has its height; a stalled script holds the page 3 s at most. */
        card.ready = Promise.race([loadScript(s.src).catch(e => card.replaceChildren(el('p', {}, e.message))),
                                   new Promise(ok => setTimeout(ok, 3000))]);
        return card;
    },
};

const scripts = new Map();
function loadScript(src) {
    if (!scripts.has(src)) {
        scripts.set(src, new Promise((ok, no) => {
            document.head.append(el('script', {
                type: 'module',
                src,
                onload: ok,
                onerror: () => {
                    scripts.delete(src);
                    no(new Error('Cannot load ' + src));
                },
            }));
        }));
    }
    return scripts.get(src);
}

/*
 * Wide screens get two columns. Each card goes to the shorter column once, so a card that grows
 * later (Advanced opened, list filled) never makes the others jump.
 */
let wide = null;
function layout(sections) {
    const two = wide.matches && sections.length > 1;
    const cols = two ? [el('div', { class: 'col' }), el('div', { class: 'col' })] : [$main];
    $main.replaceChildren(...(two ? cols : []));
    $main.classList.toggle('two', two);
    document.querySelector('.container').classList.toggle('wide', two);
    for (const x of sections) {
        (cols.length > 1 && cols[1].offsetHeight < cols[0].offsetHeight ? cols[1] : cols[0]).append(x);
    }
    parkFocus();
}

/*
 * iOS's captive-portal window moves the focus to the page's first text field whenever nothing has
 * it, so the keyboard keeps coming back. Holding the focus on #main leaves nothing to fill. Only
 * while this page has the focus: in a frame (the skin editor) it may belong to the page around it.
 */
function parkFocus() {
    if (document.hasFocus() && (!document.activeElement || document.activeElement === document.body)) {
        $main.focus({ preventScroll: true });
    }
}

class Page {
    constructor(mod) {
        this.mod = mod;
        this.values = {};
        this.updaters = [];
        this.fields = [];
        this.poll = 0;
        this.timer = 0;
        this.burstLeft = 0;
        this.burstDone = null;
        this.offline = false;
        this.alive = true;
        this.sections = [];
    }

    async load() {
        const [ui, values] = await Promise.all([api('GET', this.mod.api + '/ui'), api('GET', this.mod.api)]);
        if (!this.alive) {
            return;
        }
        if (!ui || ui.schema !== 1) {
            this.sections = [el('section', { class: 'card' }, el('p', {}, 'This page cannot be shown here.'),
                                this.mod.home ? el('p', {}, el('a', { href: this.mod.home }, 'Open ' + this.mod.title)) : null)];
            layout(this.sections);
            return;
        }
        this.sections = (ui.sections || []).filter(s => SECTIONS[s.type]).map(s => SECTIONS[s.type](s, this));
        await Promise.all(this.sections.map(x => x.ready));
        if (!this.alive) {
            return;
        }
        layout(this.sections);
        this.update(values);
        this.schedule();
    }

    /* Form fields follow the device unless the user has changed them. */
    update(values) {
        for (const x of this.fields) {
            if (!x.f.secret && x.f.key in values && !x.changed()) {
                x.load(values[x.f.key]);
            }
        }
        this.values = values;
        this.updaters.forEach(u => u(values));
    }

    async refresh() {
        try {
            this.update(await api('GET', this.mod.api));
            this.offline = false;
        } catch (e) {
            if (!this.offline) {
                fail(e);
            }
            this.offline = true;
        }
    }

    /* Polls at the status sections' rate; after an action once a second for a few seconds. */
    schedule() {
        clearTimeout(this.timer);
        const ms = this.burstLeft > 0 ? 1000 : this.poll;
        if (!this.alive || !ms) {
            return;
        }
        this.timer = setTimeout(async () => {
            const burst = this.burstLeft > 0;
            if (burst) {
                this.burstLeft--;
            }
            if (burst || !document.hidden) {
                await this.refresh();
            }
            /* Unreachable: each further poll would wait for the timeout and keep the button busy. */
            if (burst && this.offline) {
                this.burstLeft = 0;
            }
            if (this.burstLeft === 0 && this.burstDone) {
                this.burstDone();
                this.burstDone = null;
            }
            this.schedule();
        }, ms);
    }

    async action(key, button, body) {
        /* An icon button shows busy by being disabled only: its icon is its content. */
        const text = !button.classList.contains('btn-icon');
        const label = button.textContent;
        const done = () => {
            button.disabled = false;
            if (text) {
                button.textContent = label;
            }
            /* A button that follows the device takes its label from the values now. */
            this.updaters.forEach(u => u(this.values));
        };
        button.disabled = true;
        if (text) {
            button.textContent = label + '…';
        }
        try {
            const r = await api('POST', this.mod.api + '/' + encodeURIComponent(key), body);
            /* Values in the reply show the result at once, even if the device is gone right after. */
            if (r && r.values) {
                this.update(r.values);
                this.offline = false;
            }
        } catch (e) {
            fail(e);
            done();
            return;
        }
        if (this.burstDone) {
            this.burstDone();
        }
        this.burstLeft = 6;
        this.burstDone = done;
        this.schedule();
    }

    /* A picked list row fills its field and moves on to the next one (e.g. network, then password). */
    fill(key, value) {
        const i = this.fields.findIndex(x => x.f.key === key);
        if (i < 0) {
            return;
        }
        const x = this.fields[i];
        const next = this.fields[i + 1];
        x.set(value);
        x.edited = true;
        x.row.scrollIntoView({ block: 'center', behavior: 'smooth' });
        (next && next.form === x.form ? next : x).focus();
    }

    stop() {
        this.alive = false;
        clearTimeout(this.timer);
    }
}

/* One card per module with its `summary` status fields; polls at the fastest of their rates. */
class Overview extends Page {
    constructor(mods) {
        super({ title: 'Overview' });
        this.cards = mods.map(m => ({ m, rows: [] }));
    }

    async load() {
        const uis = await Promise.all(this.cards.map(c => api('GET', c.m.api + '/ui').catch(e => {
            if (e instanceof LoginNeeded) {
                throw e;
            }
            return null;
        })));
        if (!this.alive) {
            return;
        }
        this.sections = this.cards.map((c, i) => {
            const ui = uis[i];
            for (const s of (ui && ui.schema === 1 && ui.sections) || []) {
                if (s.type !== 'status') {
                    continue;
                }
                (s.fields || []).filter(f => f.summary).forEach(f => c.rows.push([f, el('dd')]));
                if (s.poll > 0 && s.fields.some(f => f.summary)) {
                    this.poll = this.poll ? Math.min(this.poll, s.poll) : s.poll;
                }
            }
            /* The title's link covers the whole card (CSS): one button per card crowded the page. */
            return el('section', { class: 'card card-link' },
                      el('h2', {}, el('a', { href: '#/' + c.m.id }, c.m.title)),
                      c.rows.length ? el('dl', { class: 'status' }, c.rows.map(([f, dd]) => [el('dt', {}, f.label), dd])) : null);
        });
        layout(this.sections);
        await this.refresh();
        this.schedule();
    }

    async refresh() {
        const errors = await Promise.all(this.cards.filter(c => c.rows.length).map(async c => {
            try {
                const v = await api('GET', c.m.api);
                c.rows.forEach(([f, dd]) => showValue(dd, f, v[f.key]));
                return null;
            } catch (e) {
                return e;
            }
        }));
        const e = errors.find(x => x);
        if (e && !this.offline) {
            fail(e);
        }
        this.offline = !!e;
    }
}

/* The login password; the current one is asked whenever one exists. */
class PasswordPage extends Page {
    constructor() {
        super({ title: 'Password' });
    }

    async load() {
        const field = (key, label, autocomplete) => {
            const x = makeField({ key, label, widget: 'password', maxlength: 64 });
            Object.assign(x.input, { required: true, placeholder: '', autocomplete });
            return x;
        };
        const cur = info.password ? field('current', 'Current password', 'current-password') : null;
        const next = field('new', 'New password', 'new-password');
        const again = field('again', 'New password again', 'new-password');
        const fields = [cur, next, again].filter(Boolean);
        const save = el('button', { type: 'submit', class: 'btn-save' }, 'Change password');
        const form = el('form', { class: 'card' }, fields.map(x => x.row), save);

        Object.assign(next.input, { minLength: 8, pattern: '[ -~]{8,64}' });
        next.row.append(el('p', { class: 'hint' }, '8 to 64 characters: letters, digits, spaces and symbols.'));
        again.input.addEventListener('input', () => again.input.setCustomValidity(''));
        form.addEventListener('submit', async e => {
            e.preventDefault();
            if (again.input.value !== next.input.value) {
                again.input.setCustomValidity('The new passwords differ.');
                again.input.reportValidity();
                return;
            }
            fields.forEach(x => x.input.removeAttribute('aria-invalid'));
            save.disabled = true;
            try {
                await api('POST', '/api/web/password',
                          cur ? { current: cur.input.value, new: next.input.value } : { new: next.input.value });
                info.password = true;
                toast('Password changed', 'success');
                if (this.alive) {
                    show('password');
                }
            } catch (err) {
                const x = { current: cur, new: next }[err.key];
                if (x) {
                    x.input.setAttribute('aria-invalid', 'true');
                    x.input.select();
                    x.focus();
                }
                fail(err);
            } finally {
                save.disabled = false;
            }
        });
        this.sections = [form];
        layout(this.sections);
    }
}

/*
 * '#/<id>' is a module, '#/' the overview (several modules only), '#/password' the password page,
 * no hash the home: WEB_APP_HOME, else the overview or the only module. An unknown id falls back
 * to the home.
 */
let shown = null;
let backInShell = false;

function route() {
    const multi = info.modules.length > 1;
    const home = info.home || (multi ? '' : info.modules[0].id);
    let id = location.hash.startsWith('#/') ? location.hash.slice(2) : home;
    if (id !== 'password' && (id === '' ? !multi : !info.modules.some(m => m.id === id))) {
        id = home;
    }
    /* Pages outside the navigation get a back arrow: to the page before, or home when opened directly. */
    const inNav = id === home || id === '' || info.modules.some(m => m.id === id);
    if (!inNav && shown !== id) {
        backInShell = shown !== null;
    }
    document.getElementById('back').hidden = inNav;
    shown = id;
    show(id);
}

function back() {
    if (backInShell) {
        history.back();
    } else {
        location.replace('#');
    }
}

async function show(id) {
    const mod = info.modules.find(m => m.id === id);
    const title = id === 'password' ? 'Password' : mod ? mod.title : 'Overview';
    if (current) {
        current.stop();
    }
    document.getElementById('title').textContent = title;
    document.title = title + ' - ' + info.title;
    markNav(id);
    $main.replaceChildren();
    current = id === 'password' ? new PasswordPage() : mod ? new Page(mod) : new Overview(info.modules);
    try {
        await current.load();
    } catch (e) {
        fail(e);
    }
}

/* Phones: bottom tabs, beyond 5 the first 4 and "More". Wide screens: a sidebar with all. */
function buildNav() {
    const nav = document.getElementById('nav');
    const items = [{ id: '', title: 'Overview', icon: 'overview' }, ...info.modules];
    const links = items.map(m => el('a', { href: '#/' + m.id, 'data-id': m.id }, navIcon(m), el('span', {}, m.title)));
    const close = () => nav.classList.remove('open');

    if (links.length > 5) {
        const more = el('button', { type: 'button', class: 'more', 'aria-expanded': 'false' }, icon('more'), el('span', {}, 'More'));
        more.addEventListener('click', e => {
            e.stopPropagation();
            more.setAttribute('aria-expanded', String(nav.classList.toggle('open')));
        });
        nav.append(...links.slice(0, 4), el('div', { class: 'more-panel' }, links.slice(4)), more);
        document.addEventListener('click', () => {
            close();
            more.setAttribute('aria-expanded', 'false');
        });
    } else {
        nav.append(...links);
    }
    nav.hidden = false;
    document.body.classList.add('has-nav');
}

function markNav(id) {
    const nav = document.getElementById('nav');
    let inPanel = false;
    for (const a of nav.querySelectorAll('a')) {
        const on = a.dataset.id === id;
        a.toggleAttribute('aria-current', on);
        inPanel = inPanel || (on && !!a.closest('.more-panel'));
    }
    const more = nav.querySelector('.more');
    if (more) {
        more.classList.toggle('active', inPanel);
    }
}

async function boot() {
    document.getElementById('logout').addEventListener('click', async () => {
        try {
            await fetch('/logout', { method: 'POST' });
        } catch (e) {
            /* Going to the login page anyway. */
        }
        location.href = '/login';
    });
    document.addEventListener('visibilitychange', () => {
        if (!document.hidden && current) {
            current.refresh();
        }
    });
    try {
        info = await api('GET', '/api/modules');
    } catch (e) {
        fail(e);
        return;
    }
    const product = document.getElementById('product');
    product.textContent = info.title;
    /* The product name leads to the overview when there is one; WEB_APP_HOME only picks where a
     * visit without a hash lands (e.g. the setup page for a captive-portal window). */
    product.href = info.modules.length > 1 ? '#/' : '#';
    document.title = info.title;
    if (!info.modules.length) {
        $main.append(el('section', { class: 'card' }, el('p', {}, 'No module has been added.')));
        return;
    }
    const multi = info.modules.length > 1;
    if (multi) {
        buildNav();
    }
    wide = matchMedia(multi ? '(min-width: 1100px)' : '(min-width: 900px)');
    wide.addEventListener('change', () => current && layout(current.sections));
    window.addEventListener('hashchange', route);
    document.addEventListener('focusout', e => e.relatedTarget || setTimeout(parkFocus));
    document.getElementById('back').addEventListener('click', back);
    route();
}

boot();
