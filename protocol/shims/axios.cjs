const { Buffer } = require('buffer/');

function buildUrlWithParams(rawUrl, params) {
  if (!params || typeof params !== 'object') return rawUrl;
  const u = new URL(rawUrl);
  for (const [k, v] of Object.entries(params)) {
    if (v === undefined || v === null) continue;
    u.searchParams.set(k, String(v));
  }
  return u.href;
}

function normalizeBody(data, headers) {
  if (data == null) return null;
  if (Buffer.isBuffer(data)) return data.toString('base64');
  if (data instanceof Uint8Array || ArrayBuffer.isView(data)) {
    return Buffer.from(data.buffer, data.byteOffset, data.byteLength).toString('base64');
  }
  if (typeof data === 'string') return Buffer.from(data, 'utf8').toString('base64');
  const hasCt = Object.keys(headers).some(k => k.toLowerCase() === 'content-type');
  if (!hasCt) headers['Content-Type'] = 'application/json; charset=utf-8';
  return Buffer.from(JSON.stringify(data), 'utf8').toString('base64');
}

async function axios(config, maybeConfig) {
  let opts = typeof config === 'string' ? { ...(maybeConfig || {}), url: config } : { ...(config || {}) };
  if (opts.signal?.aborted) {
    throw Object.assign(new Error('canceled'), { code: 'ERR_CANCELED', name: 'CanceledError' });
  }
  const method = String(opts.method || 'GET').toUpperCase();
  const headers = {};
  if (opts.headers && typeof opts.headers === 'object') {
    for (const [k, v] of Object.entries(opts.headers)) {
      if (v !== undefined && v !== null) headers[k] = String(v);
    }
  }
  let url = buildUrlWithParams(opts.url, opts.params);
  const bodyB64 = normalizeBody(opts.data, headers);
  const timeout = Math.max(500, Math.min(30000, Number(opts.timeout) || 15000));
  const maxRedirects = opts.maxRedirects === undefined ? 5 : Number(opts.maxRedirects);

  let resp = null;
  for (let hop = 0; hop <= Math.max(0, maxRedirects); hop++) {
    if (opts.signal?.aborted) {
      throw Object.assign(new Error('canceled'), { code: 'ERR_CANCELED', name: 'CanceledError' });
    }
    const raw = Native.httpRequest(JSON.stringify({
      url,
      method,
      headers,
      bodyB64,
      timeoutMs: timeout,
      binary: opts.responseType === 'arraybuffer',
    }));
    const parsed = JSON.parse(raw);
    if (parsed.error) {
      throw Object.assign(new Error(parsed.error), {
        code: parsed.code || 'ERR_NETWORK',
        config: opts,
      });
    }
    const status = Number(parsed.status) || 0;
    const respHeaders = parsed.headers || {};
    if ([301, 302, 303, 307, 308].includes(status) && respHeaders.location && hop < maxRedirects) {
      const nextUrl = new URL(respHeaders.location, url).href;
      if (typeof opts.beforeRedirect === 'function') {
        opts.beforeRedirect({ href: nextUrl }, { headers: respHeaders, statusCode: status }, { url });
      }
      url = nextUrl;
      continue;
    }

    let data;
    if (opts.responseType === 'arraybuffer') {
      const buf = Buffer.from(parsed.bodyB64 || '', 'base64');
      data = buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.byteLength);
    } else if (opts.responseType === 'text') {
      data = parsed.bodyText ?? '';
    } else {
      const text = parsed.bodyText ?? '';
      if (typeof opts.transformResponse === 'function') {
        data = opts.transformResponse(text);
      } else if (Array.isArray(opts.transformResponse) && opts.transformResponse.length) {
        data = opts.transformResponse.reduce((acc, fn) => (typeof fn === 'function' ? fn(acc) : acc), text);
      } else {
        try {
          data = JSON.parse(text);
        } catch (_) {
          data = text;
        }
      }
    }

    resp = { status, statusText: parsed.statusText || '', headers: respHeaders, data, config: opts };
    const ok = typeof opts.validateStatus === 'function' ? opts.validateStatus(status) : (status >= 200 && status < 300);
    if (!ok) {
      throw Object.assign(new Error(`Request failed with status code ${status}`), {
        code: status >= 500 ? 'ERR_BAD_RESPONSE' : 'ERR_BAD_REQUEST',
        response: resp,
        config: opts,
      });
    }
    return resp;
  }
  throw Object.assign(new Error('Too many redirects'), { code: 'ERR_TOO_MANY_REDIRECTS', config: opts });
}

axios.get = (url, opts) => axios({ ...(opts || {}), method: 'GET', url });
axios.post = (url, data, opts) => axios({ ...(opts || {}), method: 'POST', url, data });
axios.head = (url, opts) => axios({ ...(opts || {}), method: 'HEAD', url });
axios.request = opts => axios(opts);
axios.isCancel = err => Boolean(err && (err.code === 'ERR_CANCELED' || err.name === 'CanceledError' || err.name === 'AbortError'));
axios.create = defaults => {
  const inst = (cfg, maybeCfg) => {
    const o = typeof cfg === 'string' ? { ...(maybeCfg || {}), url: cfg } : { ...(cfg || {}) };
    return axios({
      ...(defaults || {}),
      ...o,
      headers: { ...((defaults && defaults.headers) || {}), ...(o.headers || {}) },
    });
  };
  inst.get = (url, o) => inst({ ...(o || {}), method: 'GET', url });
  inst.post = (url, data, o) => inst({ ...(o || {}), method: 'POST', url, data });
  inst.head = (url, o) => inst({ ...(o || {}), method: 'HEAD', url });
  inst.isCancel = axios.isCancel;
  return inst;
};

module.exports = axios;
module.exports.default = axios;
