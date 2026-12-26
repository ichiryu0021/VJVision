/* VJVision 3.0 console — WebView2 front-end.
   Talks to the C++ backend ONLY through the in-process WebView2 message bridge:
     JS -> C++ : window.chrome.webview.postMessage({type, ...})
     C++ -> JS : window.chrome.webview.addEventListener('message', ...)
   No HTTP, WebSocket, or local port is used. Demo mode (browser / ?demo=1) uses sample data. */
(function () {
  'use strict';

  const root = document.documentElement;
  const $ = (sel, parent) => (parent || document).querySelector(sel);
  const $$ = (sel, parent) => Array.from((parent || document).querySelectorAll(sel));
  const bridge = (window.chrome && window.chrome.webview &&
    typeof window.chrome.webview.postMessage === 'function') ? window.chrome.webview : null;

  const EV_CODE = ['NONE', 'NO MATCH', 'NOISE', 'TENTATIVE', 'MIX HOLD', 'CONFIRMED'];
  const EV_KEY = ['evNone', 'evNoMatch', 'evNoise', 'evTentative', 'evMixHold', 'evConfirmed'];
  const PAGES = {
    overview: { code: 'FILE 00', en: 'OVERVIEW', title: 'overviewTitle', desc: 'overviewDesc' },
    players: { code: 'FILE 01', en: 'PLAYER STATUS', title: 'playersTitle', desc: 'playersDesc' },
    archive: { code: 'FILE 02', en: 'ARCHIVE LEDGER', title: 'archiveTitle', desc: 'archiveDesc' },
    visual: { code: 'FILE 03', en: 'OPTICS CONSOLE', title: 'visualTitle', desc: 'visualDesc' },
    decode: { code: 'FILE 04', en: 'DECODE MONITOR', title: 'decodeTitle', desc: 'decodeDesc' },
  };
const FX_KEYS = { '-1': 'fxOff', '0': 'fxRuler', '1': 'fxMatrix', '2': 'fxRaster' };
  const PERF_KEYS = ['perfAuto', 'perfHigh', 'perfMid', 'perfLow'];
  const VIZ_KEYS = ['vizMirrored', 'vizRadial', 'vizWaterfall'];
  const VALID_PAGES = Object.keys(PAGES);

  let demo = !bridge;
  let state = null;
  let logs = [];
  let currentPage = 'overview';
  let modalCallback = null;
  let devicesSignature = '';
let linkIfSignature = '';
let playersSignature = '';
let nowPlayingSignature = '';
  let lastLevel = 0;
  let demoLevel = 0.62;
  let demoPhase = 0;
  let prefTimer = 0;
  let pendingPatch = null;
  let clockTimer = null;
  let levelTimer = null;

  const t = (key) => {
    const lang = (state && state.language) || root.lang || 'zh';
    const dict = (window.VJ_I18N && (window.VJ_I18N[lang] || window.VJ_I18N.zh)) || {};
    return dict[key] != null ? dict[key] : key;
  };

  const esc = (value) => String(value == null ? '' : value)
    .replace(/[&<>"']/g, (ch) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[ch]));

  function post(message) {
    if (!demo && bridge) bridge.postMessage(message);
  }

  function setLcd(el, value) {
    if (!el) return;
    const text = value == null ? '' : String(value);
    if (el.dataset.lcdValue === text && $('.lcd', el)) return;
    el.dataset.lcdValue = text;
    if (!window.LCDDigits) { el.textContent = text; return; }
    if (!$('.lcd', el)) window.LCDDigits.mount(el, text);
    else window.LCDDigits.setValue(el, text);
  }

  /* ---------------------------------------------------------------- clock + levels */
  function currentTime() {
    const d = new Date();
    const p = (n) => String(n).padStart(2, '0');
    return `${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}`;
  }
  function stampNow() { return currentTime(); }

  function tickClock() {
    setLcd($('#clock'), currentTime());
  }

  function initMeters() {
    $$('[data-level-meter]').forEach((meter, m) => {
      const count = meter.classList.contains('level-meter-big') ? 48 : 30;
      meter.innerHTML = Array.from({ length: count }, () => '<i></i>').join('');
      meter.dataset.bars = String(count);
      meter.dataset.meterIndex = String(m);
    });
  }

  function paintLevel(value, bins) {
    const v = Math.max(0, Math.min(1, Number(value) || 0));
    lastLevel = v;
    const src = Array.isArray(bins) && bins.length ? bins : null;
    $$('[data-level-meter]').forEach((meter) => {
      const bars = $$('i', meter);
      const n = bars.length;
      if (src) {
        // Real FFT bins, low → high (SpectrumAnalyzer mel order). No time
        // phase: bars only move with actual spectrum energy.
        const block = src.length / n;
        for (let i = 0; i < n; i += 1) {
          const a = Math.floor(i * block);
          const b = Math.max(a + 1, Math.min(src.length, Math.floor((i + 1) * block)));
          let peak = 0;
          for (let k = a; k < b; k += 1) peak = Math.max(peak, Number(src[k]) || 0);
          const prev = Number(bars[i].dataset.v || 0);
          const val = peak > prev ? peak : prev * 0.80 + peak * 0.20;
          bars[i].dataset.v = String(val);
          const h = 7 + 93 * Math.pow(Math.max(0, Math.min(1, val)), 0.9);
          bars[i].style.height = `${Math.min(100, Math.round(h))}%`;
        }
      } else {
        // No FFT payload (demo/idle): static low→high hump only, no scrolling.
        for (let i = 0; i < n; i += 1) {
          const norm = i / Math.max(1, n - 1);
          const shape = 0.35 + 0.65 * Math.sin(norm * Math.PI * 0.95 + 0.12);
          bars[i].dataset.v = '';
          const h = v <= 0.001 ? 7 : Math.round(7 + 93 * v * shape);
          bars[i].style.height = `${Math.min(100, h)}%`;
        }
      }
    });
    $$('[data-peak]').forEach((el) => { el.textContent = `${Math.round(v * 100)}%`; });
  }

  function initDemoLevelTicker() {
    if (!demo) return;
    if (levelTimer) clearInterval(levelTimer);
    levelTimer = setInterval(() => {
      if (!state || !state.running) { paintLevel(0); return; }
      demoPhase += 0.22;
      demoLevel = 0.54 + 0.16 * Math.sin(demoPhase) + 0.06 * Math.sin(demoPhase * 2.7 + 1.1);
      paintLevel(Math.max(0.05, Math.min(0.96, demoLevel)));
    }, 50);
  }

  /* ---------------------------------------------------------------- i18n + pages */
  function applyI18n() {
    $$('[data-i18n]').forEach((el) => {
      const key = el.dataset.i18n;
      const text = t(key);
      if (text !== key) el.textContent = text;
    });
  }

  function setPage(page, scroll) {
    if (!PAGES[page]) page = 'overview';
    currentPage = page;
    root.dataset.page = page;
    $$('[data-nav]').forEach((b) => b.classList.toggle('is-active', b.dataset.nav === page));
    $$('.page[data-page]').forEach((p) => p.classList.toggle('is-active', p.dataset.page === page));
    const meta = PAGES[page];
    $('#pageCode').textContent = meta.code;
    $('#pageEn').textContent = meta.en;
    $('#pageTitle').textContent = t(meta.title);
    $('#pageDesc').textContent = t(meta.desc);
    if (scroll !== false) { const stage = $('#stage'); if (stage) stage.scrollTop = 0; }
  }

  function setLanguage(lang, persist) {
    lang = lang === 'en' ? 'en' : 'zh';
    if (state) state.language = lang;
    root.lang = lang === 'en' ? 'en' : 'zh-CN';
    $$('[data-lang]').forEach((b) => b.classList.toggle('is-on', b.dataset.lang === lang));
    if (persist !== false && state) {
      Object.assign(state.prefs, { language: lang });
      if (!demo) post({ type: 'setPrefs', patch: { language: lang } });
    }
    applyI18n();
    render();
  }

  /* ---------------------------------------------------------------- rendering: devices + session */
  function deviceLabel(d) {
    return `${d.isLoopback ? 'LOOPBACK' : 'INPUT'} · ${d.name || ''}`;
  }
  function currentDeviceLabel() {
    if (!state) return '—';
    const id = state.prefs.deviceId || '';
    const d = (state.devices || []).find((x) => (x.id || '') === id);
    return d ? (d.shortName || d.name || deviceLabel(d)) : (id ? 'DEVICE' : t('defaultLoopback'));
  }

  function renderDevices() {
    if (!state) return;
    const sig = JSON.stringify([state.language, (state.devices || []).map((d) => [d.id, d.name, d.isLoopback])]);
    if (sig !== devicesSignature) {
      devicesSignature = sig;
      $$('[data-device-select]').forEach((select) => {
        const options = [`<option value="">${esc(t('defaultLoopback'))}</option>`].concat(
          (state.devices || []).map((d) => `<option value="${esc(d.id)}">${esc(deviceLabel(d))}</option>`));
        select.innerHTML = options.join('');
      });
    }
    const selected = state.prefs.deviceId || '';
    $$('[data-device-select]').forEach((select) => {
      if (select.value !== selected) select.value = selected;
      select.disabled = !!state.running;
    });
    const idEl = $('[data-device-id]');
    if (idEl) idEl.textContent = selected || '(default loopback)';
  }

  function renderSession() {
    if (!state) return;
    const running = !!state.running;
    const btn = $('#vizToggle');
    if (btn) btn.classList.toggle('is-running', running);
    const btext = $('#vizBtnText');
    const bsub = $('#vizBtnSub');
    if (btext) btext.textContent = t(running ? 'stopViz' : 'startViz');
    if (bsub) bsub.textContent = t(running ? 'vizSubStop' : 'vizSubStart');
    const head = $('#sessionHeadline');
    const cn = $('#sessionCn');
    const dot = $('#sessionDot');
    if (head) head.textContent = running ? 'LIVE' : 'STANDBY';
    if (cn) cn.textContent = t(running ? 'sessionLive' : 'sessionStandby');
    if (dot) dot.classList.toggle('is-live', running);
    const cap = $('#sessionCap'); if (cap) cap.textContent = running ? 'SYS.LIVE' : 'SYS.READY';
    const rs = $('#railSession'); if (rs) { rs.textContent = running ? 'LIVE' : 'STANDBY'; rs.classList.toggle('is-live', running); }

    const tagViz = $('#tagViz'); if (tagViz) tagViz.textContent = t(VIZ_KEYS[state.prefs.vizMode] || VIZ_KEYS[0]);
    const tagDb = $('#tagDb'); if (tagDb) tagDb.textContent = state.songCount == null ? '—' : `${state.songCount} TRACKS`;
    const tagDev = $('#tagDevice'); if (tagDev) tagDev.textContent = currentDeviceLabel();

    const chain = $('#chainStatus'); const cdot = $('#chainDot');
    if (chain) {
      const ev = state.battery ? state.battery.ev : 0;
      const key = running ? (ev === 4 ? 'chainMixing' : 'chainLive') : 'chainStandby';
      chain.textContent = t(key);
      if (cdot) { cdot.classList.toggle('is-live', running); cdot.classList.toggle('is-mixing', running && ev === 4); }
    }
  }

  /* ---------------------------------------------------------------- rendering: battery + library */
  function batteryForScope(scope) {
    const b = state.battery || {};
    $$('[data-bat="slot-cells"]', scope).forEach((host) => {
      if (host.children.length !== 10) host.innerHTML = '<i></i>'.repeat(10);
    });
    $$('[data-bat="cand-cells"]', scope).forEach((host) => {
      if (host.children.length !== 10) host.innerHTML = '<i></i>'.repeat(10);
    });
    const curBar = Math.max(0, Math.min(10, Number(b.curBar) || 0));
    const candBar = Math.max(0, Math.min(10, Number(b.candBar) || 0));
    $$('[data-bat="slot-cells"] i', scope).forEach((el, i) => el.classList.toggle('on', i < curBar));
    $$('[data-bat="cand-cells"] i', scope).forEach((el, i) => el.classList.toggle('on', i < candBar));
    setLcd($('[data-bat="slot-val"]', scope), String(curBar).padStart(2, '0'));
    setLcd($('[data-bat="cand-val"]', scope), String(candBar).padStart(2, '0'));
    const slotId = $('[data-bat="slot-id"]', scope);
    const candId = $('[data-bat="cand-id"]', scope);
    if (slotId) slotId.textContent = b.curId != null && b.curId >= 0 ? `#${b.curId}` : t('emptySlot');
    if (candId) candId.textContent = b.candId != null && b.candId >= 0 ? `#${b.candId}` : '—';
    const ev = Math.max(0, Math.min(5, Number(b.ev) || 0));
    const evCode = $('[data-bat="ev-code"]', scope);
    const evName = $('[data-bat="ev-name"]', scope);
    const evConf = $('[data-bat="ev-conf"]', scope);
    if (evCode) evCode.textContent = EV_CODE[ev] || '—';
    if (evName) evName.textContent = t(EV_KEY[ev] || 'evNone');
    if (evConf) evConf.textContent = Number(b.conf || 0).toFixed(3);
    const stamp = $('[data-bat="stamp"]', scope);
    if (stamp) {
      stamp.textContent = state.running ? 'LIVE / MONITOR' : 'STANDBY';
      stamp.classList.toggle('is-live', !!state.running);
    }
  }
  function renderBattery() {
    if (!state) return;
    $$('[data-battery-scope]').forEach(batteryForScope);
  }

  function renderLibrary() {
    if (!state) return;
    const count = state.songCount;
    $$('[data-song-count]').forEach((el) => {
      if (count == null) { setLcd(el, '—'); return; }
      const pad = el.classList.contains('ledger-count') ? 4 : 2;
      setLcd(el, String(count).padStart(pad, '0'));
    });
    $$('[data-music-dir]').forEach((el) => { el.textContent = state.prefs.musicDir || '—'; });
    $$('[data-db-path]').forEach((el) => { el.textContent = state.dbPath || '—'; });
    $$('[data-data-dir]').forEach((el) => { el.textContent = state.dataDir || '—'; });
    const musicInput = $('[data-music-input]');
    if (musicInput && document.activeElement !== musicInput) {
      const v = state.prefs.musicDir || '';
      if (musicInput.value !== v) musicInput.value = v;
    }

    const indexing = !!state.indexing;
    const cancelling = !!state.cancelling;
    const p = state.indexProgress || { done: 0, total: 0, info: '' };
    const res = state.indexResult || null;
    let pct = 0;
    if (indexing) pct = p.total > 0 ? Math.round((p.done / p.total) * 100) : 0;
    else if (res) pct = 100;
    pct = Math.max(0, Math.min(100, pct));
    $$('[data-index-percent]').forEach((el) => setLcd(el, `${pct}%`));
    $$('[data-index-bar]').forEach((el) => { el.style.width = `${pct}%`; });
    let statusKey = state.dbExists ? 'indexReady' : 'indexIdle';
    if (indexing) statusKey = cancelling ? 'indexCancelling' : 'indexAnalyzing';
    else if (res) statusKey = res.cancelled ? 'indexCancelled' : 'indexDone';
    $$('[data-index-status]').forEach((el) => { el.textContent = t(statusKey); });
    $$('[data-index-detail]').forEach((el) => {
      if (indexing) el.textContent = `${p.done || 0} / ${p.total || 0}${p.info ? ' · ' + p.info : ''}`;
      else if (res) el.textContent = `ok ${res.ok || 0} · skipped ${res.skipped || 0} · failed ${res.failed || 0}`;
      else el.textContent = '—';
    });
    $$('[data-index-ok]').forEach((el) => { el.textContent = res ? String(res.ok || 0) : '—'; });
    $$('[data-index-skipped]').forEach((el) => { el.textContent = res ? String(res.skipped || 0) : '—'; });
    $$('[data-index-failed]').forEach((el) => { el.textContent = res ? String(res.failed || 0) : '—'; });
    const tag = $('[data-index-tag]');
    if (tag) {
      tag.textContent = indexing ? (cancelling ? 'CANCELLING' : 'INDEXING') : (res ? (res.cancelled ? 'CANCELLED' : 'INDEXED') : (state.dbExists ? 'INDEXED' : 'EMPTY'));
      tag.classList.toggle('is-live', indexing);
    }
    $$('[data-mini-index-status]').forEach((el) => {
      el.textContent = indexing ? 'ANALYZING' : (state.dbExists ? 'READY' : 'EMPTY');
      el.classList.toggle('is-hot', indexing);
    });
    const analyzeBtn = $('[data-action="analyze"]');
    const cancelBtn = $('[data-action="cancel-index"]');
    const reindexBtn = $('[data-action="reindex"]');
    if (analyzeBtn) analyzeBtn.disabled = indexing || cancelling;
    if (cancelBtn) { cancelBtn.hidden = !indexing; cancelBtn.disabled = cancelling; }
    if (reindexBtn) reindexBtn.disabled = indexing || cancelling;
  }

  /* ---------------------------------------------------------------- rendering: visual settings */
  function renderVisual() {
    if (!state) return;
    const p = state.prefs;
    const bgMode = p.bgMode === 1 ? 1 : 0;
    $$('[data-set="bgMode"] button').forEach((b) => b.classList.toggle('is-on', Number(b.dataset.value) === bgMode));
    $$('[data-bg-fields]').forEach((el) => { el.hidden = Number(el.dataset.bgFields) !== bgMode; });
    const overlayField = $('[data-overlay-field]');
    const overlayRange = $('[data-range="overlay"]');
    if (overlayField) overlayField.classList.toggle('is-disabled', bgMode !== 1);
    if (overlayRange) overlayRange.disabled = bgMode !== 1;

    const color = /^#[0-9a-fA-F]{6}$/.test(p.bgColor || '') ? p.bgColor : '#000000';
    const ci = $('[data-color-input]');
    if (ci && document.activeElement !== ci) ci.value = color;
    $$('[data-color-preview]').forEach((el) => { el.style.background = color; });
    $$('[data-color-hex]').forEach((el) => { el.textContent = color.toUpperCase(); });
    const vidInput = $('[data-path-input="bgVideo"]');
    if (vidInput && document.activeElement !== vidInput) {
      const v = p.bgVideoPath || ''; if (vidInput.value !== v) vidInput.value = v;
    }
  const standbyInput = $('[data-path-input="standby"]');
  if (standbyInput && document.activeElement !== standbyInput) {
    const v = p.standbyPath || ''; if (standbyInput.value !== v) standbyInput.value = v;
  }
  const djNameInput = $('#djNameInput');
  if (djNameInput && document.activeElement !== djNameInput) {
    const d = p.djName || 'VJVISION'; if (djNameInput.value !== d) djNameInput.value = d;
  }

    $$('[data-set="fxTexture"] button').forEach((b) => b.classList.toggle('is-on', Number(b.dataset.value) === Number(p.fxTexture)));
    const fxOff = Number(p.fxTexture) < 0;
    $$('[data-set="performanceMode"] button').forEach((b) => {
      b.classList.toggle('is-on', Number(b.dataset.value) === Number(p.performanceMode));
      b.disabled = fxOff;
    });
    const perfField = $('[data-perf-field]');
    if (perfField) perfField.classList.toggle('is-disabled', fxOff);

    $$('[data-set="vizMode"] [data-value]').forEach((el) => {
      el.classList.toggle('is-on', Number(el.dataset.value) === Number(p.vizMode));
    });

    syncRanges();
    $$('[data-out="overlay"]').forEach((el) => { el.textContent = `${Math.round((Number(p.bgOverlayDepth) || 0) * 100)}%`; });
    $$('[data-out="logoStandby"]').forEach((el) => { el.textContent = `${(Number(p.logoSizeStandby) || 1).toFixed(2)}×`; });
    $$('[data-out="logoPlaying"]').forEach((el) => { el.textContent = `${(Number(p.logoSizePlaying) || 0.3).toFixed(2)}×`; });

    const bgTag = $('#opticsBgTag'); if (bgTag) bgTag.textContent = bgMode === 1 ? 'CUSTOM' : 'DEFAULT';
    const vbg = $('#visualBgTag'); if (vbg) vbg.textContent = bgMode === 1 ? 'CUSTOM MEDIA' : 'DEFAULT';
    const mvm = $('#miniVizMode'); if (mvm) mvm.textContent = t(VIZ_KEYS[Number(p.vizMode)] || VIZ_KEYS[0]);
    const mfx = $('#miniFx'); if (mfx) mfx.textContent = t(FX_KEYS[String(Number(p.fxTexture))] || 'fxOff');
    const mperf = $('#miniPerf'); if (mperf) mperf.textContent = perfField && fxOff ? '—' : t(PERF_KEYS[Number(p.performanceMode)] || PERF_KEYS[0]);
    const ccode = $('#opticsColorCode'); if (ccode) ccode.textContent = color.toUpperCase();
    const thumb = $('.optics-thumb');
    if (thumb) thumb.style.background = `linear-gradient(160deg, ${color} 10%, #101418 78%)`;
  }

  function syncRanges() {
    if (!state) return;
    const p = state.prefs;
    const pairs = {
      overlay: Math.round(Math.max(0, Math.min(1, Number(p.bgOverlayDepth) || 0)) * 100),
      logoStandby: Math.round(Math.max(0.3, Math.min(1.5, Number(p.logoSizeStandby) || 1)) * 100),
      logoPlaying: Math.round(Math.max(0.05, Math.min(0.8, Number(p.logoSizePlaying) || 0.3)) * 100),
    };
    Object.keys(pairs).forEach((key) => {
      $$(`[data-range="${key}"]`).forEach((el) => {
        if (document.activeElement !== el && Number(el.value) !== pairs[key]) el.value = String(pairs[key]);
      });
    });
  }

  /* ---------------------------------------------------------------- rendering: ProDJ Link + players */
  function fmtTime(ms) {
    const v = Number(ms);
    if (!isFinite(v) || v < 0) return '--:--';
    const total = Math.floor(v / 1000);
    const h = Math.floor(total / 3600);
    const m = Math.floor((total % 3600) / 60);
    const s = total % 60;
    const p = (n) => String(n).padStart(2, '0');
    return h > 0 ? `${h}:${p(m)}:${p(s)}` : `${p(m)}:${p(s)}`;
  }
  function fmtBpm(bpm) {
    const v = Number(bpm);
    return isFinite(v) && v > 0 ? v.toFixed(1) : '--.-';
  }
  function onlinePlayers() {
    if (!state || !state.players || !state.link || !state.link.enabled) return [];
    return state.players.filter((p) => p && p.online);
  }
  function playerNumber(n) { return String(n).padStart(2, '0'); }

  function renderLink() {
    if (!state) return;
    const link = state.link || {};
    const online = onlinePlayers();
    const enabled = !!link.enabled;
    const led = $('#linkLed');
    if (led) {
      led.classList.toggle('is-on', enabled && !link.error);
      led.classList.toggle('is-error', !!link.error);
    }
    const title = $('#linkTitle');
    if (title) {
      if (link.error) title.textContent = `${t('linkError')} · ${link.error}`;
      else if (!enabled) title.textContent = t('linkOff');
      else if (online.length > 0) title.textContent = `${t('linkActive')} · ${online.length}`;
      else title.textContent = t('linkListening');
    }
    const toggleText = $('#linkToggleText'); if (toggleText) toggleText.textContent = t(enabled ? 'stopLink' : 'startLink');
    const toggle = $('#linkToggle'); if (toggle) toggle.classList.toggle('is-on', enabled);
    $$('[data-link-toggle]').forEach((el) => el.classList.toggle('is-on', enabled));
    $$('[data-link-toggle-text]').forEach((el) => { el.textContent = t(enabled ? 'stopListen' : 'startListen'); });
    const node = $('#linkNode'); if (node) node.textContent = link.node || '—';
    $$('[data-link-count]').forEach((el) => setLcd(el, String(online.length).padStart(2, '0')));
    const alert = $('#linkAlert'); const alertText = $('#linkAlertText');
    if (alert) alert.hidden = !link.error;
    if (alertText) alertText.textContent = link.error || '';
    const rail = $('#railPlayers');
    if (rail) { rail.textContent = `${online.length} / 6`; rail.classList.toggle('is-live', online.length > 0); }

    const ifaces = Array.isArray(link.interfaces) && link.interfaces.length ? link.interfaces : [{ id: '', name: t('linkAuto') || 'AUTO' }];
    const sig = JSON.stringify([state.language, ifaces.map((i) => [i.id, i.name])]);
    if (sig !== linkIfSignature) {
      linkIfSignature = sig;
      $$('[data-link-interface]').forEach((sel) => {
        sel.innerHTML = ifaces.map((i) => `<option value="${esc(i.id)}">${esc(i.name)}</option>`).join('');
      });
    }
    $$('[data-link-interface]').forEach((sel) => {
      sel.value = link.interface || '';
      sel.disabled = enabled;
      if (sel.selectedIndex < 0) sel.selectedIndex = 0;
    });
  }

  function playerStateKey(p) {
    if (p.state === 'playing' || p.playing) return 'pPlaying';
    if (p.state === 'cued' || p.cued) return 'pCued';
    if (p.state === 'paused' || p.paused) return 'pPaused';
    return 'pStopped';
  }

  function playerCardHtml(p, idx) {
    const num = p ? (p.number || idx + 1) : idx + 1;
    const pnum = playerNumber(num);
    if (!p || !p.online) {
      return `<article class="player-card is-offline" data-player="${num}">
        <div class="pc-top">
          <div class="pc-id"><span class="pc-idx">PLAYER / CH—${pnum}</span><span class="lcd-slot pc-num" data-plcd="num"></span></div>
          <div class="pc-badges"><span class="badge badge-offline">${esc(t('pOffline'))}</span></div>
        </div>
        <div class="pc-offline-body"><span class="offline-reticle" aria-hidden="true"></span><b>NO SIGNAL</b><small>WAITING FOR DEVICE / ${pnum}</small></div>
        <div class="pc-foot"><span>PRODJ LINK</span><span>${esc(t('pOffline'))}</span><span class="pc-trackid">${pnum} / 06</span></div>
      </article>`;
    }
    const stateKey = playerStateKey(p);
    const stateClass = stateKey === 'pPlaying' ? 'is-playing' : 'is-paused';
    const badges = [
      p.onAir ? `<span class="badge badge-onair">${esc(t('pOnAir'))}</span>` : '',
      p.master ? `<span class="badge badge-master">${esc(t('pMaster'))}</span>` : '',
      `<span class="badge badge-state">${esc(t(stateKey))}</span>`,
    ].join('');
    const title = p.loaded === false ? t('pNoTrack') : (p.title || t('pNoMeta'));
    const artist = p.artist || '—';
    const album = p.album || '—';
    const tone = ((num - 1) % 3) + 1;
    const artData = typeof p.artDataUrl === 'string' && /^data:image\/(png|jpeg|jpg|webp);base64,/i.test(p.artDataUrl) ? p.artDataUrl : '';
    const art = artData
      ? `<div class="pc-art"><img src="${esc(artData)}" alt=""></div>`
      : `<div class="pc-art pc-art-fallback tone-${tone}" aria-label="${esc(t('pNoArt'))}"><span class="paf-grid" aria-hidden="true"></span><span class="paf-code">P—${pnum}</span><span class="paf-mark">VJ / 03</span></div>`;
    const beat = Math.max(0, Math.min(4, Number(p.beatWithinBar) || 0));
    const beatDots = Array.from({ length: 4 }, (_, i) => `<i class="${i + 1 === beat ? 'on' : ''}"></i>`).join('');
    const played = Number(p.timePlayedMs);
    const duration = Number(p.durationMs);
    const hasTimes = isFinite(played) && played >= 0 && isFinite(duration) && duration > 0;
    const pct = hasTimes ? Math.max(0, Math.min(100, (played / duration) * 100)) : 0;
    const source = p.source || '—';
    const genre = p.genre || '—';
    const key = p.key || '—';
    const trackId = p.trackId != null ? String(p.trackId).padStart(4, '0') : '—';
    return `<article class="player-card is-online ${stateClass}" data-player="${num}">
      <div class="pc-top">
        <div class="pc-id"><span class="pc-idx">PLAYER / CH—${pnum}</span><span class="lcd-slot pc-num" data-plcd="num"></span></div>
        <div class="pc-badges">${badges}</div>
      </div>
      <div class="pc-body">
        ${art}
        <div class="pc-info">
          <div class="pc-title">${esc(title)}</div>
          <div class="pc-artist">${esc(artist)}</div>
          <div class="pc-album">${esc(album)}</div>
          <div class="pc-beat"><span class="pc-beat-lbl">BEAT</span><span class="pc-beat-dots" aria-hidden="true">${beatDots}</span><span class="lcd-slot pc-beat-lcd" data-plcd="beat"></span></div>
        </div>
      </div>
      <div class="pc-tempo">
        <div class="pc-stat pc-bpm"><label>${esc(t('pBpm'))}</label><span class="lcd-slot pc-lcd-bpm" data-plcd="bpm"></span></div>
        <div class="pc-stat"><label>${esc(t('pPitch'))}</label><b>${esc(p.pitchText || (Number(p.pitch) >= 0 ? '+' : '') + Number(p.pitch || 0).toFixed(1) + '%')}</b></div>
        <div class="pc-stat pc-time"><label>${esc(t('pTime'))}</label><span class="lcd-slot pc-lcd-time" data-plcd="time"></span></div>
        <div class="pc-stat pc-remain"><label>${esc(t('pRemain'))}</label><span class="lcd-slot pc-lcd-remain" data-plcd="remain"></span></div>
      </div>
      <div class="pc-progress"><span style="width:${pct.toFixed(1)}%"></span></div>
      <div class="pc-foot">
        <span>${esc(t('pSource'))} <b>${esc(source)}</b></span>
        <span>${esc(t('pGenre'))} <b>${esc(genre)}</b></span>
        <span>${esc(t('pKey'))} <b>${esc(key)}</b></span>
        <span class="pc-trackid">${esc(t('pId'))} <b>${esc(trackId)}</b></span>
      </div>
    </article>`;
  }

  function renderPlayers() {
    if (!state) return;
    const grid = $('#playersGrid');
    if (!grid) return;
    const link = state.link || {};
    const incoming = (state.players || []).filter((p) => p && p.number >= 1 && p.number <= 6);
    const byNum = new Map(incoming.map((p) => [Number(p.number), p]));
    const online = onlinePlayers();
    const sig = JSON.stringify([state.language, online.length, incoming.map((p) => [
      p.number, p.online, p.playing, p.paused, p.cued, p.state, p.onAir, p.master, p.bpm, p.pitch, p.pitchText, p.beatWithinBar,
      p.timePlayedMs, p.durationMs, p.title, p.artist, p.album, p.genre, p.key, p.trackId, p.source, p.loaded,
      p.artDataUrl ? p.artDataUrl.length : 0,
    ])]);
    if (sig !== playersSignature) {
      playersSignature = sig;
      let html = '';
      for (let n = 1; n <= 6; n += 1) html += playerCardHtml(byNum.get(n), n - 1);
      if (link.enabled && online.length === 0) {
        html += `<div class="players-empty">${esc(t('playersEmpty'))}</div>`;
      }
      grid.innerHTML = html;
      // Initialise Tongli numeric readouts after the cards exist.
      $$('.player-card', grid).forEach((card) => {
        const num = Number(card.dataset.player);
        const p = byNum.get(num);
        const set = (key, value) => { const el = $(`[data-plcd="${key}"]`, card); if (el) setLcd(el, value); };
        set('num', playerNumber(num));
        if (!p || !p.online) return;
        set('bpm', fmtBpm(p.bpm));
        const hasTimes = isFinite(Number(p.timePlayedMs)) && Number(p.timePlayedMs) >= 0 && isFinite(Number(p.durationMs)) && Number(p.durationMs) > 0;
        set('time', hasTimes ? fmtTime(p.timePlayedMs) : '--:--');
        set('remain', hasTimes ? `-${fmtTime(Math.max(0, Number(p.durationMs) - Number(p.timePlayedMs)))}` : '--:--');
        set('beat', `${Math.max(0, Math.min(4, Number(p.beatWithinBar) || 0))}/4`);
      });
    }
    renderLink();
    renderNowPlaying();
  }

  /* ---------------------------------------------------------------- rendering: overview Now Playing */
  function nowPlayingPlayers() {
    return onlinePlayers()
      // The overview bays stay in machine order 1→2→3→4. Never promote the
      // currently playing deck: a card must not jump across the row when a
      // deck starts/stops. Missing machines are simply omitted (no blanks).
      .filter((p) => Number(p.number) >= 1 && Number(p.number) <= 4)
      .filter((p) => p.playing || p.state === 'playing' || p.paused || p.cued || p.loaded === true || p.title || p.artist)
      .sort((a, b) => Number(a.number) - Number(b.number));
  }

  function nowPlayingArtHtml(p, num) {
    const artData = typeof p.artDataUrl === 'string' && /^data:image\/(png|jpeg|jpg|webp);base64,/i.test(p.artDataUrl) ? p.artDataUrl : '';
    if (artData) return `<div class="np-art"><img src="${esc(artData)}" alt=""></div>`;
    const tone = ((num - 1) % 3) + 1;
    return `<div class="np-art pc-art-fallback tone-${tone}" aria-label="${esc(t('pNoArt'))}"><span class="paf-grid" aria-hidden="true"></span><span class="paf-code">P—${playerNumber(num)}</span><span class="paf-mark">VJ / 03</span></div>`;
  }

  function nowPlayingCardHtml(p) {
    const num = Number(p.number) || 1;
    const stateKey = playerStateKey(p);
    const playing = stateKey === 'pPlaying';
    const badges = [
      p.onAir ? `<span class="badge badge-onair">${esc(t('pOnAir'))}</span>` : '',
      p.master ? `<span class="badge badge-master">${esc(t('pMaster'))}</span>` : '',
      `<span class="badge badge-state">${esc(t(stateKey))}</span>`,
    ].join('');
    const title = p.loaded === false ? t('npNoTrack') : (p.title || t('pNoMeta'));
    const artist = p.artist || '—';
    const source = p.source || '—';
    const played = Number(p.timePlayedMs);
    const duration = Number(p.durationMs);
    const hasTimes = isFinite(played) && played >= 0 && isFinite(duration) && duration > 0;
    const pct = hasTimes ? Math.max(0, Math.min(100, (played / duration) * 100)) : 0;
    return `<article class="np-card ${playing ? 'is-playing' : 'is-paused'}" data-np-player="${num}">
      ${nowPlayingArtHtml(p, num)}
      <div class="np-body">
        <div class="np-head">
          <div class="np-player"><span class="np-playcode">PLAYER / CH</span><span class="lcd-slot np-pnum" data-nplcd="num"></span></div>
          <div class="np-badges">${badges}</div>
        </div>
        <div class="np-title">${esc(title)}</div>
        <div class="np-artist">${esc(artist)}</div>
        <div class="np-deck">
          <div class="np-stat"><label>${esc(t('pBpm'))}</label><span class="lcd-slot np-bpm" data-nplcd="bpm"></span></div>
          <div class="np-stat"><label>${esc(t('pTime'))} / ${esc(t('pRemain'))}</label><div class="np-times"><span class="lcd-slot np-time" data-nplcd="time"></span><span class="np-slash">/</span><span class="lcd-slot np-remain" data-nplcd="remain"></span></div></div>
          <span class="np-source">${esc(t('pSource'))} · ${esc(source)}</span>
        </div>
        <div class="np-progress"><span style="width:${pct.toFixed(1)}%"></span></div>
      </div>
    </article>`;
  }

  function renderNowPlaying() {
    if (!state) return;
    const grid = $('#nowPlayingGrid');
    if (!grid) return;
    const link = state.link || {};
    const active = nowPlayingPlayers();
    const online = onlinePlayers();
    const count = $('#nowPlayingPanel [data-np-count]');
    if (count) setLcd(count, String(active.length).padStart(2, '0'));
    const sig = JSON.stringify([state.language, link.enabled, link.listening, link.error, online.length, active.map((p) => [
      p.number, p.state, p.playing, p.onAir, p.master, p.bpm, p.pitchText, p.beatWithinBar,
      p.timePlayedMs, p.durationMs, p.title, p.artist, p.loaded, p.source, p.artDataUrl ? p.artDataUrl.length : 0,
    ])]);
    if (sig === nowPlayingSignature) return;
    nowPlayingSignature = sig;
    if (!active.length) {
      let tag = 'LINK OFF';
      let text = t('npEmptyOff');
      if (link.error) { tag = 'LINK ERROR'; text = `${t('linkError')} · ${link.error}`; }
      else if (link.enabled && !online.length) { tag = 'WAITING'; text = t('npEmptyWaiting'); }
      else if (link.enabled) { tag = 'NO TRACK'; text = t('npOnlineIdle'); }
      grid.innerHTML = `<div class="np-empty"><span class="np-empty-tag">${esc(tag)}</span><span class="np-empty-text">${esc(text)}</span><button type="button" class="text-btn np-empty-link" data-action="go-players">${esc(t('npOpenPlayers'))} →</button></div>`;
      return;
    }
    grid.innerHTML = active.map(nowPlayingCardHtml).join('');
    $$('.np-card', grid).forEach((card) => {
      const num = Number(card.dataset.npPlayer);
      const p = active.find((x) => Number(x.number) === num);
      const set = (key, value) => { const el = $(`[data-nplcd="${key}"]`, card); if (el) setLcd(el, value); };
      set('num', playerNumber(num));
      if (!p) return;
      set('bpm', fmtBpm(p.bpm));
      const hasTimes = isFinite(Number(p.timePlayedMs)) && Number(p.timePlayedMs) >= 0 && isFinite(Number(p.durationMs)) && Number(p.durationMs) > 0;
      set('time', hasTimes ? fmtTime(p.timePlayedMs) : '--:--');
      set('remain', hasTimes ? `-${fmtTime(Math.max(0, Number(p.durationMs) - Number(p.timePlayedMs)))}` : '--:--');
    });
  }

  /* ---------------------------------------------------------------- rendering: logs */
  function renderLogs() {
    $$('[data-log]').forEach((el) => {
      const limit = Number(el.dataset.logLimit) || 0;
      const items = limit > 0 ? logs.slice(-limit) : logs;
      if (!items.length) {
        el.innerHTML = `<div class="log-empty">${esc(t('logEmpty') || '—')}</div>`;
      } else {
        el.innerHTML = items.map((item) => {
          const entry = typeof item === 'string' ? { t: '', text: item } : (item || {});
          return `<div class="log-line"><span class="log-time">${esc(entry.t || '--:--:--')}</span><span class="log-text">${esc(entry.text || '')}</span></div>`;
        }).join('');
      }
      el.scrollTop = el.scrollHeight;
    });
    ['#logCount', '#logCountArchive', '#logCountDecode'].forEach((sel) => {
      const el = $(sel); if (el) el.textContent = String(logs.length);
    });
  }

  function pushLog(text) {
    logs.push({ t: stampNow(), text: String(text) });
    if (logs.length > 500) logs.splice(0, logs.length - 500);
    renderLogs();
  }

  function render() {
    if (!state) return;
    applyI18n();
    renderDevices();
    renderSession();
    renderBattery();
    renderLibrary();
    renderVisual();
    renderPlayers();
    renderLogs();
    renderUpdate();
    const lc = $('#logCount'); if (lc) lc.textContent = String(logs.length);
    setPage(currentPage, false);
  }

  /* ---------------------------------------------------------------- state mutations (demo + bridge shared) */
  function assignState(next) {
    if (!next) return;
    state = next;
    state.prefs = state.prefs || {};
    state.devices = state.devices || [];
    state.battery = state.battery || { curId: -1, curBar: 0, candId: -1, candBar: 0, ev: 0, conf: 0 };
    state.link = state.link || { enabled: false, listening: false, error: '', node: '', interface: '', interfaces: [] };
    state.players = state.players || [];
    state.update = state.update || { status: 'idle', current: state.version || '3.0.1', latest: state.version || '3.0.1' };
  }

  function afterState(next) {
    const prevLang = (state && state.language) || null;
    assignState(next);
    if (state.language && (state.language !== prevLang || root.lang !== (state.language === 'en' ? 'en' : 'zh-CN'))) {
      root.lang = state.language === 'en' ? 'en' : 'zh-CN';
      $$('[data-lang]').forEach((b) => b.classList.toggle('is-on', b.dataset.lang === state.language));
    }
    if (demo && !state.running) paintLevel(0);
    render();
  }

  function handleMessage(msg) {
    if (!msg || typeof msg !== 'object') return;
    if (msg.type === 'init') {
      logs = Array.isArray(msg.logs) ? msg.logs.slice() : [];
      afterState(msg.state);
      renderLogs();
      if (!demo) post({ type: 'uiReady' });
    } else if (msg.type === 'state') {
      afterState(msg.state);
    } else if (msg.type === 'log') {
      const entry = msg.entry || {};
      logs.push({ t: entry.t || stampNow(), text: entry.text || '' });
      if (logs.length > 500) logs.splice(0, logs.length - 500);
      renderLogs();
    } else if (msg.type === 'level') {
      paintLevel(msg.value, msg.bins);
    } else if (msg.type === 'battery') {
      if (state) { state.battery = msg.battery || state.battery; renderBattery(); renderSession(); }
    } else if (msg.type === 'players') {
      if (state) {
        if (msg.link) state.link = msg.link;
        if (msg.players) state.players = msg.players;
        renderPlayers();
        renderLink();
        renderSession();
      }
    } else if (msg.type === 'windowState') {
      setMaximized(!!msg.maximized);
    } else if (msg.type === 'toast') {
      toast(msg.text || '', msg.level || 'info');
    } else if (msg.type === 'update') {
      if (state) {
        state.update = msg.update || state.update;
        renderUpdate();
      }
    }
  }

  /* ---------------------------------------------------------------- preferences UI */
  function flushPrefs() {
    prefTimer = 0;
    if (!pendingPatch) return;
    const patch = pendingPatch; pendingPatch = null;
    if (!demo) post({ type: 'setPrefs', patch });
    else { renderVisual(); renderSession(); }
  }
  function queuePrefs(patch) {
    if (!state) return;
    Object.assign(state.prefs, patch);
    pendingPatch = Object.assign(pendingPatch || {}, patch);
    clearTimeout(prefTimer);
    prefTimer = setTimeout(flushPrefs, 70);
    renderVisual();
    renderSession();
  }
  function sendPrefs(patch) {
    if (!state) return;
    Object.assign(state.prefs, patch);
    if (!demo) post({ type: 'setPrefs', patch });
    render();
  }

  function rangePatch(key, raw) {
    const n = Number(raw);
    if (key === 'overlay') return { bgOverlayDepth: Math.max(0, Math.min(1, n / 100)) };
    if (key === 'logoStandby') return { logoSizeStandby: Math.max(0.3, Math.min(1.5, n / 100)) };
    if (key === 'logoPlaying') return { logoSizePlaying: Math.max(0.05, Math.min(0.8, n / 100)) };
    return null;
  }
  function rangeOut(key, raw) {
    const n = Number(raw);
    if (key === 'overlay') return `${Math.round(n)}%`;
    return `${(n / 100).toFixed(2)}×`;
  }

  /* ---------------------------------------------------------------- modal + toast */
  function openModal(opts, onConfirm) {
    const layer = $('#modalLayer');
    if (!layer) return;
    modalCallback = onConfirm || null;
    const k = $('#modalKicker'); const ti = $('#modalTitle'); const bo = $('#modalBody'); const cf = $('#modalConfirm');
    if (k) k.textContent = opts.kicker || '';
    if (ti) ti.textContent = opts.title || '';
    if (bo) bo.textContent = opts.body || '';
    if (cf) {
      const label = $('span', cf); if (label) label.textContent = opts.confirm || '';
    }
    layer.hidden = false;
    setTimeout(() => { const btn = opts.danger === false ? $('#modalCancel') : $('#modalConfirm'); if (btn) btn.focus(); }, 20);
  }
  function closeModal() {
    const layer = $('#modalLayer'); if (layer) layer.hidden = true;
    modalCallback = null;
  }
  function confirmModal() {
    const cb = modalCallback; closeModal(); if (cb) cb();
  }

  function toast(text, level) {
    const host = $('#toasts'); if (!host || !text) return;
    const el = document.createElement('div');
    el.className = `toast toast-${level || 'info'}`;
    el.innerHTML = `<i class="toast-mark" aria-hidden="true"></i><span>${esc(text)}</span>`;
    host.appendChild(el);
    setTimeout(() => el.classList.add('is-out'), 3200);
    setTimeout(() => { if (el.parentNode) el.parentNode.removeChild(el); }, 3600);
  }

  /* ---------------------------------------------------------------- GitHub Releases auto update */
  function formatBytes(n) {
    const v = Number(n) || 0;
    if (v <= 0) return '—';
    if (v >= 1048576) return (v / 1048576).toFixed(1) + ' MB';
    if (v >= 1024) return Math.round(v / 1024) + ' KB';
    return v + ' B';
  }
  function releaseText(md) {
    let s = String(md || '').replace(/\r\n/g, '\n');
    s = s.replace(/^#{1,6}\s*/gm, '')
      .replace(/!\[[^\]]*\]\([^)]*\)/g, '')
      .replace(/\[([^\]]+)\]\(([^)]+)\)/g, '$1')
      .replace(/`([^`]+)`/g, '$1')
      .replace(/\*\*([^*]+)\*\*/g, '$1')
      .replace(/__([^_]+)__/g, '$1')
      .replace(/^\s*>\s?/gm, '')
      .replace(/^\s*[-*_]{3,}\s*$/gm, '')
      .replace(/^\s*[-*+]\s+/gm, '• ')
      .trim();
    return s || t('updNotesEmpty');
  }
  function renderUpdate() {
    const u = (state && state.update) || {};
    const status = u.status || 'idle';
    const latest = u.latest || (state && state.version) || '3.0.1';
    const current = u.current || (state && state.version) || '3.0.1';
    const versionEl = $('#railVersion');
    if (versionEl) versionEl.textContent = current;
    const railEl = $('#railUpdate');
    const railBtn = $('#updateOpen');
    let railText = 'CHECK';
    let railClass = '';
    if (status === 'checking') { railText = '…'; railClass = 'is-busy'; }
    else if (status === 'upToDate') { railText = 'OK'; }
    else if (status === 'available') { railText = `v${latest} ↓`; railClass = 'is-available'; }
    else if (status === 'downloading') { railText = `v${latest} ${Math.round((Number(u.progress) || 0) * 100)}%`; railClass = 'is-busy'; }
    else if (status === 'ready') { railText = `v${latest} READY`; railClass = 'is-ready'; }
    else if (status === 'error') { railText = 'RETRY'; railClass = 'is-error'; }
    else if (status === 'applying') { railText = 'APPLYING…'; railClass = 'is-busy'; }
    if (railEl) railEl.textContent = railText;
    if (railBtn) {
      railBtn.classList.toggle('is-busy', railClass === 'is-busy');
      railBtn.classList.toggle('is-available', railClass === 'is-available');
      railBtn.classList.toggle('is-ready', railClass === 'is-ready');
      railBtn.classList.toggle('is-error', railClass === 'is-error');
    }
    const curEl = $('#updCurrent'); if (curEl) curEl.textContent = current;
    const latEl = $('#updLatest'); if (latEl) latEl.textContent = latest ? 'v' + latest : '—';
    const modeEl = $('#updMode'); if (modeEl) modeEl.textContent = u.installed ? 'INSTALLED · UAC' : 'PORTABLE';
    const p = Math.max(0, Math.min(1, Number(u.progress) || 0));
    const pct = Math.round(p * 100);
    let statusText = '';
    if (status === 'idle') statusText = t('updStatusIdle');
    else if (status === 'checking') statusText = t('updStatusChecking');
    else if (status === 'upToDate') {
      statusText = t('updStatusUpToDate').replace('{version}', current);
      if (latest && latest !== current) statusText += ` · GitHub latest v${latest}`;
    }
    else if (status === 'available') statusText = t('updStatusAvailable').replace('{version}', latest);
    else if (status === 'downloading') statusText = t('updStatusDownloading').replace('{version}', latest);
    else if (status === 'ready') statusText = t('updStatusReady').replace('{version}', latest);
    else if (status === 'applying') statusText = t('updStatusApplying');
    else if (status === 'error') statusText = t('updStatusError') + (u.error ? ' · ' + u.error : '');
    else statusText = t('updStatusUnknown');
    const statusEl = $('#updStatus');
    if (statusEl) {
      statusEl.textContent = statusText;
      statusEl.classList.toggle('is-error', status === 'error');
      statusEl.classList.toggle('is-ready', status === 'ready');
    }
    const trackEl = $('#updTrack');
    if (trackEl) {
      trackEl.classList.toggle('is-ready', status === 'ready');
      trackEl.classList.toggle('is-error', status === 'error');
    }
    const barEl = $('#updBar');
    if (barEl) {
      const w = status === 'ready' || status === 'applying' ? 100
        : status === 'downloading' || status === 'available' ? pct
        : status === 'error' ? 100 : 0;
      barEl.style.width = `${w}%`;
    }
    const pctEl = $('#updPct');
    if (pctEl) {
      if (status === 'downloading' && Number(u.assetSize) > 0) {
        pctEl.textContent = `${pct}% · ${formatBytes(u.downloaded)} / ${formatBytes(u.assetSize)}`;
      } else if (status === 'ready' && Number(u.assetSize) > 0) {
        pctEl.textContent = `100% · ${formatBytes(u.assetSize)}`;
      } else if (status === 'error') {
        pctEl.textContent = '';
      } else {
        pctEl.textContent = '';
      }
    }
    const notesWrap = $('#updNotesWrap');
    const notesEl = $('#updNotes');
    const hasNotes = !!(u.notes && String(u.notes).trim()) && ['available', 'downloading', 'ready', 'applying', 'error'].includes(status);
    if (notesWrap) notesWrap.hidden = !hasNotes;
    if (notesEl && hasNotes) notesEl.textContent = releaseText(u.notes);
    const assetEl = $('#updAsset');
    if (assetEl) assetEl.textContent = u.assetName ? `${u.assetName} · ${formatBytes(u.assetSize)}${u.sha256 ? ' · SHA-256' : ''}` : '—';
    const checkEl = $('#updCheck');
    if (checkEl) checkEl.disabled = ['checking', 'available', 'downloading', 'applying'].includes(status);
    const applyEl = $('#updApply');
    if (applyEl) applyEl.hidden = status !== 'ready';
  }
  function openUpdateModal() {
    const layer = $('#updateLayer');
    if (!layer) return;
    layer.hidden = false;
    renderUpdate();
    const u = (state && state.update) || {};
    if (!demo && (!u.status || u.status === 'idle')) post({ type: 'updateCheck' });
    if (demo) toast(t('toastDemo'), 'info');
  }
  function closeUpdateModal() {
    const layer = $('#updateLayer');
    if (layer) layer.hidden = true;
  }
  function confirmApplyUpdate() {
    const u = (state && state.update) || {};
    if (u.status !== 'ready' || demo) return;
    openModal({
      kicker: 'SYSTEM UPDATE // RESTART REQUIRED',
      title: t('updConfirmTitle').replace('{version}', u.latest || ''),
      body: t('updConfirmBody'),
      confirm: t('updConfirmGo'),
      danger: false,
    }, () => post({ type: 'updateApply' }));
  }

  /* ---------------------------------------------------------------- window chrome */
  let maximized = false;
  function setMaximized(v) {
    maximized = !!v;
    document.body.classList.toggle('is-maximized', maximized);
    const btn = $('#winMax');
    if (btn) {
      btn.setAttribute('aria-label', maximized ? 'Restore' : 'Maximize');
      btn.innerHTML = maximized
        ? '<svg viewBox="0 0 12 12" aria-hidden="true"><rect x="2" y="4" width="6" height="6"/><path d="M4 4V2h6v6H8"/></svg>'
        : '<svg viewBox="0 0 12 12" aria-hidden="true"><rect x="2.2" y="2.2" width="7.6" height="7.6"/></svg>';
    }
  }
  function windowAction(action, extra) {
    if (action === 'maximize') {
      if (demo) { setMaximized(!maximized); return; }
      post({ type: 'window', action: 'maximize' });
      return;
    }
    if (action === 'drag' || action === 'resize') {
      if (!demo) post(Object.assign({ type: 'window', action }, extra || {}));
      return;
    }
    if (!demo) post(Object.assign({ type: 'window', action }, extra || {}));
  }

  /* ---------------------------------------------------------------- actions */
  function openReindexModal() {
    if (!state) return;
    openModal({
      kicker: t('modalReindexKicker'),
      title: t('modalReindexTitle'),
      body: t('modalReindexBody'),
      confirm: t('confirmPurge'),
    }, () => {
      if (demo) {
        state.songCount = 0; state.dbExists = false; state.indexResult = null;
        pushLog('[ui] force re-analyze (preview): fingerprint index cleared');
        render(); return;
      }
      post({ type: 'reindex' });
    });
  }

  function handleAction(action) {
    if (!state) return;
    if (action === 'open-update') { openUpdateModal(); return; }
    if (action === 'toggle-viz') {
      if (demo) {
        state.running = !state.running;
        if (state.running) {
          state.indexResult = state.indexResult || null;
          state.battery = { curId: 18, curBar: 7, candId: 11, candBar: 4, ev: 4, conf: 0.412 };
          pushLog('[ui] visualizer session started (preview data)');
        } else {
          state.battery = { curId: -1, curBar: 0, candId: -1, candBar: 0, ev: 0, conf: 0 };
          paintLevel(0);
          pushLog('[ui] visualizer session stopped');
        }
        render();
      } else post({ type: 'toggle-viz' });
      return;
    }
    if (action === 'toggle-link') {
      if (demo) {
        state.link.enabled = !state.link.enabled;
        state.link.listening = state.link.enabled;
        if (!state.link.enabled) state.link.error = '';
        pushLog(state.link.enabled ? '[link] ProDJ Link monitor started (preview data)' : '[link] ProDJ Link monitor stopped');
        renderPlayers(); renderLink(); renderSession(); renderLogs();
      } else post({ type: 'toggle-link' });
      return;
    }
    if (action === 'refresh-devices') {
      if (demo) { pushLog('[ui] audio devices refreshed (preview)'); return; }
      post({ type: 'refresh-devices' }); return;
    }
    if (action === 'analyze') {
      if (demo) { toast(t('toastDemo'), 'info'); return; }
      post({ type: 'analyze' }); return;
    }
    if (action === 'cancel-index') {
      if (demo) { toast(t('toastDemo'), 'info'); return; }
      post({ type: 'cancel-analysis' }); return;
    }
    if (action === 'reindex') { openReindexModal(); return; }
    if (action === 'browse-music') {
      if (demo) { toast(t('toastDemo'), 'info'); return; }
      post({ type: 'browse', target: 'musicDir' }); return;
    }
    if (action === 'browse-standby') {
      if (demo) { toast(t('toastDemo'), 'info'); return; }
      post({ type: 'browse', target: 'standby' }); return;
    }
    if (action === 'browse-bg') {
      if (demo) { toast(t('toastDemo'), 'info'); return; }
      post({ type: 'browse', target: 'bgVideo' }); return;
    }
    if (action === 'clear-bg') { sendPrefs({ bgVideoPath: '' }); return; }
    if (action === 'clear-standby') { sendPrefs({ standbyPath: '' }); return; }
    if (action === 'open-data') {
      if (demo) { toast(t('toastDemo'), 'info'); return; }
      post({ type: 'openPath', target: 'dataDir' }); return;
    }
    if (action === 'open-music') {
      if (demo) { toast(t('toastDemo'), 'info'); return; }
      post({ type: 'openPath', target: 'musicDir' }); return;
    }
    if (action === 'clear-view') { logs = []; renderLogs(); return; }
    if (action === 'go-archive') { setPage('archive'); return; }
    if (action === 'go-visual') { setPage('visual'); return; }
    if (action === 'go-decode') { setPage('decode'); return; }
    if (action === 'go-players') { setPage('players'); return; }
  }

  /* ---------------------------------------------------------------- event wiring */
  function wireEvents() {
    document.addEventListener('click', (e) => {
      const nav = e.target.closest('[data-nav]');
      if (nav) { setPage(nav.dataset.nav); return; }
      const langBtn = e.target.closest('[data-lang]');
      if (langBtn) { setLanguage(langBtn.dataset.lang, true); return; }
      const winBtn = e.target.closest('[data-window]');
      if (winBtn) { windowAction(winBtn.dataset.window); return; }
      const modalCancel = e.target.closest('[data-modal-cancel]');
      if (modalCancel) { closeModal(); return; }
      if (e.target.closest('#modalConfirm')) { confirmModal(); return; }
      const updBtn = e.target.closest('[data-update-action]');
      if (updBtn) {
        const act = updBtn.dataset.updateAction;
        if (act === 'check') {
          if (demo) toast(t('toastDemo'), 'info');
          else post({ type: 'updateCheck' });
        } else if (act === 'apply') {
          confirmApplyUpdate();
        } else if (act === 'page') {
          if (demo) window.open('https://github.com/ichiryu0021/VJVision/releases', '_blank');
          else post({ type: 'updateOpenPage' });
        }
        return;
      }
      if (e.target.closest('[data-update-close]')) { closeUpdateModal(); return; }
      const resetBtn = e.target.closest('[data-reset]');
      if (resetBtn) {
        const key = resetBtn.dataset.reset;
        if (key === 'logoStandby') sendPrefs({ logoSizeStandby: 1.0 });
        else if (key === 'logoPlaying') sendPrefs({ logoSizePlaying: 0.30 });
        return;
      }
      const swatch = e.target.closest('[data-color-swatch]');
      if (swatch) { sendPrefs({ bgColor: swatch.dataset.colorSwatch }); return; }
      const seg = e.target.closest('[data-set] > button[data-value]');
      if (seg) {
        const parent = seg.parentElement;
        const key = parent.dataset.set;
        const val = Number(seg.dataset.value);
        if (['bgMode', 'vizMode', 'fxTexture', 'performanceMode'].includes(key) && Number.isFinite(val)) {
          sendPrefs({ [key]: val });
        }
        return;
      }
      const actionBtn = e.target.closest('[data-action]');
      if (actionBtn) { handleAction(actionBtn.dataset.action); return; }
      // Clicking the dim backdrop behind the dialog closes it.
      if (e.target.id === 'modalLayer') closeModal();
    });

    $$('[data-device-select]').forEach((select) => {
      select.addEventListener('change', () => {
        if (!state) return;
        if (state.running) { select.value = state.prefs.deviceId || ''; toast(t('toastDeviceLocked'), 'warn'); return; }
        const id = select.value || '';
        const dev = (state.devices || []).find((d) => (d.id || '') === id);
        sendPrefs({ deviceId: id, deviceIdx: dev ? dev.index : -1 });
      });
    });

    $$('[data-link-interface]').forEach((select) => {
      select.addEventListener('change', () => {
        if (!state) return;
        state.link.interface = select.value || '';
        if (!demo) post({ type: 'set-link-interface', interface: state.link.interface });
      });
    });

    $$('[data-range]').forEach((range) => {
      range.addEventListener('input', () => {
        if (!state) return;
        const key = range.dataset.range;
        const patch = rangePatch(key, range.value);
        if (!patch) return;
        $$(`[data-out="${key}"]`).forEach((el) => { el.textContent = rangeOut(key, range.value); });
        Object.assign(state.prefs, patch);
        pendingPatch = Object.assign(pendingPatch || {}, patch);
        clearTimeout(prefTimer);
        prefTimer = setTimeout(flushPrefs, 70);
        renderVisual();
        renderPlayers();
      });
    });

    const colorInput = $('[data-color-input]');
    if (colorInput) colorInput.addEventListener('input', () => {
      if (!state) return;
      const hex = /^#[0-9a-fA-F]{6}$/.test(colorInput.value) ? colorInput.value : '#000000';
      $$('[data-color-preview]').forEach((el) => { el.style.background = hex; });
      $$('[data-color-hex]').forEach((el) => { el.textContent = hex.toUpperCase(); });
      queuePrefs({ bgColor: hex });
    });

    const musicInput = $('[data-music-input]');
    if (musicInput) musicInput.addEventListener('change', () => {
      if (!state || state.indexing) return;
      const v = musicInput.value.trim();
      if (v !== (state.prefs.musicDir || '')) sendPrefs({ musicDir: v });
    });
$$('[data-path-input]').forEach((input) => {
      input.addEventListener('change', () => {
        if (!state) return;
        const v = input.value.trim();
        if (input.dataset.pathInput === 'standby') {
          if (v !== (state.prefs.standbyPath || '')) sendPrefs({ standbyPath: v });
        } else {
          if (v !== (state.prefs.bgVideoPath || '')) sendPrefs({ bgVideoPath: v });
        }
});

const djNameInput = $('#djNameInput');
if (djNameInput) {
  // Allow a single space between words while typing (so "DJ KOOL" is
  // possible); leading spaces / repeats are cleaned, trailing space is kept
  // during typing and trimmed on blur/save.
  const cleanDjTyping = (raw) => String(raw || '').toUpperCase().replace(/[^A-Z0-9 ]/g, '').replace(/ {2,}/g, ' ').replace(/^ +/, '').slice(0, 20);
  const cleanDj = (raw) => cleanDjTyping(raw).trim();
  djNameInput.addEventListener('input', () => {
    if (!state) return;
    const raw = djNameInput.value;
    const v = cleanDjTyping(raw);
    if (raw !== v) {
      const pos = Math.max(0, (djNameInput.selectionStart || v.length) - (raw.length - v.length));
      djNameInput.value = v;
      try { djNameInput.setSelectionRange(pos, pos); } catch (e) {}
    }
    const send = v.trim();
    if (send && send !== (state.prefs.djName || 'VJVISION')) queuePrefs({ djName: send });
  });
  djNameInput.addEventListener('blur', () => {
    if (!state) return;
    const v = cleanDj(djNameInput.value) || 'VJVISION';
    djNameInput.value = v;
    if (v !== (state.prefs.djName || '')) sendPrefs({ djName: v });
  });
  djNameInput.addEventListener('keydown', (e) => { if (e.key === 'Enter') djNameInput.blur(); });
}
      input.addEventListener('keydown', (e) => { if (e.key === 'Enter') input.blur(); });
    });

    document.addEventListener('keydown', (e) => {
      if (e.key === 'Escape') {
        const layer = $('#modalLayer');
        if (layer && !layer.hidden) { closeModal(); return; }
        const upd = $('#updateLayer');
        if (upd && !upd.hidden) { closeUpdateModal(); return; }
      }
    });

    const titlebar = $('#titlebar');
    if (titlebar) {
      titlebar.addEventListener('mousedown', (e) => {
        if (e.button !== 0) return;
        if (e.target.closest('button,input,select,a,.lang-switch,.tb-preview')) return;
        if (maximized) return;
        windowAction('drag');
      });
      titlebar.addEventListener('dblclick', (e) => {
        if (e.target.closest('button,input,select,a,.lang-switch,.tb-preview')) return;
        windowAction('maximize');
      });
    }
    $$('.rz').forEach((grip) => {
      grip.addEventListener('mousedown', (e) => {
        if (e.button !== 0 || maximized) return;
        e.preventDefault();
        windowAction('resize', { edge: grip.dataset.edge });
      });
    });
    window.addEventListener('resize', () => { /* WebView2 resizes itself; CSS handles the rest. */ });
  }

  /* ---------------------------------------------------------------- demo data */
  function offsetTime(sec) {
    const d = new Date(Date.now() + sec * 1000);
    const p = (n) => String(n).padStart(2, '0');
    return `${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())}`;
  }
  function demoTracks() {
    return [
      { number: 1, online: true, loaded: true, playing: true, paused: false, cued: false, state: 'playing', onAir: true, master: true,
        title: 'PHANTOM CIRCUIT', artist: 'KAIRO', album: 'SIGNAL / 03', genre: 'TECHNO', key: '8A', bpm: 128.0, pitch: 0.0, beatWithinBar: 2,
        timePlayedMs: 161000, durationMs: 324000, trackId: 218, source: 'USB 2', artDataUrl: '' },
      { number: 2, online: true, loaded: true, playing: false, paused: true, cued: true, state: 'cued', onAir: false, master: false,
        title: 'NEON RAIN', artist: 'LUMEN', album: 'AFTERIMAGE', genre: 'MELODIC HOUSE', key: '5A', bpm: 124.0, pitch: 0.4, beatWithinBar: 1,
        timePlayedMs: 47000, durationMs: 362000, trackId: 67, source: 'SD 1', artDataUrl: '' },
      { number: 3, online: true, loaded: true, playing: true, paused: false, cued: false, state: 'playing', onAir: false, master: false,
        title: 'GLASS HORIZON', artist: 'AKIRA', album: 'NORTHBOUND', genre: 'PROGRESSIVE', key: '11A', bpm: 132.0, pitch: -0.2, beatWithinBar: 3,
        timePlayedMs: 92000, durationMs: 276000, trackId: 143, source: 'USB 1', artDataUrl: '' },
    ];
  }
  function loadDemo() {
    root.dataset.demo = '1';
    const params = new URLSearchParams(location.search);
    const lang = params.get('lang') === 'en' ? 'en' : 'zh';
    const page = VALID_PAGES.includes(params.get('page')) ? params.get('page') : 'overview';
    currentPage = page;
    assignState({
      version: '3.0.1', language: lang,
      dataDir: 'D:\\DJ\\VJVision\\data',
      dbPath: 'D:\\DJ\\VJVision\\data\\VJVision.db', dbExists: true, songCount: 38,
      devices: [
        { index: 0, id: '{0.0.0.00000000}.{a1b2c3d4-0001-4c4c-9b9b-000000000001}', name: '扬声器 · Realtek Audio', shortName: 'Realtek Audio', isLoopback: true },
        { index: 1, id: '{0.0.0.00000000}.{a1b2c3d4-0002-4c4c-9b9b-000000000002}', name: 'USB Audio DAC', shortName: 'USB Audio DAC', isLoopback: true },
        { index: 2, id: '{0.0.1.00000000}.{a1b2c3d4-0003-4c4c-9b9b-000000000003}', name: '线路输入 · Line In', shortName: 'Line In', isLoopback: false },
      ],
      prefs: {
        deviceId: '', deviceIdx: -1,
        musicDir: 'D:\\DJ\\LIBRARY\\MAIN SET',
        standbyPath: 'D:\\DJ\\MEDIA\\standby_mark.png',
        bgVideoPath: 'D:\\DJ\\MEDIA\\bg_loop.mp4',
        bgMode: 1, bgColor: '#0b0d10', bgOverlayDepth: 0.62,
        fxTexture: 2, performanceMode: 0, vizMode: 0,
        logoSizeStandby: 1.0, logoSizePlaying: 0.30,
        language: lang,
      },
      indexing: false, cancelling: false, indexProgress: { done: 0, total: 0, info: '' }, indexResult: null,
      running: true,
      battery: { curId: 18, curBar: 7, candId: 11, candBar: 4, ev: 4, conf: 0.412 },
      link: {
        enabled: true, listening: true, error: '', node: '192.0.2.24', interface: '',
        interfaces: [{ id: '', name: 'AUTO / 自动' }, { id: 'eth0', name: 'Intel Ethernet I226-V' }],
      },
      players: demoTracks(),
    });
    logs = [
      { t: offsetTime(-16), text: 'VJVision control panel ready. Data folder: D:\\DJ\\VJVision\\data' },
      { t: offsetTime(-14), text: '[viz] WebView2 visualizer loaded: viz/index.html' },
      { t: offsetTime(-12), text: '[engine] Tentative candidate: song 18 (bar 6/10, conf 0.312)' },
      { t: offsetTime(-11), text: '[engine] CONFIRMED: song 18 (bar 10/10, offset 74.2s)' },
      { t: offsetTime(-9), text: '[engine] MixHold: candidate song 11 (bar 4/10, conf 0.412)' },
      { t: offsetTime(-8), text: '[link] ProDJ Link listening on UDP 50000/50002 — 3 players found' },
      { t: offsetTime(-6), text: '[link] P1 metadata: "PHANTOM CIRCUIT" / KAIRO [TECHNO, 8A, 128.0 BPM]' },
      { t: offsetTime(-4), text: '[link] P2 metadata: "NEON RAIN" / LUMEN [MELODIC HOUSE, 5A, 124.0 BPM]' },
    ];
    root.lang = lang === 'en' ? 'en' : 'zh-CN';
    $$('[data-lang]').forEach((b) => b.classList.toggle('is-on', b.dataset.lang === lang));
    applyI18n();
    setPage(page, false);
    render();
    paintLevel(0.62);
    initDemoLevelTicker();
  }

  /* ---------------------------------------------------------------- boot */
  function boot() {
    const params = new URLSearchParams(location.search);
    if (params.get('demo') === '1') demo = true;
    if (bridge && !demo) {
      window.addEventListener('error', (e) => post({ type: 'jsError', detail: `${e.message} @ ${e.filename}:${e.lineno}` }));
      window.addEventListener('unhandledrejection', (e) => post({ type: 'jsError', detail: `unhandled: ${e.reason}` }));
    }
    const badge = $('#previewBadge'); if (badge) badge.hidden = !demo;
    initMeters();
    wireEvents();
    tickClock();
    clockTimer = setInterval(tickClock, 250);
    if (demo) {
      loadDemo();
    } else {
      root.lang = 'zh-CN';
      applyI18n(); setPage('overview', false);
      window.chrome.webview.addEventListener('message', (ev) => handleMessage(ev.data));
      post({ type: 'ready' });
    }
  }

  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
  else boot();
})();
