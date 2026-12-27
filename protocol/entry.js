// Tesla MCU2 Native Hongguo Protocol Entry (runs inside embedded QuickJS-NG)
// Reuses upstream jackotom/hongguo-drama protocol modules (GPL-3.0).
import './shims/globals.js';
import { browseList as webCatalog } from './upstream/catalog.js';
import { browseList as appCatalog } from './upstream/hongguo-app-catalog.js';
import { searchApp } from './upstream/hongguo-app-search.js';
import {
  fetchAppPlayUrl,
  fetchAppEpisodeList,
  resetPlaybackState,
  signedAccountRequest,
  requestJson,
  preserveLargeJsonIntegers,
} from './upstream/app-source.js';
import { getPlaybackDevice } from './upstream/playback-device.js';
import { normalizeCoverUrl } from './upstream/cover-url.js';
import axios from 'axios';

const SITE = 'https://hongguoduanju.com';
const WEB_UA = 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/122.0.0.0 Safari/537.36';
const WEB_QUERY = {
  aid: '513755',
  passport_jssdk_version: '3.4.10',
  passport_jssdk_type: 'normal',
  account_sdk_source: 'web',
  is_from_ttaccountsdk: '1',
  language: 'zh',
};
const ACCOUNT_READ_HOSTS = [
  'api5-normal-sinfonlinea.fqnovel.com',
  'api5-normal-sinfonlineb.fqnovel.com',
  'api5-normal-sinfonlinec.fqnovel.com',
];
let accountSession = null; // { cookie, profile: { id, nickname, avatar } }
let accountQr = null;
let accountIdentityPromise = null;
let playDebugSeq = 0;
const playDebugActive = new Map();

globalThis.__hg_debugState = () => {
  const active = [...playDebugActive.values()].map(item => ({
    ...item,
    ageMs: Math.max(0, Date.now() - item.since),
  }));
  let timers = [];
  try {
    if (globalThis.__hg_timers) {
      timers = [...globalThis.__hg_timers.values()]
        .map(t => Math.max(0, t.due - Date.now()))
        .sort((a, b) => a - b)
        .slice(0, 12);
    }
  } catch (_) {}
  return JSON.stringify({ active, timerCount: timers.length, timers });
};

try {
  if (globalThis.Native && typeof Native.accountLoad === 'function') {
    const raw = String(Native.accountLoad() || '');
    if (raw) {
      const saved = JSON.parse(raw);
      if (saved && typeof saved.cookie === 'string' && saved.profile && /^\d{1,30}$/.test(String(saved.profile.id || ''))) {
        accountSession = {
          cookie: saved.cookie,
          profile: {
            id: String(saved.profile.id),
            nickname: String(saved.profile.nickname || '红果用户'),
            avatar: normalizeCoverUrl(saved.profile.avatar || ''),
          },
        };
      }
    }
  }
} catch (_) {
  accountSession = null;
}

class CookieJar {
  constructor(header = '') {
    this.values = new Map();
    this.absorbHeader(header);
  }
  absorbHeader(header) {
    for (const pair of String(header || '').split(';')) {
      const at = pair.indexOf('=');
      if (at > 0) this.values.set(pair.slice(0, at).trim(), pair.slice(at + 1).trim());
    }
  }
  absorb(headers) {
    const raw = headers?.['set-cookie'] ?? headers?.['Set-Cookie'];
    const lines = Array.isArray(raw) ? raw : (raw ? String(raw).split(/\r?\n/) : []);
    for (const line of lines) {
      const pair = String(line).split(';', 1)[0];
      const at = pair.indexOf('=');
      if (at > 0) this.values.set(pair.slice(0, at).trim(), pair.slice(at + 1).trim());
    }
  }
  header() {
    return [...this.values]
      .filter(([name, value]) => name && value)
      .map(([name, value]) => `${name}=${value}`)
      .join('; ');
  }
  hasSession() {
    return this.values.has('sessionid') || this.values.has('sessionid_ss');
  }
}

function accountProfilePublic() {
  return {
    success: true,
    signedIn: Boolean(accountSession?.profile),
    account: accountSession?.profile ? { ...accountSession.profile } : null,
  };
}

function persistAccountSession() {
  try {
    if (accountSession) {
      globalThis.Native?.accountSave?.(JSON.stringify(accountSession));
    } else {
      globalThis.Native?.accountClear?.();
    }
  } catch (_) {}
}

function accountResponseData(payload, allowEmpty = false) {
  if (!payload || typeof payload !== 'object') throw new Error('红果账号接口返回格式异常');
  const code = payload.code ?? payload.status_code;
  const message = String(payload.message || payload.msg || '').trim();
  if ((code !== undefined && code !== null && Number(code) !== 0)
      || (message && message.toLowerCase() !== 'success' && message !== '操作成功')) {
    throw Object.assign(new Error(message && message.toLowerCase() !== 'success' ? message : `红果账号接口返回错误（${code}）`), {
      businessCode: code,
    });
  }
  if (payload.data === null || payload.data === undefined) {
    if (allowEmpty) return null;
    throw new Error('红果账号接口返回内容为空');
  }
  if (typeof payload.data !== 'object') throw new Error('红果账号接口返回格式异常');
  return payload.data;
}

function parsePassportProfile(payload) {
  const data = accountResponseData(payload);
  const id = String(data.user_id_str || data.user_id || '').trim();
  if (!/^\d{1,30}$/.test(id) || !/[1-9]/.test(id)) throw new Error('登录态未通过红果账号验证，请重新扫码');
  return {
    id,
    nickname: String(data.screen_name || data.name || data.username || '红果用户').trim() || '红果用户',
    avatar: normalizeCoverUrl(data.avatar_url || data.avatar_thumb || data.avatar || ''),
  };
}

async function webRequest(url, options = {}) {
  const response = await axios({
    url,
    method: options.method || 'GET',
    headers: options.headers || {},
    timeout: options.timeout || 12000,
    maxRedirects: 0,
    responseType: 'text',
    transformResponse: [data => data],
    maxContentLength: 2 * 1024 * 1024,
    validateStatus: () => true,
  });
  return {
    status: Number(response.status) || 0,
    headers: response.headers || {},
    data: response.data || '',
  };
}

async function webJson(pathname, params = {}, jar = new CookieJar(), referer = `${SITE}/`) {
  const url = new URL(pathname, SITE);
  for (const [name, value] of Object.entries({ ...WEB_QUERY, ...params })) url.searchParams.set(name, String(value));
  const cookie = jar.header();
  const response = await webRequest(url.href, {
    headers: {
      'User-Agent': WEB_UA,
      Referer: referer,
      Origin: SITE,
      Accept: 'application/json, text/javascript',
      ...(cookie ? { Cookie: cookie } : {}),
    },
  });
  if (response.status !== 200) throw new Error(`红果网页登录请求失败（HTTP ${response.status || '未知'}）`);
  jar.absorb(response.headers);
  let payload;
  try {
    payload = JSON.parse(preserveLargeJsonIntegers(String(response.data || ''), ['user_id']));
  } catch (_) {
    throw new Error('红果网页登录响应格式异常');
  }
  return payload;
}

async function verifyAccountCookie(cookie) {
  const jar = new CookieJar(cookie);
  const payload = await webJson('/passport/account/info/v2/', {}, jar);
  return { profile: parsePassportProfile(payload), jar };
}

async function ensureAccountIdentity() {
  if (!accountIdentityPromise) {
    accountIdentityPromise = getPlaybackDevice(requestJson).catch(error => {
      accountIdentityPromise = null;
      throw error;
    });
  }
  return accountIdentityPromise;
}

async function accountApi(apiPath, params = {}, { payload = undefined, host = ACCOUNT_READ_HOSTS[0], deadline = Date.now() + 12000 } = {}) {
  if (!accountSession) throw Object.assign(new Error('请先登录红果账号'), { signedOut: true });
  const identity = await ensureAccountIdentity();
  const signed = signedAccountRequest(apiPath, params, identity, {
    host,
    ...(payload !== undefined ? { payload } : {}),
  });
  const csrf = /(?:^|;\s*)passport_csrf_token=([^;\s]+)/.exec(accountSession.cookie)?.[1] || '';
  const headers = {
    ...signed.headers,
    Cookie: accountSession.cookie,
    ...(csrf ? { 'x-tt-passport-csrf-token': csrf } : {}),
  };
  return requestJson(signed.url, {
    method: payload !== undefined ? 'POST' : 'GET',
    headers,
    ...(payload !== undefined ? { data: signed.body } : {}),
    preserveLargeIntegerFields: ['vid', 'video_id', 'item_id', 'series_id', 'book_id', 'series_id_str', 'book_id_str'],
  }, deadline);
}

function parseWebsiteFavorites(payload) {
  const data = accountResponseData(payload, true);
  if (!data) return [];
  const rows = data.video_shelf_info == null ? [] : data.video_shelf_info;
  if (!Array.isArray(rows)) throw new Error('红果收藏数据格式异常');
  const results = [];
  for (const row of rows) {
    const video = row?.video_data && typeof row.video_data === 'object' ? row.video_data : row;
    const sid = String(video?.series_id || row?.series_id || row?.book_id || '').trim();
    const title = String(row?.series_title || video?.title || row?.book_name || '').trim();
    if (!/^\d{1,30}$/.test(sid) || !title) continue;
    const cover = normalizeCoverUrl(row?.series_cover_url || video?.cover || video?.cover_url || row?.thumb_url || '');
    results.push({ series_id: sid, title, cover, episode_count: Number(video?.episode_cnt || video?.episode_count || row?.episode_cnt || 0) || 0 });
  }
  return results;
}

function parseWebsiteHistory(payload) {
  const data = accountResponseData(payload);
  const rows = Array.isArray(data.data_list) ? data.data_list : [];
  const results = [];
  for (const row of rows) {
    if (row?.is_delete === true || row?.is_delete === 1 || row?.is_deleted === true || row?.is_deleted === 1) continue;
    const sid = String(row?.book_id_str || row?.book_id || row?.series_id || '').trim();
    const title = String(row?.series_title || row?.book_name || '').trim();
    if (!/^\d{1,30}$/.test(sid)) continue;
    const stamp = Number(row?.read_timestamp_ms || row?.last_watch_time || 0);
    const pos = Math.max(0, Number(row?.current_play_position ?? row?.current_play_time ?? 0) / 1000);
    const dur = Math.max(0, Number(row?.duration ?? row?.current_total_time ?? 0) / 1000);
    results.push({
      series_id: sid,
      title: title || `剧集 ${sid}`,
      cover: normalizeCoverUrl(row?.series_cover_url || row?.thumb_url || row?.cover || ''),
      episode_id: String(row?.vid || row?.item_id || '').trim(),
      episode_index: Math.max(1, Number(row?.vid_index || 1)),
      total_episodes: Math.max(0, Number(row?.episode_cnt || row?.episode_count || 0)),
      position_sec: pos,
      duration_sec: dur,
      updated_at: stamp > 0 && stamp < 10_000_000_000 ? stamp * 1000 : stamp,
    });
  }
  results.sort((a, b) => (b.updated_at || 0) - (a.updated_at || 0));
  return results.map(({ updated_at, ...rest }) => rest);
}

async function finishWebRedirect(value, jar) {
  let url = new URL(value, SITE);
  for (let count = 0; count < 5; count++) {
    if (url.protocol !== 'https:' || !(url.hostname === 'hongguoduanju.com' || url.hostname.endsWith('.hongguoduanju.com'))) {
      throw new Error('登录确认跳转到了不支持的站点');
    }
    const response = await webRequest(url.href, {
      method: 'GET',
      headers: { 'User-Agent': WEB_UA, Referer: `${SITE}/`, Cookie: jar.header() },
    });
    jar.absorb(response.headers);
    if ([301, 302, 303, 307, 308].includes(response.status) && response.headers?.location) {
      url = new URL(response.headers.location, url);
      continue;
    }
    if (response.status !== 200) throw new Error(`登录确认失败（HTTP ${response.status}）`);
    return;
  }
  throw new Error('登录确认跳转次数过多');
}

function readRouterData(html) {
  const match = String(html).match(/(?:window\.)?_ROUTER_DATA\s*=\s*(\{)/);
  if (!match) throw new Error('官网未返回剧集数据');
  const start = match.index + match[0].length - 1;
  let depth = 0, quoted = false, escaped = false;
  for (let i = start; i < html.length; i++) {
    const ch = html[i];
    if (quoted) {
      if (escaped) escaped = false;
      else if (ch === '\\') escaped = true;
      else if (ch === '"') quoted = false;
    } else if (ch === '"') quoted = true;
    else if (ch === '{') depth++;
    else if (ch === '}' && --depth === 0) return JSON.parse(html.slice(start, i + 1));
  }
  throw new Error('官网剧集数据不完整');
}

async function fetchWebsite(path) {
  const resp = await axios.get(`${SITE}${path}`, {
    headers: { 'User-Agent': WEB_UA, Referer: `${SITE}/`, Accept: 'text/html,*/*' },
    responseType: 'text',
    timeout: 12000,
  });
  return String(resp.data || '');
}

function parseWebsiteDetail(html, sid) {
  const loader = readRouterData(html).loaderData || {};
  const data = loader['player_(series_id)/(vid)/page'] || loader['player_(series_id)/page']
    || Object.values(loader).find(v => v && v.seriesDetail && String(v.seriesDetail.series_id) === sid);
  if (!data || !data.seriesDetail) throw new Error('官网剧集详情无效');
  const d = data.seriesDetail;
  const vids = Array.isArray(d.vid_list) ? d.vid_list : [];
  if (!vids.length) throw new Error('未找到分集列表');
  return {
    series_id: sid,
    series_title: String(d.series_name || '未命名短剧'),
    cover: normalizeCoverUrl(d.series_cover || ''),
    description: String(d.series_intro || ''),
    total: vids.length,
    episodes: vids.map((id, i) => ({ vid: String(id), index: i + 1, title: `第${i + 1}集` })),
  };
}

function parseWebsitePublicPlay(html, sid, vid) {
  const loader = readRouterData(html).loaderData || {};
  const data = loader['player_(series_id)/(vid)/page'] || loader['player_(series_id)/page'];
  if (!data || data.protectedPlayback === true) return null;
  for (const m of html.matchAll(/<script\b([^>]*)>([\s\S]*?)<\/script\s*>/gi)) {
    if (!/\btype\s*=\s*["']application\/ld\+json["']/i.test(m[1])) continue;
    try {
      const obj = JSON.parse(m[2]);
      if (obj && obj['@type'] === 'VideoObject' && typeof obj.contentUrl === 'string' && obj.contentUrl.startsWith('https://')) {
        return { url: obj.contentUrl, contentKey: '', codec: 'h264', quality: 'auto', referer: `${SITE}/`, userAgent: WEB_UA, source: 'web' };
      }
    } catch (_) {}
  }
  return null;
}

const api = {
  async browse({ category = 'hot-drama', genre = '', page = 1, preferApp = false } = {}) {
    const pg = Math.max(1, Number(page) || 1);
    let lastErr = '';
    const order = preferApp ? ['app', 'web'] : ['web', 'app'];
    for (const ch of order) {
      try {
        const res = ch === 'web'
          ? await webCatalog({ category, genre, page: pg })
          : await appCatalog({ category, genre, page: pg });
        if (res && res.success && Array.isArray(res.results) && res.results.length > 0) {
          return {
            success: true,
            channel: ch,
            page: res.page || pg,
            hasMore: Boolean(res.hasMore || (res.totalPages && (res.page || pg) < res.totalPages)),
            genres: Array.isArray(res.genres) ? res.genres.slice(0, 20) : [],
            results: res.results.map(r => ({
              series_id: String(r.series_id),
              series_title: String(r.series_title || ''),
              cover: normalizeCoverUrl(r.cover || ''),
              episode_count: Number(r.episode_count || 0),
              tags: Array.isArray(r.tags) ? r.tags.slice(0, 3) : [],
              episode_label: String(r.episode_label || ''),
            })),
          };
        }
        lastErr = (res && res.error) || `${ch} 目录为空`;
      } catch (e) {
        lastErr = e?.message || String(e);
      }
    }
    return { success: false, error: lastErr || '目录加载失败', results: [] };
  },

  async search({ keyword = '', page = 1 } = {}) {
    const kw = String(keyword || '').trim();
    if (!kw) return { success: false, error: '搜索词为空', results: [] };
    try {
      const res = await searchApp(kw, { page: Math.max(1, Number(page) || 1), deadline: Date.now() + 15000 });
      return {
        success: true,
        page: res.page || 1,
        hasMore: Boolean(res.hasMore || res.has_more),
        results: (res.results || []).map(r => ({
          series_id: String(r.series_id),
          series_title: String(r.series_title || ''),
          cover: normalizeCoverUrl(r.cover || ''),
          episode_count: Number(r.episode_count || r.total || 0),
          tags: Array.isArray(r.tags) ? r.tags.slice(0, 3) : [],
          episode_label: String(r.episode_label || ''),
        })),
      };
    } catch (e) {
      return { success: false, error: e?.message || String(e), results: [] };
    }
  },

  async detail({ seriesId }) {
    const sid = String(seriesId || '').trim();
    if (!/^\d{1,30}$/.test(sid)) return { success: false, error: '剧集 ID 无效' };
    let lastErr = '';
    try {
      const appRes = await fetchAppEpisodeList(sid, { deadline: Date.now() + 15000 });
      if (appRes && Array.isArray(appRes.episodes) && appRes.episodes.length) {
        return {
          success: true,
          detail: {
            series_id: sid,
            series_title: String(appRes.series_title || '未命名短剧'),
            cover: normalizeCoverUrl(appRes.cover || ''),
            description: String(appRes.description || ''),
            total: appRes.episodes.length,
            episodes: appRes.episodes.map((ep, i) => ({
              vid: String(ep.vid),
              index: Number(ep.vid_index || (i + 1)),
              title: String(ep.title || `第${i + 1}集`),
            })),
          },
        };
      }
    } catch (e) {
      lastErr = e?.message || String(e);
    }
    try {
      const html = await fetchWebsite(`/player/${sid}`);
      const d = parseWebsiteDetail(html, sid);
      if (d.episodes.every(ep => /^\d{1,30}$/.test(ep.vid))) {
        return { success: true, detail: d };
      }
      lastErr = '官网分集 VID 非数字格式';
    } catch (e2) {
      lastErr = e2?.message || lastErr;
    }
    return { success: false, error: lastErr || '获取分集失败' };
  },

  async playUrl({ seriesId = '', vid, quality = 'auto', preferCodec = 'h264' } = {}) {
    const debugId = ++playDebugSeq;
    const debugEntry = { id: debugId, vid: String(vid || ''), stage: 'enter', since: Date.now() };
    playDebugActive.set(debugId, debugEntry);
    console.log(`[playUrl#${debugId}] enter vid=${debugEntry.vid}`);
    const id = String(vid || '').trim();
    if (!/^\d{1,30}$/.test(id)) {
      playDebugActive.delete(debugId);
      return { success: false, error: '分集 VID 无效' };
    }
    let appErr = '';
    try {
      // QuickJS sandbox has no child_process SDK helper. Disabling SDK also disables
      // the upstream V8 circuit-breaker probe, avoiding a shared dangling probe promise
      // across rapid episode switches/cancellations.
      debugEntry.stage = 'fetchAppPlayUrl';
      debugEntry.since = Date.now();
      const src = await fetchAppPlayUrl(id, {
        quality,
        preferCodec,
        avoidBytevc2: true,
        allowSdk: false,
        deadline: Date.now() + 18000,
      });
      debugEntry.stage = 'fetched';
      debugEntry.since = Date.now();
      const rawVariants = Array.isArray(src.variants) && src.variants.length ? src.variants : [src];
      const playable = rawVariants
        .filter(v => v && v.url && ['h264', 'avc', 'avc1', 'hevc', 'h265', 'hvc1', 'hev1'].includes(String(v.codec || 'h264').toLowerCase()))
        .map(v => ({
          url: String(v.url),
          contentKey: String(v.contentKey || ''),
          codec: String(v.codec || 'h264').toLowerCase(),
          quality: String(v.quality || quality || 'auto'),
          referer: String(v.referer || src.referer || ''),
          userAgent: String(v.userAgent || src.userAgent || WEB_UA),
          source: String(v.source || src.source || 'app'),
        }));
      if (playable.length) {
        console.log(`[playUrl#${debugId}] ok variants=${playable.length}`);
        playDebugActive.delete(debugId);
        return { success: true, variants: playable };
      }
      appErr = '未找到 H.264/HEVC 可硬解片源（可能为 ByteVC2）';
    } catch (e) {
      appErr = e?.message || String(e);
      console.log(`[playUrl#${debugId}] fetch failed: ${appErr}`);
    }

    if (/^\d{1,30}$/.test(String(seriesId || ''))) {
      try {
        debugEntry.stage = 'public website fallback';
        debugEntry.since = Date.now();
        const html = await fetchWebsite(`/player/${seriesId}/${id}`);
        const pub = parseWebsitePublicPlay(html, String(seriesId), id);
        if (pub) {
          console.log(`[playUrl#${debugId}] ok via website fallback`);
          playDebugActive.delete(debugId);
          return { success: true, variants: [pub] };
        }
      } catch (_) {}
    }
    console.log(`[playUrl#${debugId}] failed: ${appErr || '获取播放地址失败'}`);
    playDebugActive.delete(debugId);
    return { success: false, error: appErr || '获取播放地址失败' };
  },

  async accountStatus({ verify = false } = {}) {
    if (!accountSession) return accountProfilePublic();
    if (verify) {
      try {
        const verified = await verifyAccountCookie(accountSession.cookie);
        accountSession = { ...accountSession, profile: verified.profile };
        persistAccountSession();
      } catch (error) {
        const message = String(error?.message || '登录态验证失败');
        if (/过期|未通过|无效|401|403|1009/i.test(message)) {
          accountSession = null;
          persistAccountSession();
          return { ...accountProfilePublic(), error: '登录已过期，请重新扫码登录' };
        }
        return { ...accountProfilePublic(), error: message };
      }
    }
    return accountProfilePublic();
  },

  async accountStartQr() {
    try {
      const jar = new CookieJar();
      const payload = await webJson('/passport/web/get_qrcode/', { next: `${SITE}/` }, jar);
      const data = accountResponseData(payload);
      const token = String(data.token || '').trim();
      const source = String(data.qrcode || '').trim();
      if (!token || !source) throw new Error('红果登录二维码格式已变化');
      const image = /^data:image\//i.test(source) ? source : `data:image/png;base64,${source.split('base64,').pop()}`;
      const rawExpiry = Number(data.expire_time);
      const expiresIn = Math.round(rawExpiry > 1_000_000_000
        ? Math.max(0, Math.min(600, rawExpiry - Math.floor(Date.now() / 1000)))
        : Math.max(0, Math.min(600, rawExpiry || 180)));
      const loginId = Buffer.from(Native.random(16), 'base64').toString('hex');
      accountQr = { id: loginId, token, jar, expiresAt: Date.now() + expiresIn * 1000, polling: null };
      return { success: true, loginId, image, expiresIn };
    } catch (error) {
      return { success: false, error: String(error?.message || error || '获取登录二维码失败') };
    }
  },

  async accountPollQr({ loginId = '' } = {}) {
    if (!accountQr || accountQr.id !== String(loginId)) {
      return { success: false, signedIn: false, status: 'expired', error: '二维码会话已失效，请刷新重试' };
    }
    if (Date.now() >= accountQr.expiresAt) {
      accountQr = null;
      return { success: true, signedIn: false, status: 'expired' };
    }
    const current = accountQr;
    const run = (async () => {
      try {
        const payload = await webJson('/passport/web/check_qrconnect/', {
          next: `${SITE}/`,
          token: current.token,
        }, current.jar);
        const data = accountResponseData(payload);
        const status = String(data.status || '');
        if (['5', 'expired'].includes(status)) {
          if (accountQr === current) accountQr = null;
          return { success: true, signedIn: false, status: 'expired' };
        }
        if (!['3', 'confirmed'].includes(status)) return { success: true, signedIn: false, status: 'pending' };
        if (data.redirect_url) await finishWebRedirect(String(data.redirect_url), current.jar);
        if (!current.jar.hasSession()) return { success: true, signedIn: false, status: 'pending' };
        const cookie = current.jar.header();
        const verified = await verifyAccountCookie(cookie);
        accountSession = { cookie, profile: verified.profile };
        persistAccountSession();
        if (accountQr === current) accountQr = null;
        return { ...accountProfilePublic(), status: 'signed-in' };
      } catch (error) {
        return { success: false, signedIn: false, status: 'error', error: String(error?.message || error || '扫码状态查询失败') };
      }
    })();
    current.polling = run;
    try {
      return await run;
    } finally {
      if (current.polling === run) current.polling = null;
    }
  },

  async accountLogout() {
    accountQr = null;
    accountSession = null;
    persistAccountSession();
    return accountProfilePublic();
  },

  async accountFavorites() {
    if (!accountSession) return { success: false, signedIn: false, error: '请先登录红果账号', results: [] };
    try {
      let raw;
      let lastError;
      for (const host of ACCOUNT_READ_HOSTS) {
        try {
          raw = await accountApi('/reading/bookapi/bookshelf/video/list/v1/', { target_user_id: accountSession.profile.id }, { host });
          break;
        } catch (error) {
          lastError = error;
          if (![429, 502, 503, 504].includes(Number(error?.status)) && !['ETIMEDOUT', 'ECONNABORTED'].includes(String(error?.code || ''))) break;
        }
      }
      if (raw === undefined) throw lastError || new Error('读取红果云端收藏失败');
      return { success: true, signedIn: true, results: parseWebsiteFavorites(raw) };
    } catch (error) {
      if (error?.signedOut) {
        accountSession = null;
        persistAccountSession();
        return { success: false, signedIn: false, error: '登录已失效，请重新扫码登录', results: [] };
      }
      return { success: false, signedIn: Boolean(accountSession), error: String(error?.message || error || '读取红果云端收藏失败'), results: [] };
    }
  },

  async accountHistory() {
    if (!accountSession) return { success: false, signedIn: false, error: '请先登录红果账号', results: [] };
    try {
      let raw;
      let lastError;
      for (const host of ACCOUNT_READ_HOSTS) {
        try {
          raw = await accountApi('/reading/bookapi/read_history/list/v1/', {
            book_type: '2',
            limit: '0',
            offset: '0',
            last_min_read_timestamp_ms: '0',
            full_field: 'true',
            is_first_load: 'true',
            query_soft_deleted: 'false',
          }, { host });
          break;
        } catch (error) {
          lastError = error;
          if (![429, 502, 503, 504].includes(Number(error?.status)) && !['ETIMEDOUT', 'ECONNABORTED'].includes(String(error?.code || ''))) break;
        }
      }
      if (raw === undefined) throw lastError || new Error('读取红果云端历史失败');
      return { success: true, signedIn: true, results: parseWebsiteHistory(raw) };
    } catch (error) {
      if (error?.signedOut) {
        accountSession = null;
        persistAccountSession();
        return { success: false, signedIn: false, error: '登录已失效，请重新扫码登录', results: [] };
      }
      return { success: false, signedIn: Boolean(accountSession), error: String(error?.message || error || '读取红果云端历史失败'), results: [] };
    }
  },

  async resetDevice() {
    if (typeof resetPlaybackState === 'function') resetPlaybackState();
    return { success: true };
  },
};

// Bridge invoked by C++ QuickJS host
globalThis.__hg_result = null;
globalThis.__hg_error = null;
globalThis.__hg_done = false;

globalThis.__hg_invoke = function (method, argsJson) {
  globalThis.__hg_result = null;
  globalThis.__hg_error = null;
  globalThis.__hg_done = false;
  const fn = api[method];
  if (typeof fn !== 'function') {
    globalThis.__hg_error = `Unknown method: ${method}`;
    globalThis.__hg_done = true;
    return;
  }
  let args = {};
  try {
    args = argsJson ? JSON.parse(argsJson) : {};
  } catch (e) {
    globalThis.__hg_error = `Invalid args JSON: ${e.message}`;
    globalThis.__hg_done = true;
    return;
  }
  Promise.resolve()
    .then(() => fn(args))
    .then(res => {
      globalThis.__hg_result = JSON.stringify(res);
      globalThis.__hg_done = true;
    })
    .catch(err => {
      globalThis.__hg_error = (err && (err.stack || err.message)) || String(err);
      globalThis.__hg_done = true;
    });
};
