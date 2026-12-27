import { Buffer } from 'buffer/';

const origToString = Buffer.prototype.toString;
Buffer.prototype.toString = function (encoding, ...args) {
  if (encoding === 'base64url') {
    return origToString
      .call(this, 'base64', ...args)
      .replace(/\+/g, '-')
      .replace(/\//g, '_')
      .replace(/=+$/, '');
  }
  return origToString.call(this, encoding, ...args);
};

globalThis.Buffer = Buffer;

if (typeof globalThis.process === 'undefined') {
  globalThis.process = { env: {}, platform: 'linux', arch: 'x64', versions: { node: '22.0.0' } };
}

if (typeof globalThis.console === 'undefined') {
  globalThis.console = {};
}
for (const level of ['log', 'info', 'warn', 'error', 'debug']) {
  if (typeof globalThis.console[level] !== 'function') {
    globalThis.console[level] = (...args) => {
      try {
        if (globalThis.Native && typeof globalThis.Native.log === 'function') {
          globalThis.Native.log(level, args.map(a => (typeof a === 'string' ? a : JSON.stringify(a))).join(' '));
        }
      } catch (_) {}
    };
  }
}

// TextEncoder / TextDecoder (UTF-8)
if (typeof globalThis.TextEncoder === 'undefined') {
  globalThis.TextEncoder = class TextEncoder {
    encode(str = '') {
      const b = Buffer.from(String(str), 'utf8');
      return new Uint8Array(b.buffer, b.byteOffset, b.byteLength);
    }
  };
}
if (typeof globalThis.TextDecoder === 'undefined') {
  globalThis.TextDecoder = class TextDecoder {
    decode(buf) {
      if (!buf) return '';
      return Buffer.from(buf).toString('utf8');
    }
  };
}

// Minimal WHATWG URLSearchParams & URL for QuickJS
if (typeof globalThis.URLSearchParams === 'undefined') {
  class URLSearchParams {
    constructor(init = '') {
      this._entries = [];
      if (typeof init === 'string') {
        const s = init.startsWith('?') ? init.slice(1) : init;
        if (s) {
          for (const part of s.split('&')) {
            if (!part) continue;
            const eq = part.indexOf('=');
            const k = eq < 0 ? part : part.slice(0, eq);
            const v = eq < 0 ? '' : part.slice(eq + 1);
            this._entries.push([
              decodeURIComponent(k.replace(/\+/g, ' ')),
              decodeURIComponent(v.replace(/\+/g, ' ')),
            ]);
          }
        }
      } else if (init instanceof URLSearchParams) {
        for (const [k, v] of init._entries) this._entries.push([k, v]);
      } else if (Array.isArray(init)) {
        for (const [k, v] of init) this._entries.push([String(k), String(v)]);
      } else if (init && typeof init === 'object') {
        for (const [k, v] of Object.entries(init)) this._entries.push([String(k), String(v)]);
      }
    }
    append(k, v) { this._entries.push([String(k), String(v)]); }
    set(k, v) {
      const key = String(k), val = String(v);
      let found = false;
      this._entries = this._entries.filter(([ek]) => {
        if (ek !== key) return true;
        if (!found) { found = true; return true; }
        return false;
      });
      if (found) {
        for (const pair of this._entries) if (pair[0] === key) { pair[1] = val; break; }
      } else {
        this._entries.push([key, val]);
      }
    }
    delete(k) { const key = String(k); this._entries = this._entries.filter(([ek]) => ek !== key); }
    get(k) { const key = String(k); const f = this._entries.find(([ek]) => ek === key); return f ? f[1] : null; }
    getAll(k) { const key = String(k); return this._entries.filter(([ek]) => ek === key).map(([, v]) => v); }
    has(k) { return this.get(k) !== null; }
    entries() { return this._entries[Symbol.iterator](); }
    keys() { return this._entries.map(([k]) => k)[Symbol.iterator](); }
    values() { return this._entries.map(([, v]) => v)[Symbol.iterator](); }
    forEach(cb, thisArg) { for (const [k, v] of this._entries) cb.call(thisArg, v, k, this); }
    [Symbol.iterator]() { return this.entries(); }
    toString() {
      const enc = s => encodeURIComponent(s).replace(/%20/g, '+');
      return this._entries.map(([k, v]) => `${enc(k)}=${enc(v)}`).join('&');
    }
  }
  globalThis.URLSearchParams = URLSearchParams;
}

if (typeof globalThis.URL === 'undefined') {
  class URL {
    constructor(input, base) {
      let raw = String(input);
      if (base !== undefined) {
        const b = base instanceof URL ? base : new URL(String(base));
        if (!/^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(raw)) {
          if (raw.startsWith('//')) {
            raw = `${b.protocol}${raw}`;
          } else if (raw.startsWith('/')) {
            raw = `${b.origin}${raw}`;
          } else if (raw.startsWith('?')) {
            raw = `${b.origin}${b.pathname}${raw}`;
          } else if (raw.startsWith('#')) {
            raw = `${b.origin}${b.pathname}${b.search}${raw}`;
          } else {
            const dir = b.pathname.replace(/[^/]*$/, '');
            raw = `${b.origin}${dir}${raw}`;
          }
        }
      }
      const m = /^([a-zA-Z][a-zA-Z0-9+.-]*:)\/\/(?:([^:@/?#]*)(?::([^@/?#]*))?@)?(\[[^\]]+\]|[^:/?#]+)(?::(\d+))?([^?#]*)(\?[^#]*)?(#.*)?$/.exec(raw);
      if (!m) throw new TypeError(`Invalid URL: ${raw}`);
      this.protocol = m[1].toLowerCase();
      this.username = m[2] ? decodeURIComponent(m[2]) : '';
      this.password = m[3] ? decodeURIComponent(m[3]) : '';
      this.hostname = m[4].toLowerCase();
      const defaultPort = this.protocol === 'https:' ? '443' : this.protocol === 'http:' ? '80' : '';
      this.port = m[5] && m[5] !== defaultPort ? m[5] : '';
      this.pathname = this._normalizePath(m[6] || '/');
      this.hash = m[8] || '';
      this._searchParams = new globalThis.URLSearchParams(m[7] || '');
    }
    _normalizePath(p) {
      if (!p) return '/';
      const segs = [];
      for (const s of p.split('/')) {
        if (s === '' || s === '.') continue;
        if (s === '..') segs.pop();
        else segs.push(s);
      }
      return '/' + segs.join('/') + (p.endsWith('/') && segs.length ? '/' : '');
    }
    get host() { return this.port ? `${this.hostname}:${this.port}` : this.hostname; }
    get origin() { return `${this.protocol}//${this.host}`; }
    get search() { const s = this._searchParams.toString(); return s ? `?${s}` : ''; }
    set search(v) { this._searchParams = new globalThis.URLSearchParams(String(v || '')); }
    get searchParams() { return this._searchParams; }
    get href() {
      const auth = this.username ? (this.password ? `${encodeURIComponent(this.username)}:${encodeURIComponent(this.password)}@` : `${encodeURIComponent(this.username)}@`) : '';
      return `${this.protocol}//${auth}${this.host}${this.pathname}${this.search}${this.hash}`;
    }
    toString() { return this.href; }
    toJSON() { return this.href; }
  }
  globalThis.URL = URL;
}

// AbortSignal / AbortController
if (typeof globalThis.AbortController === 'undefined') {
  class AbortSignal {
    constructor() {
      this.aborted = false;
      this.reason = undefined;
      this._listeners = new Set();
    }
    addEventListener(type, fn, opts) {
      if (type !== 'abort' || typeof fn !== 'function') return;
      if (this.aborted) return;
      const entry = { fn, once: Boolean(opts && opts.once) };
      this._listeners.add(entry);
    }
    removeEventListener(type, fn) {
      if (type !== 'abort') return;
      for (const entry of this._listeners) {
        if (entry.fn === fn) this._listeners.delete(entry);
      }
    }
    throwIfAborted() {
      if (this.aborted) throw this.reason;
    }
    _abort(reason) {
      if (this.aborted) return;
      this.aborted = true;
      this.reason = reason !== undefined ? reason : Object.assign(new Error('The operation was aborted'), { name: 'AbortError' });
      for (const entry of [...this._listeners]) {
        if (entry.once) this._listeners.delete(entry);
        try { entry.fn({ type: 'abort', target: this }); } catch (_) {}
      }
    }
    static timeout(ms) {
      const c = new AbortController();
      setTimeout(() => c.abort(Object.assign(new Error('The operation timed out'), { name: 'TimeoutError' })), ms);
      return c.signal;
    }
    static any(signals) {
      const c = new AbortController();
      for (const s of signals || []) {
        if (!s) continue;
        if (s.aborted) { c.abort(s.reason); return c.signal; }
        s.addEventListener('abort', () => c.abort(s.reason), { once: true });
      }
      return c.signal;
    }
  }
  class AbortController {
    constructor() { this.signal = new AbortSignal(); }
    abort(reason) { this.signal._abort(reason); }
  }
  globalThis.AbortSignal = AbortSignal;
  globalThis.AbortController = AbortController;
}

// Timers backed by native host tick queue
if (typeof globalThis.setTimeout === 'undefined') {
  let nextTimerId = 1;
  const timers = new Map();
  globalThis.__hg_timers = timers;
  globalThis.setTimeout = (fn, ms = 0, ...args) => {
    const id = nextTimerId++;
    const due = Date.now() + Math.max(0, Number(ms) || 0);
    timers.set(id, { fn, args, due });
    return id;
  };
  globalThis.clearTimeout = id => { timers.delete(id); };
  globalThis.__hg_pollTimers = () => {
    const now = Date.now();
    let ran = 0;
    let nextDue = -1;
    for (const [id, t] of [...timers.entries()]) {
      if (t.due <= now) {
        timers.delete(id);
        ran++;
        t.fn(...t.args);
      } else if (nextDue < 0 || t.due < nextDue) {
        nextDue = t.due;
      }
    }
    return nextDue < 0 ? -1 : Math.max(0, nextDue - Date.now());
  };
}

export { Buffer };
