/* VJVision 3.0 Windows/WKWebView hybrid adapter.
 *
 * The playing visual system is the macOS archive-visual front-end
 * (viz.js: window.VJViz.update). WebVizSink pushes the Windows protocol
 * (settings / track / status / frame / windowState) over WebView2's
 * in-process chrome.webview bridge. This adapter translates both ways:
 *   - C++ posts settings/track/status/frame -> build snapshot -> VJViz.update
 *   - VJViz native messages (webkit.messageHandlers.vjViz) -> WebViewHost window actions
 *   - local /__media/* resources -> data URLs for the macOS page (cover, standby, background)
 * It is inert when opened in a normal browser (Edge demo); the Mac page's own
 * demo mode then runs unchanged.
 */
(function () {
  'use strict';
  var wv = window.chrome && window.chrome.webview;
  if (!wv || typeof wv.postMessage !== 'function') return;

  function send(msg) {
    try { wv.postMessage(msg); } catch (e) {}
  }
  function report(scope, message) {
    send({ type: 'jsError', detail: String(scope || 'win_adapter') + ': ' + String(message || '') });
  }

  var fullscreen = false;
var S = {
  settings: {
  bgColor: '#000000', bgMode: 0, bgOverlayDepth: 0.5,
  vizMode: 0, fxTexture: -1, performanceMode: 0,
  djName: 'VJVISION',
  logoSizeStandby: 1.0, logoSizePlaying: 0.3,
      standby: { present: false, rev: 0 },
      background: { present: false, rev: 0, video: false }
    },
    track: { hasTrack: false, title: '', artist: '', album: '', hasCover: false, coverRev: 0, confidence: 0, tentative: false },
    status: 'standby',
    peak: 0,
    beat: 0,
    bins: new Array(64).fill(0)
  };
  var coverKey = '';
  var coverUrl = '';
  var standbyKey = '';
  var standbyUrl = '';
  var bgKey = '';
  var bgUrl = '';
  var dirty = false;
  var frameQueued = false;
  var booted = false;

  // ---------- native -> page shim (must exist before viz.js evaluates) ----------
  window.webkit = window.webkit || {};
  window.webkit.messageHandlers = window.webkit.messageHandlers || {};
  window.webkit.messageHandlers.vjViz = {
    postMessage: function (msg) {
      if (!msg || typeof msg !== 'object') return;
      if (msg.type === 'key') {
        var k = msg.key || '';
        if (k === 'f' || k === 'F') send({ type: 'window', action: 'toggleFullscreen' });
        else if (k === 'escape' || k === 'Esc') {
          send({ type: 'window', action: fullscreen ? 'exitFullscreen' : 'close' });
        }
      } else if (msg.type === 'dragStart') {
        send({ type: 'window', action: 'drag' });
      } else if (msg.type === 'resizeStart') {
        // WebViewHost's native gutter handles resize; the page's inner hit
        // zones are kept for parity but do not need a second native handler.
      } else if (msg.type === 'error') {
        send({ type: 'jsError', detail: String(msg.scope || 'vjviz') + ': ' + String(msg.message || '') });
      } else {
        send(msg); // ready etc.
      }
    }
  };

  // ---------- media -> data URLs ----------
  function fetchDataUrl(path) {
    return fetch(path, { cache: 'no-store' }).then(function (r) {
      if (!r.ok) throw new Error('HTTP ' + r.status);
      return r.blob();
    }).then(function (blob) {
      return new Promise(function (resolve, reject) {
        var fr = new FileReader();
        fr.onload = function () { resolve(String(fr.result || '')); };
        fr.onerror = function () { reject(new Error('FileReader failed')); };
        fr.readAsDataURL(blob);
      });
    }).catch(function () { return ''; });
  }

  function setCover() {
    var tr = S.track;
    var key = (tr.hasTrack && tr.hasCover) ? ('c' + tr.coverRev) : '';
    if (key === coverKey) return;
    coverKey = key;
    coverUrl = '';
    if (!key) { flush(); return; }
    fetchDataUrl('/__media/cover?v=' + encodeURIComponent(tr.coverRev || 0)).then(function (u) {
      if (key !== coverKey) return;
      coverUrl = u;
      flush();
    });
  }

  function setStandby() {
    // Standby logo scheme TEMPORARILY DISABLED (2026-12-25): no good placement
    // in the restrained scanline / LCD layout. Keep the standbyPath pref and
    // backend for a future rethink, but never load or show the logo now.
    var img = document.getElementById('winStandbyLogo');
    if (img) { img.removeAttribute('src'); img.hidden = true; }
    document.body.classList.remove('win-has-logo');
    if (standbyKey || standbyUrl) {
      standbyKey = '';
      standbyUrl = '';
      flush();
    }
  }

  function setBackground() {
    var st = S.settings;
    var bg = st.background || {};
    var key = (st.bgMode === 1 && bg.present) ? ('b' + (bg.rev || 0)) : '';
    if (key === bgKey) return;
    bgKey = key;
    bgUrl = '';
    if (!key) { flush(); return; }
    fetchDataUrl('/__media/background?v=' + encodeURIComponent(bg.rev || 0)).then(function (u) {
      if (key !== bgKey) return;
      bgUrl = u;
      flush();
    });
  }

  // ---------- snapshot ----------
  function buildSnapshot() {
    var st = S.settings;
    var tr = S.track;
    return {
      running: S.status !== 'standby',
      hasTrack: !!tr.hasTrack,
      title: tr.title || '',
      artist: tr.artist || '',
      album: tr.album || '',
      coverDataUrl: coverUrl || '',
      coverPath: '',
      conf: Number(tr.confidence) || 0,
      trackId: 0,
      peak: Number(S.peak) || 0,
      beat: Number(S.beat) || 0,
      onset: 0,
      bins: S.bins,
      vizMode: st.vizMode,
      fxTexture: st.fxTexture,
      performanceMode: st.performanceMode,
      bgMode: st.bgMode,
      bgColor: st.bgColor || '#000000',
    bgOverlayDepth: st.bgOverlayDepth,
    djName: st.djName || 'VJVISION',
    logoSizeStandby: st.logoSizeStandby,
      logoSizePlaying: st.logoSizePlaying,
      standbyDataUrl: standbyUrl || '',
      bgDataUrl: bgUrl || ''
    };
  }

  function flush() {
    dirty = true;
    var v = window.VJViz;
    if (!v || typeof v.update !== 'function') return;
    try {
      v.update(buildSnapshot());
      dirty = false;
    } catch (e) {
      report('update', e && e.message ? e.message : e);
    }
  }

  // ---------- Windows chrome / standby HUD ----------
  var MODE_NAMES = ['MIRRORED BARS', 'RADIAL ARRAY', 'WATERFALL'];
  var FX_NAMES = { '-1': 'OFF', '0': 'RULER', '1': 'MATRIX', '2': 'RASTER' };
  var PERF_NAMES = ['AUTO', 'HIGH', 'MID', 'LOW'];
  var lastBeatLit = -1;
  var lastPeakTxt = '';

  function setWinLcd(id, text) {
    var el = document.getElementById(id);
    if (!el) return;
    text = String(text);
    if (el.dataset.winLcd === text && el.querySelector('.lcd')) return;
    el.dataset.winLcd = text;
    try {
      if (window.LCDDigits) {
        if (!el.querySelector('.lcd')) window.LCDDigits.mount(el, text);
        else window.LCDDigits.setValue(el, text);
      } else el.textContent = text;
    } catch (e) {}
  }

  function updateWinHud() {
    var st = S.settings;
    var hm = document.getElementById('winHudMode');
    var hf = document.getElementById('winHudFx');
    var hp = document.getElementById('winHudPerf');
    if (hm) hm.textContent = MODE_NAMES[Math.max(0, Math.min(2, Number(st.vizMode) || 0))];
    if (hf) hf.textContent = 'FX — ' + (FX_NAMES[String(st.fxTexture)] || 'OFF');
    if (hp) hp.textContent = 'PERF ' + (PERF_NAMES[Math.max(0, Math.min(3, Number(st.performanceMode) || 0))]);
    var cs = document.getElementById('winChromeState');
    if (cs) {
      if (S.track.hasTrack) cs.textContent = S.status === 'mixing' ? 'MIXING' : 'LIVE / SIGNAL LOCKED';
      else cs.textContent = S.status === 'listening' ? 'LISTENING' : 'STANDBY';
    }
  }

  function updateWinMeter() {
    var txt = String(Math.round(Math.max(0, Math.min(1, S.peak)) * 100)).padStart(3, '0');
    if (txt !== lastPeakTxt) { lastPeakTxt = txt; setWinLcd('winPeakLcd', txt); }
    var lit = Math.round(Math.max(0, Math.min(1, S.beat)) * 8);
    if (lit !== lastBeatLit) {
      lastBeatLit = lit;
      var bars = document.querySelectorAll('#winBeatBars i');
      for (var i = 0; i < bars.length; i++) bars[i].classList.toggle('on', i < lit);
    }
  }

  function scheduleFrame() {
    if (frameQueued) return;
    frameQueued = true;
    requestAnimationFrame(function () {
      frameQueued = false;
      flush();
    });
  }

  // ---------- C++ -> page ----------
  function onMessage(ev) {
    var m = ev && ev.data;
    if (!m || typeof m !== 'object') return;
    try {
      if (m.type === 'settings') {
        S.settings = Object.assign({}, S.settings, m);
        S.settings.standby = m.standby || S.settings.standby;
        S.settings.background = m.background || S.settings.background;
        setStandby();
        setBackground();
        updateWinHud();
        flush();
      } else if (m.type === 'track') {
        S.track = Object.assign({}, S.track, m);
        document.body.classList.toggle('is-track', !!S.track.hasTrack);
        setCover();
        updateWinHud();
        flush();
      } else if (m.type === 'status') {
        S.status = String(m.status || 'standby');
        updateWinHud();
        flush();
      } else if (m.type === 'frame') {
        if (Array.isArray(m.bins)) {
          var nb = m.bins.slice(0, 64);
          while (nb.length < 64) nb.push(0);
          S.bins = nb.map(function (v) { v = Number(v); return isFinite(v) ? Math.max(0, Math.min(1, v)) : 0; });
        }
        S.peak = Math.max(0, Math.min(1, Number(m.peak) || 0));
        S.beat = Math.max(0, Math.min(1, Number(m.beat) || 0));
        updateWinMeter();
        scheduleFrame();
      } else if (m.type === 'windowState') {
        fullscreen = !!m.fullscreen;
        var v = window.VJViz;
        if (v && typeof v.onNativeState === 'function') v.onNativeState({ fullscreen: fullscreen, visible: true });
      }
    } catch (e) {
      report('message', e && e.message ? e.message : e);
    }
  }

  wv.addEventListener('message', onMessage);

  // ---------- boot ----------
  function bindChrome() {
    var bf = document.getElementById('winBtnFull');
    var bm = document.getElementById('winBtnMin');
    var bc = document.getElementById('winBtnClose');
    if (bf) bf.addEventListener('click', function (ev) { ev.stopPropagation(); send({ type: 'window', action: 'toggleFullscreen' }); });
    if (bm) bm.addEventListener('click', function (ev) { ev.stopPropagation(); send({ type: 'window', action: 'minimize' }); });
    if (bc) bc.addEventListener('click', function (ev) { ev.stopPropagation(); send({ type: 'window', action: 'close' }); });
  }
  function initWindowStandby() {
    var el = document.getElementById('winStandbyIndex');
    if (!el || !window.LCDDigits) return;
    try {
      if (!el.querySelector('.lcd')) window.LCDDigits.mount(el, '03');
    } catch (e) {}
    setWinLcd('winPeakLcd', '000');
  }
  window.addEventListener('load', function () {
    booted = true;
    bindChrome();
    initWindowStandby();
    setTimeout(initWindowStandby, 120);
    updateWinHud();
    if (dirty) flush();
    // Some first messages may have arrived before VJViz was defined.
    if (!window.VJViz) setTimeout(function () { if (window.VJViz) flush(); }, 50);
  });
})();
