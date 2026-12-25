/* ==========================================================================
   VJVision 3.0 — Archive Visual output (macOS WKWebView, fully local)
   --------------------------------------------------------------------------
   Data in : window.VJViz.update(snapshot)   (also window.vjVizUpdate)
   Native  : window.webkit.messageHandlers.vjViz.postMessage(...)
   Out     : window.VJViz.onNativeState({fullscreen, visible})
   Everything here is local: no fetch/XHR/WebSocket, no external fonts/assets.
   ========================================================================== */
(function () {
  'use strict';

  // ───────────────────────── constants & tiny utils ─────────────────────────
  var NBINS = 48;
  var TAU = Math.PI * 2;
  var VERSION = '3.0';
  var WF_ROWS = 96;

  // ── logarithmic frequency axis (display) ────────────────────────────────
  // Native analyzer sends 64 log-spaced bands 30 Hz .. 16 kHz (after the
  // motion-v3 log-spectrum fix); the panel shows 48 log bands (5.30/oct).
  // readBins() resamples the 64 source bands into 48 log display bands.
  var FREQ_MIN = 30, FREQ_MAX = 16000;
  var FREQ_RATIO = FREQ_MAX / FREQ_MIN;
  var AXIS_FREQS = [30, 60, 120, 250, 500, 1000, 2000, 4000, 8000, 16000];
  function logFreqPos(f) { return Math.log(f / FREQ_MIN) / Math.log(FREQ_RATIO); }
  // Bar height uses a logarithmic (concave) curve instead of raw v: loud low
  // bands no longer pin to the top and mid/high bands stay readable. Cap at
  // 0.90 of the plot height so the beat pulse (+5.5%) still leaves headroom.
  var BAR_HEIGHT_LOG_K = 4, BAR_HEIGHT_MAX = 0.90;
  function logHeight(v) {
    v = clamp01(v);
    return Math.log1p(BAR_HEIGHT_LOG_K * v) / Math.log1p(BAR_HEIGHT_LOG_K);
  }
  // 5 normalised sample positions per target log band (band-centred average)
  var LOG_SAMPLE_POS = (function () {
    var a = [];
    for (var j = 0; j < NBINS; j++) {
      for (var k = 0; k < 5; k++) {
        a.push((j + (k + 0.5) / 5) / NBINS);
      }
    }
    return a;
  })();

  function $(id) { return document.getElementById(id); }
  function clamp(v, a, b) { return v < a ? a : (v > b ? b : v); }
  function clamp01(v) { return clamp(v, 0, 1); }
  function isNum(v) { return typeof v === 'number' && isFinite(v); }
  function num(v, dflt) { var n = Number(v); return isFinite(n) ? n : dflt; }
  function norm01(v) {
    var n = Number(v);
    if (!isFinite(n)) return 0;
    if (n > 1 && n <= 100) n = n / 100;
    return clamp01(n);
  }
  function hashStr(s) {
    var h = 2166136261 >>> 0;
    s = String(s == null ? '' : s);
    for (var i = 0; i < s.length; i++) {
      h ^= s.charCodeAt(i);
      h = Math.imul(h, 16777619) >>> 0;
    }
    return h >>> 0;
  }
  function hex4(n) { return ('0000' + (n >>> 0).toString(16).toUpperCase()).slice(-4); }
  function mulberry32(a) {
    a = a >>> 0;
    return function () {
      a = (a + 0x6D2B79F5) >>> 0;
      var t = a;
      t = Math.imul(t ^ (t >>> 15), t | 1);
      t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
      return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
    };
  }
  function rgba(rgb, a) { return 'rgba(' + rgb[0] + ',' + rgb[1] + ',' + rgb[2] + ',' + a + ')'; }
  function pad2(n) { return (n < 10 ? '0' : '') + n; }
  function nowMs() { return (window.performance && performance.now) ? performance.now() : Date.now(); }

  var C = {
    orange: [255, 91, 42], orangeSoft: [255, 139, 96], bone: [236, 230, 216],
    ink: [7, 9, 11], cyan: [124, 224, 211], dark: [10, 11, 12]
  };

  // ───────────────────────── query params (QA / demo) ─────────────────────────
  var Q = (function () {
    try { return new URLSearchParams(window.location.search || ''); } catch (e) { return { get: function () { return null; } }; }
  })();
  function qget(k) { var v = Q.get(k); return v === null || v === undefined ? null : v; }

  var demoForced = qget('demo') === '1';
  var demoDisabled = qget('demo') === '0' || qget('demo') === 'false';
  var demoHasTrack = true;
  (function () {
    var tr = qget('track');
    if (tr === '0' || tr === 'standby' || tr === 'false' || tr === 'idle') demoHasTrack = false; // default: playing demo
  })();
  var receivedUpdate = false;
  var readyPosted = false;

  function demoActive() { return demoForced || (!demoDisabled && !receivedUpdate); }

  // ───────────────────────── DOM refs ─────────────────────────
  var app = $('app');
  var els = {
    app: app,
    bgBase: $('bgBase'), ambientCanvas: $('ambientCanvas'), bgMedia: $('bgMedia'),
    bgImg: $('bgImg'), bgVideo: $('bgVideo'), bgDim: $('bgDim'), fxCanvas: $('fxCanvas'),
    stageGlow: $('stageGlow'), topbar: $('topbar'), fileNo: $('fileNo'),
    statusPill: $('statusPill'), statusLed: $('statusLed'), statusText: $('statusText'),
    clock: $('clock'), winActions: $('winActions'), btnFull: $('btnFull'), btnClose: $('btnClose'),
    standby: $('standby'), carrierWrap: $('carrierWrap'), carrierCanvas: $('carrierCanvas'), carrierDot: $('carrierDot'),
    playing: $('playing'), coverPlate: $('coverPlate'), coverStage: $('coverStage'), coverDisc: $('coverDisc'),
    coverImg: $('coverImg'), coverSource: $('coverSource'),
    coverBarcode: $('coverBarcode'), coverSerial: $('coverSerial'), lcdIndex: $('lcdIndex'),
    nowTag: $('nowTag'), tagDot: $('tagDot'), nowState: $('nowState'), trackIndex: $('trackIndex'), nowMeta: $('nowMeta'),
    title: $('title'), artist: $('artist'), album: $('album'), artistSep: $('artistSep'),
    lcdPeak: $('lcdPeak'), confValue: $('confValue'), modeValue: $('modeValue'), fxValue: $('fxValue'), renderValue: $('renderValue'),
    beatFill: $('beatFill'), beatNum: $('beatNum'), onsetDot: $('onsetDot'),
    modeName: $('modeName'),
    spectrumPanel: $('spectrumPanel'), spectrumWrap: $('spectrumWrap'), spectrumCanvas: $('spectrumCanvas'),
    roLeftA: $('roLeftA'), roLeftB: $('roLeftB'), roRightA: $('roRightA'), roRightB: $('roRightB'),
    logoLayer: $('logoLayer'), logoUnit: $('logoUnit'), logoMark: $('logoMark'), standbyImg: $('standbyImg'),
    logoWord: $('logoWord'), logoSub: $('logoSub'), footClock: $('footClock'), rzLayer: $('rzLayer')
  };
  var ambCanvas = els.ambientCanvas;
  var ambCtx = ambCanvas.getContext('2d');
  var fxCanvas = els.fxCanvas;
  var specCanvas = els.spectrumCanvas;
  var carrierCanvas = els.carrierCanvas;
  var bgImg = els.bgImg;
  var bgVideo = els.bgVideo;
  var standbyImg = els.standbyImg;
  var coverImg = els.coverImg;

  // ───────────────────────── bridge ─────────────────────────
  var hasBridge = !!(window.webkit && window.webkit.messageHandlers && window.webkit.messageHandlers.vjViz &&
    typeof window.webkit.messageHandlers.vjViz.postMessage === 'function');

  function post(msg) {
    if (!hasBridge) return false;
    try { window.webkit.messageHandlers.vjViz.postMessage(msg); return true; } catch (e) { return false; }
  }

  var reported = Object.create(null);
  function reportError(scope, message) {
    var txt = String(message == null ? 'unknown error' : message).slice(0, 600);
    var key = scope + '|' + txt;
    var now = nowMs();
    if (reported[key] && now - reported[key] < 4000) return;
    reported[key] = now;
    try { console.warn('[vjviz] ' + scope + ': ' + txt); } catch (e) {}
    post({ type: 'error', scope: scope, message: txt });
  }
  window.addEventListener('error', function (ev) {
    if (ev && ev.target && ev.target !== window && !ev.message && !ev.error) return; // resource error — handled by media listeners
    var msg = '';
    if (ev && ev.error && ev.error.message) msg = String(ev.error.message);
    else if (ev && ev.message) msg = String(ev.message);
    else msg = 'script error';
    reportError('js', msg + (ev && ev.filename ? ' @ ' + String(ev.filename).split('/').pop() + ':' + ev.lineno : ''));
  });
  window.addEventListener('unhandledrejection', function (ev) {
    var r = ev && ev.reason;
    reportError('js', r && r.message ? r.message : String(r));
  });

  // ───────────────────────── state ─────────────────────────
  var state = {
    running: false, hasTrack: false,
    title: '', artist: '', album: '', coverPath: '', coverDataUrl: '', _coverDataHash: 0,
    conf: null, trackId: '',
    peak: 0, beat: 0, onset: 0,
    bins: new Float32Array(NBINS), binsEnergy: 0,
    vizMode: 0, fxTexture: -1, performanceMode: 0,
    bgMode: 0, bgColor: '#07090b', bgOverlayDepth: 0.5,
    logoSizeStandby: 1.0, logoSizePlaying: 0.29, djName: 'VJVISION',
    standbyPath: '', bgVideoPath: '',
    _signalAt: -1e9
  };

  // query-controlled initial visuals (visual only; never fakes audio)
  (function () {
    var qm = qget('vizMode'); if (qm === null) qm = qget('mode');
    if (qm !== null) state.vizMode = parseMode(qm);
    var qf = qget('fx'); if (qf === null) qf = qget('fxTexture');
    if (qf !== null) state.fxTexture = parseFx(qf);
    var qp = qget('perf'); if (qp === null) qp = qget('performanceMode');
    if (qp !== null) state.performanceMode = clamp(Math.round(num(qp, 0)), 0, 3);
    var qc = qget('bgColor'); if (qc) { var nc = normalizeColor(qc); if (nc) state.bgColor = nc; }
    var qo = qget('overlay'); if (qo !== null) state.bgOverlayDepth = clamp01(num(qo, 0.5));
    if (qget('chrome') === '0' || qget('chrome') === 'false') document.body.classList.add('no-chrome');
  })();

  var MODE_NAMES = [
    { en: 'MIRRORED BARS', cn: '镜像柱', short: 'MIRRORED' },
    { en: 'RADIAL ARRAY', cn: '径向', short: 'RADIAL' },
    { en: 'WATERFALL', cn: '瀑布', short: 'WATERFALL' }
  ];
  var FX_LABELS = ['OFF', 'RULER', 'MATRIX', 'RASTER'];
  var PERF_NAMES = ['AUTO', 'HIGH', 'MID', 'LOW'];

  function parseMode(v) {
    if (typeof v === 'string') {
      var s = v.toLowerCase();
      if (s === 'mirrored' || s === 'mirror' || s === 'bars') return 0;
      if (s === 'radial' || s === 'radar') return 1;
      if (s === 'waterfall' || s === 'water') return 2;
    }
    return clamp(Math.round(num(v, 0)), 0, 2);
  }
  function parseFx(v) {
    if (typeof v === 'string') {
      var s = v.toLowerCase();
      if (s === 'off' || s === 'none' || s === '-1') return -1;
    if (s === 'pulse' || s === 'ruler') return 0;
    if (s === 'breath' || s === 'matrix') return 1;
    if (s === 'horizon' || s === 'raster') return 2;
    }
    return clamp(Math.round(num(v, -1)), -1, 2);
  }
  function normalizeColor(v) {
    if (typeof v !== 'string') return '';
    var s = v.trim();
    if (!s) return '';
    if (/^[0-9a-f]{3}$/i.test(s) || /^[0-9a-f]{6}$/i.test(s)) s = '#' + s;
    if (/^#([0-9a-f]{3}|[0-9a-f]{4}|[0-9a-f]{6}|[0-9a-f]{8})$/i.test(s)) return s;
    if (/^(rgb|rgba|hsl|hsla)\(\s*[0-9.,%\s/]+\)$/i.test(s)) return s;
    if (/^[a-z]{3,20}$/i.test(s)) return s;
    return '';
  }

  var DEMO = { title: '夜间档案', artist: '本地信号', album: 'DEMO REEL — 48CH', conf: 0.982 };

  // ───────────────────────── smoothed visual signal ─────────────────────────
  var vis = {
    bins: new Float32Array(NBINS),
    peaks: new Float32Array(NBINS),
    peakHold: new Float32Array(NBINS),
    energy: 0, bass: 0, mid: 0, treble: 0,
    beat: 0, kick: 0, onsetFlash: 0, prevRawBeat: 0,
    peak: 0,
    pulses: [],
    frames: 0, lastCost: 0, fpsAvg: 0
  };

  var perf = { resolved: 2, auto: 2 };
  var targetFps = 30;
  var perfStat = { sum: 0, n: 0, good: 0, lastSwitch: 0 };

  var lastCost = 0;

  function resetPeaks() {
    for (var i = 0; i < NBINS; i++) { vis.peaks[i] = 0; vis.peakHold[i] = 0; }
  }

  // ───────────────────────── synthetic demo / idle signals ─────────────────────────
  var DEMO_BPM = 122;
  var IDLE_BPM = 72;

  function demoGroove(t, out) {
    var beatLen = 60 / DEMO_BPM;
    var bt = t / beatLen;
    var bi = Math.floor(bt);
    var phase = bt - bi;
    var beatIdx = ((bi % 4) + 4) % 4;
    var swell = 0.78 + 0.22 * Math.sin(t * 0.42 - 0.8);
    var kick = Math.exp(-phase * 8.2) * (beatIdx === 0 ? 1.0 : (beatIdx === 2 ? 0.94 : 0.84));
    var hatPhase = (phase + 0.5) % 1;
    var hat = Math.exp(-hatPhase * 16) * (0.65 + 0.35 * Math.sin(t * 1.7 + 0.6));
    var snare = (beatIdx % 2 === 1) ? Math.exp(-phase * 11) : 0;
    for (var i = 0; i < NBINS; i++) {
      // i is a LOG band (30 Hz..16 kHz, 48 bands): peaks at ~70 Hz, ~360 Hz,
      // ~1.3 kHz + air from ~2.4 kHz upward (same musical shape as before,
      // now placed correctly on the equal-octave axis).
      var low = Math.exp(-Math.pow((i - 6.5) / 2.6, 2));
      var lowMid = Math.exp(-Math.pow((i - 19) / 4.5, 2));
      var mid = Math.exp(-Math.pow((i - 29) / 4.5, 2));
      var high = Math.pow(Math.max(0, (i - 34) / 14), 1.15);
      var shim = Math.pow(0.5 + 0.5 * Math.sin(t * 3.1 + i * 0.9), 3);
      var v = 0;
      v += low * (0.34 + 0.62 * kick) * swell;
      v += lowMid * (0.15 + 0.22 * kick + 0.16 * snare + 0.08 * Math.sin(t * 1.2 + i * 0.5));
      v += mid * (0.09 + 0.20 * snare + 0.10 * Math.sin(t * 1.9 + i * 0.6) + 0.06 * Math.sin(t * 0.7 + i));
      v += high * (0.085 + 0.30 * hat + 0.19 * shim * (0.4 + 0.6 * swell));
      v += 0.022 * Math.sin(t * 2.2 + i * 0.7);
      out[i] = clamp01(v);
    }
    return {
      beat: clamp01(0.12 + 0.88 * kick),
      onset: phase < 0.11 ? 1 : 0,
      peak: clamp01(0.44 + 0.20 * Math.sin(t * 0.33) + 0.22 * kick)
    };
  }

  function idleSignal(t, out) {
    var beatLen = 60 / IDLE_BPM;
    var bt = t / beatLen;
    var phase = bt - Math.floor(bt);
    var pulse = Math.exp(-phase * 4.6);
    var swell = 0.6 + 0.4 * Math.sin(t * 0.55);
    for (var i = 0; i < NBINS; i++) {
      var low = Math.exp(-Math.pow((i - 8.5) / 4.5, 2));
      var mid = Math.exp(-Math.pow((i - 27) / 7, 2));
      var hi = Math.max(0, (i - 35) / 13);
      var v = 0.03
        + low * (0.075 + 0.11 * pulse) * swell
        + mid * 0.06 * (0.5 + 0.5 * Math.sin(t * 0.8 + i * 0.3))
        + hi * 0.035 * (0.5 + 0.5 * Math.sin(t * 1.4 + i * 0.6));
      out[i] = clamp01(v);
    }
    return {
      beat: clamp01(0.2 + 0.42 * pulse),
      onset: phase < 0.12 ? 1 : 0,
      peak: clamp01(0.17 + 0.1 * pulse + 0.05 * Math.sin(t * 0.4))
    };
  }

  // ───────────────────────── input handling ─────────────────────────
  function readBins(arr) {
    var len = (arr && typeof arr.length === 'number') ? arr.length : 0;
    var sum = 0;
    if (!len) {
      for (var k = 0; k < NBINS; k++) state.bins[k] = 0;
      state.binsEnergy = 0;
      return;
    }
    // Source bands are log-spaced 30 Hz .. 16 kHz (native 64 log bands; demo /
    // test snapshots may pass another count — treat the same log domain).
    var src = new Array(len);
    for (var s = 0; s < len; s++) src[s] = norm01(arr[s]);
    for (var j = 0; j < NBINS; j++) {
      var acc = 0;
      for (var t = 0; t < 5; t++) {
        // fractional source index (source band centres at b+0.5)
        var u = LOG_SAMPLE_POS[j * 5 + t] * len - 0.5;
        if (u < 0) u = 0; else if (u > len - 1) u = len - 1;
        var lo = Math.floor(u), hi = Math.min(len - 1, lo + 1), fr = u - lo;
        acc += src[lo] * (1 - fr) + src[hi] * fr;
      }
      var val = clamp01(acc / 5);
      state.bins[j] = val; sum += val;
    }
    state.binsEnergy = sum / NBINS;
  }

  function applySignal(s) {
    var has = function (k) { return Object.prototype.hasOwnProperty.call(s, k) && s[k] !== undefined && s[k] !== null; };
    if (has('running')) state.running = !!s.running;
    if (has('hasTrack')) state.hasTrack = !!s.hasTrack;
    if (has('title')) state.title = String(s.title).slice(0, 400);
    if (has('artist')) state.artist = String(s.artist).slice(0, 400);
    if (has('album')) state.album = String(s.album).slice(0, 400);
    if (has('coverPath')) state.coverPath = String(s.coverPath);
    if (has('coverDataUrl')) {
      var d = String(s.coverDataUrl);
      if (d !== state.coverDataUrl) { state.coverDataUrl = d; state._coverDataHash = d ? hashStr(d) : 0; }
    }
    if (has('conf')) { var cf = Number(s.conf); state.conf = isFinite(cf) ? cf : null; }
    if (has('trackId')) state.trackId = String(s.trackId).slice(0, 120);
    if (has('peak')) state.peak = norm01(s.peak);
    if (has('beat')) state.beat = norm01(s.beat);
    if (has('onset')) state.onset = norm01(s.onset);
    if (has('bins') && s.bins && typeof s.bins.length === 'number') readBins(s.bins);
    state._signalAt = nowMs();
  }

  function applySettings(s) {
    var has = function (k) { return Object.prototype.hasOwnProperty.call(s, k) && s[k] !== undefined && s[k] !== null; };
    if (has('vizMode') || has('mode')) { var m = parseMode(has('vizMode') ? s.vizMode : s.mode); if (m !== state.vizMode) { state.vizMode = m; resetPeaks(); } }
    if (has('fxTexture') || has('fx')) { var f = parseFx(has('fxTexture') ? s.fxTexture : s.fx); if (f !== state.fxTexture) state.fxTexture = f; }
    if (has('performanceMode')) state.performanceMode = clamp(Math.round(num(s.performanceMode, 0)), 0, 3);
    if (has('bgMode')) {
      var rawBg = s.bgMode;
      var b = (rawBg === 1 || rawBg === '1' || rawBg === true || rawBg === 'media' || rawBg === 'video' || rawBg === 'image') ? 1 : 0;
      state.bgMode = b;
    }
    if (has('bgColor')) { var nc = normalizeColor(s.bgColor); if (nc) state.bgColor = nc; }
    if (has('bgOverlayDepth')) state.bgOverlayDepth = clamp01(num(s.bgOverlayDepth, 0.5));
    if (has('logoSizeStandby')) { var ls = num(s.logoSizeStandby, 1.0); if (isFinite(ls)) state.logoSizeStandby = clamp(ls, 0.2, 2.0); }
    if (has('logoSizePlaying')) { var lp = num(s.logoSizePlaying, 0.29); if (isFinite(lp)) state.logoSizePlaying = clamp(lp, 0.04, 1.0); }
    if (has('djName')) {
      var dn = String(s.djName == null ? '' : s.djName).toUpperCase().replace(/[^A-Z0-9 ]/g, '').replace(/\s+/g, ' ').trim().slice(0, 20).trim();
      state.djName = dn || 'VJVISION';
    }
    if (has('standbyPath')) state.standbyPath = String(s.standbyPath == null ? '' : s.standbyPath);
    if (has('bgVideoPath')) state.bgVideoPath = String(s.bgVideoPath == null ? '' : s.bgVideoPath);
    if (has('bgDataUrl')) { state.bgVideoPath = String(s.bgDataUrl == null ? '' : s.bgDataUrl); state.bgMode = state.bgVideoPath ? 1 : state.bgMode; }
    if (has('standbyDataUrl')) { state.standbyPath = String(s.standbyDataUrl == null ? '' : s.standbyDataUrl); }
  }

  function update(snapshot) {
    if (!snapshot || typeof snapshot !== 'object' || Array.isArray(snapshot)) return;
    receivedUpdate = true;
    if (demoForced) {
      // Demo keeps its synthesized signal/track; settings still apply so QA can drive modes.
      applySettings(snapshot);
    } else {
      applySignal(snapshot);
      applySettings(snapshot);
    }
    applySettingsEffects();
    syncPresentation(false);
    uiTick(true);
  }

  // ───────────────────────── clock / static labels ─────────────────────────
  var clockStr = '';
  function tickClock(force) {
    var d = new Date();
    var s = pad2(d.getHours()) + ':' + pad2(d.getMinutes()) + ':' + pad2(d.getSeconds());
    if (force || s !== clockStr) {
      clockStr = s;
      els.clock.textContent = s;
      els.footClock.textContent = s;
      var ymd = String(d.getFullYear()).slice(-2) + pad2(d.getMonth() + 1) + pad2(d.getDate());
      els.fileNo.textContent = 'VJ-03-' + ymd;
    }
  }

  // ───────────────────────── LCD digits (vendored 57-seg) ─────────────────────────
  var lcdVals = { index: '', peak: '' };
  function lcdMount(host, val) {
    if (window.LCDDigits && typeof window.LCDDigits.mount === 'function') {
      try { window.LCDDigits.mount(host, val); return; } catch (e) {}
    }
    host.textContent = val;
  }
  function lcdSet(host, which, val) {
    if (lcdVals[which] === val) return;
    lcdVals[which] = val;
    if (window.LCDDigits && typeof window.LCDDigits.setValue === 'function') {
      try { window.LCDDigits.setValue(host, val); return; } catch (e) {}
    }
    host.textContent = val;
  }

  // ───────────────────────── presentation sync ─────────────────────────
  var lastTrackKey = null;
  var coverReq = 0;
  var coverIsProcedural = true;
  var coverLoadedOnce = false;

  function effectiveTrack() {
    if (demoActive()) {
      return {
        demo: true, hasTrack: demoHasTrack,
        title: DEMO.title, artist: DEMO.artist, album: DEMO.album,
        coverPath: '', coverDataUrl: '', conf: DEMO.conf
      };
    }
    return {
      demo: false, hasTrack: !!state.hasTrack,
      title: state.title, artist: state.artist, album: state.album,
      coverPath: state.coverPath, coverDataUrl: state.coverDataUrl, conf: state.conf
    };
  }

  function updateStatus(eff) {
    var kind = 'standby', text = 'STANDBY';
    if (eff.demo) { kind = 'demo'; text = 'DEMO LOOP'; }
    else if (state.running) { kind = 'live'; text = 'LIVE'; }
    else if (eff.hasTrack) { kind = 'hold'; text = 'HOLD'; }
    if (els.statusPill.dataset.kind !== kind) els.statusPill.dataset.kind = kind;
    if (els.statusText.textContent !== text) els.statusText.textContent = text;
    var ns = eff.demo ? 'DEMO SIGNAL — SYNTH' : (state.running ? 'SIGNAL LOCKED' : (eff.hasTrack ? 'TRACK HOLD' : 'AWAITING SIGNAL'));
    if (els.nowState.textContent !== ns) els.nowState.textContent = ns;
    els.nowState.classList.toggle('is-live', !!(eff.demo || state.running));
    if (els.nowMeta && els.nowMeta.textContent !== '48 CH') els.nowMeta.textContent = '48 CH';
  }

  function syncPresentation(force) {
    var eff = effectiveTrack();
    var st = eff.hasTrack ? 'playing' : 'standby';
    if (app.dataset.state !== st) app.dataset.state = st;
    document.body.dataset.state = st;
    var dm = eff.demo ? '1' : '0';
    if (app.dataset.demo !== dm) app.dataset.demo = dm;
    updateStatus(eff);
    var key = eff.hasTrack ? ([eff.title, eff.artist, eff.album, eff.coverPath, eff.coverDataUrl ? 'd' + state._coverDataHash + ':' + eff.coverDataUrl.length : ''].join('|')) : '';
    if (force || key !== lastTrackKey) {
      lastTrackKey = key;
      if (eff.hasTrack) updateTrackDom(eff, key);
    }
    logoLayout();
  }

  function estEm(text) {
    var em = 0;
    for (var i = 0; i < text.length; i++) {
      var c = text.charCodeAt(i);
      if (c >= 0x2e80) em += 1.02;
      else if (text[i] === ' ') em += 0.30;
      else if (c >= 65 && c <= 90) em += 0.70;
      else if (c >= 48 && c <= 57) em += 0.58;
      else if (c >= 97 && c <= 122) em += 0.55;
      else em += 0.42;
    }
    return Math.max(em, 1);
  }

  // Large landscape screens: design at 1280×720 and zoom the app so the whole visual
  // (typography, cover, spectrum, logo) scales together. Portrait / small windows are
  // handled by the responsive CSS instead (no zoom).
  var zoomK = 1;
  function computeZoomK() {
    var w = window.innerWidth, h = window.innerHeight;
    if (w <= h || w <= 760) return 1;
    var k = Math.min(w / 1280, h / 720);
    if (k <= 1.12) return 1;
    return Math.min(k, 3.4);
  }
  function viewW() { return zoomK > 1.001 ? window.innerWidth / zoomK : window.innerWidth; }
  function viewH() { return zoomK > 1.001 ? window.innerHeight / zoomK : window.innerHeight; }
  function applyZoom() {
    var k = computeZoomK();
    zoomK = k;
    if (k > 1.001) {
      app.style.zoom = String(k);
      app.style.width = (window.innerWidth / k) + 'px';
      app.style.height = (window.innerHeight / k) + 'px';
    } else {
      app.style.zoom = '';
      app.style.width = '';
      app.style.height = '';
    }
  }
  function isPortrait() { return viewW() <= viewH() || viewW() <= 760; }

  function fitTitle() {
    // Never re-fit while the playing layer is leaving/hidden: during the
    // playing → standby exit the last title/artist/album must keep the exact
    // playback font size until the layer is gone. fitTitle runs again on the
    // next entry / track update once data-state is back to "playing".
    if (app.dataset.state !== 'playing') return;
    var el = els.title;
    var avail = (el.parentElement && el.parentElement.clientWidth) || (els.spectrumPanel && els.spectrumPanel.clientWidth) || 600;
    var txt = el.textContent || '';
    var portrait = isPortrait();
    var maxCap = portrait ? Math.round(clamp(viewW() * 0.092, 38, 72)) : Math.round(clamp(Math.min(viewW(), viewH()) * 0.122, 60, 200));
    var twoLineCap = portrait ? 50 : 66;
    var em = estEm(txt);
    var size = 28;
    for (var s = maxCap; s >= 26; s--) {
      var w = em * s;
      var lines = Math.max(1, Math.ceil(w / (avail * 0.985)));
      if (lines <= 1 || (lines === 2 && s <= twoLineCap)) { size = s; break; }
    }
    el.style.setProperty('--title-size', size + 'px');
  }

  function buildBarcodeCss(seed) {
    var rnd = mulberry32(seed);
    var stops = [];
    var x = 0;
    while (x < 100) {
      var w = 0.6 + rnd() * 1.7;
      var gap = 0.7 + rnd() * 1.6;
      stops.push('rgba(201,195,181,.75) ' + x.toFixed(1) + '% ' + Math.min(100, x + w).toFixed(1) + '%');
      x += w + gap;
      stops.push('transparent ' + Math.min(100, x).toFixed(1) + '% ' + Math.min(100, x + gap).toFixed(1) + '%');
      x += gap;
    }
    return 'linear-gradient(90deg,' + stops.join(',') + ')';
  }

  function updateTrackDom(eff, key) {
    var title = String(eff.title || '').trim() || '未知曲目';
    var artist = String(eff.artist || '').trim() || '未知艺术家';
    var album = String(eff.album || '').trim();
    if (els.title.textContent !== title) els.title.textContent = title;
    if (els.artist.textContent !== artist) els.artist.textContent = artist;
    if (els.album.textContent !== album) els.album.textContent = album;
    els.album.style.display = album ? '' : 'none';
    els.artistSep.style.display = album ? '' : 'none';

    var conf = eff.conf;
    if (conf !== null && conf !== undefined && isFinite(Number(conf))) {
      var cf = Number(conf);
      if (cf > 1) cf = cf / 100;
      els.confValue.textContent = clamp01(cf).toFixed(3);
    } else {
      els.confValue.textContent = '—';
    }

    var h = hashStr(key || 'vj-archive');
    els.coverSerial.textContent = 'SN ' + hex4(h) + '-' + hex4(h >>> 7) + '-03';
    els.coverBarcode.style.background = buildBarcodeCss(h ^ 0x9e3779b9);

    fitTitle();
    applyCover(eff, key, h);
  }

  // ───────────────────────── procedural cover (no external asset) ─────────────────────────
  function buildPlaceholderCover(key) {
    var h = hashStr(key || 'vj-archive');
    var rnd = mulberry32(h ^ 0x51ed270b);
    var themes = [
      { bg: '#0c0e10', a: '#ff5b2a', b: '#ece6d8', c: '#7ce0d3', dark: '#0a0b0c' },
      { bg: '#e7e1d1', a: '#16181a', b: '#ff5b2a', c: '#8f8b80', dark: '#f4efe4' },
      { bg: '#091114', a: '#7ce0d3', b: '#ece6d8', c: '#ff5b2a', dark: '#051012' },
      { bg: '#1a0d08', a: '#ff8b60', b: '#ece6d8', c: '#ff5b2a', dark: '#120806' },
      { bg: '#101214', a: '#ece6d8', b: '#ff5b2a', c: '#7ce0d3', dark: '#0a0b0c' }
    ];
    var T = themes[h % themes.length];
    var bigNo = String(10 + ((h >>> 4) % 90));
    var serial = String(100 + ((h >>> 11) % 900));
    var cx = Math.round(170 + rnd() * 240);
    var cy = Math.round(180 + rnd() * 180);
    var r = Math.round(128 + rnd() * 88);
    var bandY = Math.round(330 + rnd() * 120);
    var rot = (-18 + rnd() * 24).toFixed(1);
    var numX = Math.round(38 + rnd() * 60);
    var p = [];
    p.push('<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 600 600" width="600" height="600">');
    p.push('<defs><pattern id="vjhz" width="22" height="22" patternUnits="userSpaceOnUse" patternTransform="rotate(45)">' +
      '<rect width="22" height="22" fill="' + T.a + '"/><rect width="11" height="22" fill="' + T.bg + '"/></pattern>' +
      '<radialGradient id="vjg" cx="38%" cy="32%" r="80%"><stop offset="0" stop-color="#ffffff" stop-opacity=".16"/><stop offset="1" stop-color="#000000" stop-opacity=".22"/></radialGradient></defs>');
    p.push('<rect width="600" height="600" fill="' + T.bg + '"/>');
    // blueprint grid
    p.push('<g stroke="' + T.b + '" stroke-opacity=".13" stroke-width="1">');
    for (var gx = 75; gx < 600; gx += 75) p.push('<line x1="' + gx + '" y1="0" x2="' + gx + '" y2="600"/>');
    for (var gy = 75; gy < 600; gy += 75) p.push('<line x1="0" y1="' + gy + '" x2="600" y2="' + gy + '"/>');
    p.push('</g>');
    // orbit rings
    p.push('<circle cx="' + cx + '" cy="' + cy + '" r="' + (r * 1.82).toFixed(1) + '" fill="none" stroke="' + T.b + '" stroke-opacity=".28" stroke-width="1.2" stroke-dasharray="2 7"/>');
    p.push('<circle cx="' + cx + '" cy="' + cy + '" r="' + (r * 1.48).toFixed(1) + '" fill="none" stroke="' + T.b + '" stroke-opacity=".56" stroke-width="1.4"/>');
    p.push('<circle cx="' + cx + '" cy="' + cy + '" r="' + r + '" fill="' + T.a + '"/>');
    p.push('<circle cx="' + cx + '" cy="' + cy + '" r="' + r + '" fill="url(#vjg)"/>');
    p.push('<circle cx="' + cx + '" cy="' + cy + '" r="' + (r * 0.62).toFixed(1) + '" fill="none" stroke="' + T.dark + '" stroke-opacity=".38" stroke-width="2"/>');
    p.push('<circle cx="' + cx + '" cy="' + cy + '" r="' + (r * 0.34).toFixed(1) + '" fill="none" stroke="' + T.dark + '" stroke-opacity=".3" stroke-width="1.4" stroke-dasharray="3 5"/>');
    p.push('<line x1="' + cx + '" y1="' + (cy - r * 1.82).toFixed(1) + '" x2="' + cx + '" y2="' + (cy + r * 1.82).toFixed(1) + '" stroke="' + T.b + '" stroke-opacity=".22" stroke-width="1"/>');
    p.push('<line x1="' + (cx - r * 1.82).toFixed(1) + '" y1="' + cy + '" x2="' + (cx + r * 1.82).toFixed(1) + '" y2="' + cy + '" stroke="' + T.b + '" stroke-opacity=".22" stroke-width="1"/>');
    // hazard band
    p.push('<g transform="rotate(' + rot + ' 300 ' + bandY + ')">');
    p.push('<rect x="-120" y="' + (bandY - 24) + '" width="840" height="48" fill="url(#vjhz)"/>');
    p.push('<rect x="-120" y="' + (bandY - 24) + '" width="840" height="48" fill="none" stroke="' + T.bg + '" stroke-opacity=".5" stroke-width="1.5"/>');
    p.push('</g>');
    // giant index
    p.push('<text x="' + numX + '" y="548" font-family="\'Avenir Next\',\'Helvetica Neue\',Arial,sans-serif" font-weight="800" font-size="236" letter-spacing="-10" fill="' + T.b + '" fill-opacity=".96">' + bigNo + '</text>');
    p.push('<text x="' + numX + '" y="548" font-family="\'Avenir Next\',\'Helvetica Neue\',Arial,sans-serif" font-weight="800" font-size="236" letter-spacing="-10" fill="none" stroke="' + T.dark + '" stroke-opacity=".3" stroke-width="1.5">' + bigNo + '</text>');
    // corner registration marks
    var marks = '';
    [[24, 24, 1, 1], [576, 24, -1, 1], [24, 576, 1, -1], [576, 576, -1, -1]].forEach(function (m) {
      marks += '<path d="M ' + m[0] + ' ' + (m[1] + 18 * m[3]) + ' L ' + m[0] + ' ' + m[1] + ' L ' + (m[0] + 18 * m[2]) + ' ' + m[1] + '" fill="none" stroke="' + T.b + '" stroke-opacity=".7" stroke-width="2"/>';
    });
    p.push(marks);
    // micro labels
    p.push('<text x="30" y="42" font-family="\'SF Mono\',Menlo,monospace" font-size="12" letter-spacing="3" fill="' + T.b + '" fill-opacity=".7">VJVISION // ARCHIVE VISUAL</text>');
    p.push('<text x="570" y="42" text-anchor="end" font-family="\'SF Mono\',Menlo,monospace" font-size="12" letter-spacing="2" fill="' + T.b + '" fill-opacity=".55">FILE 03 / SIDE A</text>');
    p.push('<text x="30" y="584" font-family="\'SF Mono\',Menlo,monospace" font-size="12" letter-spacing="2.4" fill="' + T.b + '" fill-opacity=".72">GENERATED PLACEHOLDER ART — NO LOCAL COVER</text>');
    p.push('<text x="570" y="584" text-anchor="end" font-family="\'SF Mono\',Menlo,monospace" font-size="12" letter-spacing="2" fill="' + T.b + '" fill-opacity=".55">SN ' + serial + '-' + hex4(h) + '</text>');
    p.push('<g transform="translate(566 92)"><rect x="-38" y="-18" width="76" height="36" fill="' + T.bg + '" stroke="' + T.b + '" stroke-opacity=".65"/><text x="0" y="5" text-anchor="middle" font-family="\'Avenir Next\',Arial,sans-serif" font-weight="800" font-size="17" letter-spacing="2" fill="' + T.b + '">VJ—03</text></g>');
    p.push('</svg>');
    return p.join('');
  }

  function setCoverClass(loaded) {
    if (loaded) coverImg.classList.add('is-loaded'); else coverImg.classList.remove('is-loaded');
  }

  function updateCoverMeta(procedural) {
    coverIsProcedural = procedural;
    els.coverSource.textContent = procedural ? 'ART: PROCEDURAL PLACEHOLDER' : 'ART: LOCAL FILE — CACHED';
  }

  function setProceduralCover(key, h) {
    coverReq++;
    var svg = buildPlaceholderCover(key);
    try {
      coverImg.src = 'data:image/svg+xml;charset=utf-8,' + encodeURIComponent(svg);
    } catch (e) { reportError('cover', '生成程序化封面失败: ' + e.message); }
    coverLoadedOnce = true;
    setCoverClass(true);
    updateCoverMeta(true);
  }

  function applyCover(eff, key, h) {
    var raw = eff.demo ? '' : (eff.coverDataUrl || eff.coverPath || '');
    var url = raw ? normalizeMediaUrl(raw) : '';
    if (!url) { setProceduralCover(key, h); return; }
    var token = ++coverReq;
    var probe = new Image();
    probe.onload = function () {
      if (token !== coverReq) return;
      try { coverImg.src = probe.src; } catch (e) { setProceduralCover(key, h); return; }
      coverLoadedOnce = true;
      setCoverClass(true);
      updateCoverMeta(false);
    };
    probe.onerror = function () {
      if (token !== coverReq) return;
      reportError('media', '封面加载失败，已使用程序化占位: ' + raw.slice(0, 140));
      setProceduralCover(key, h);
    };
    probe.src = url;
  }

  // ───────────────────────── media URL helpers / background ─────────────────────────
  function normalizeMediaUrl(p) {
    if (typeof p !== 'string') return '';
    var s = p.trim();
    if (!s) return '';
    if (/^data:/i.test(s) || /^blob:/i.test(s)) return s;
    if (/^(https?:)?\/\//i.test(s)) return ''; // offline only — never load remote content
    if (/^file:\/\//i.test(s)) { try { return new URL(s).href; } catch (e) { return s; } }
    if (/^[a-z][a-z0-9+.-]*:/i.test(s)) return ''; // reject other schemes
    if (s.charAt(0) !== '/') return s; // relative to the page (local resource)
    return 'file://' + s.split('/').map(function (seg) { return encodeURIComponent(seg); }).join('/');
  }

  function isVideoSource(raw, url) {
    if (/^data:video\//i.test(raw)) return true;
    if (/^data:image\//i.test(raw)) return false;
    var clean = String(url || '').split('#')[0].split('?')[0].toLowerCase();
    var m = clean.match(/\.([a-z0-9]+)$/);
    var ext = m ? m[1] : '';
    if (['gif', 'webp', 'png', 'jpg', 'jpeg', 'jfif', 'bmp', 'avif', 'svg', 'heic', 'heif', 'tif', 'tiff'].indexOf(ext) >= 0) return false;
    return true;
  }

  var bgWant = null;
  var bgWarned = Object.create(null);

  function bgShow(show) {
    if (show) { els.bgMedia.classList.add('is-on'); app.classList.add('has-media'); }
    else { els.bgMedia.classList.remove('is-on'); app.classList.remove('has-media'); }
  }

  function stopBg() {
    bgWant = null;
    try { if (!bgVideo.paused) bgVideo.pause(); } catch (e) {}
    bgImg.dataset.want = '';
    bgVideo.dataset.want = '';
    bgImg.hidden = true;
    bgVideo.hidden = true;
    bgShow(false);
  }

  function applyBackground() {
    var wantMedia = state.bgMode === 1 && !!state.bgVideoPath;
    if (!wantMedia) {
      if (bgWant || app.classList.contains('has-media')) stopBg();
      return;
    }
    var raw = state.bgVideoPath;
    var url = normalizeMediaUrl(raw);
    if (!url) {
      if (!bgWarned[raw]) {
        bgWarned[raw] = 1;
        reportError('media', '背景媒体地址无效或为网络地址，已回退纯色背景: ' + raw.slice(0, 140));
      }
      stopBg();
      return;
    }
    var video = isVideoSource(raw, url);
    if (bgWant && bgWant.url === url && bgWant.video === video) return;

    bgWant = { url: url, video: video, raw: raw };
    bgShow(false);
    if (video) {
      bgImg.hidden = true;
      bgImg.dataset.want = '';
      bgVideo.hidden = false;
      bgVideo.dataset.want = url;
      try { bgVideo.pause(); } catch (e) {}
      bgVideo.removeAttribute('src');
      bgVideo.src = url;
      bgVideo.muted = true;
      bgVideo.loop = true;
      try { bgVideo.load(); } catch (e) {}
      var pr = bgVideo.play();
      if (pr && pr.catch) pr.catch(function () { /* autoplay policy / not ready; retried on canplay */ });
    } else {
      try { if (!bgVideo.paused) bgVideo.pause(); } catch (e) {}
      bgVideo.dataset.want = '';
      bgVideo.hidden = true;
      bgImg.hidden = false;
      bgImg.dataset.want = url;
      bgImg.src = url;
    }
  }

  bgImg.addEventListener('load', function () {
    if (!bgWant || bgWant.video || bgImg.dataset.want !== bgWant.url) return;
    bgShow(true);
  });
  bgImg.addEventListener('error', function () {
    if (!bgWant || bgWant.video || bgImg.dataset.want !== bgWant.url) return;
    reportError('media', '背景图片加载失败，已回退纯色背景: ' + String(bgWant.raw).slice(0, 140));
    stopBg();
  });
  bgVideo.addEventListener('loadeddata', function () {
    if (!bgWant || !bgWant.video || bgVideo.dataset.want !== bgWant.url) return;
    bgShow(true);
    var pr = bgVideo.play();
    if (pr && pr.catch) pr.catch(function () {});
  });
  bgVideo.addEventListener('canplay', function () {
    if (!bgWant || !bgWant.video || bgVideo.dataset.want !== bgWant.url) return;
    bgShow(true);
    var pr = bgVideo.play();
    if (pr && pr.catch) pr.catch(function () {});
  });
  bgVideo.addEventListener('error', function () {
    if (!bgWant || !bgWant.video || bgVideo.dataset.want !== bgWant.url) return;
    reportError('media', '背景视频加载失败，已回退纯色背景: ' + String(bgWant.raw).slice(0, 140));
    stopBg();
  });

  function applyBgColor() {
    app.style.setProperty('--bg-base', state.bgColor);
  }
  function applyBgDim() {
    els.bgDim.style.opacity = state.bgOverlayDepth.toFixed(3);
  }

  // ───────────────────────── custom standby image ─────────────────────────
  var standbyWant = null;
  var standbyWarned = Object.create(null);

  function applyStandbyAsset() {
    var raw = state.standbyPath || '';
    if (!raw) {
      if (standbyWant || els.logoUnit.classList.contains('is-custom')) {
        standbyWant = null;
        standbyImg.dataset.want = '';
        standbyImg.removeAttribute('src');
        standbyImg.hidden = true;
        els.logoUnit.classList.remove('is-custom');
        logoLayout();
      }
      return;
    }
    var url = normalizeMediaUrl(raw);
    if (!url) {
      if (!standbyWarned[raw]) { standbyWarned[raw] = 1; reportError('media', '待机图片地址无效，回退内置 Logo: ' + raw.slice(0, 120)); }
      if (standbyWant) {
        standbyWant = null; standbyImg.dataset.want = ''; standbyImg.removeAttribute('src'); standbyImg.hidden = true;
        els.logoUnit.classList.remove('is-custom'); logoLayout();
      }
      return;
    }
    if (standbyWant && standbyWant.url === url) return;
    standbyWant = { url: url, raw: raw };
    standbyImg.dataset.want = url;
    standbyImg.onload = function () {
      if (!standbyWant || standbyImg.dataset.want !== standbyWant.url) return;
      els.logoUnit.classList.add('is-custom');
      logoLayout();
    };
    standbyImg.onerror = function () {
      if (!standbyWant || standbyImg.dataset.want !== standbyWant.url) return;
      reportError('media', '待机图片加载失败，回退内置 Logo: ' + raw.slice(0, 120));
      standbyWant = null;
      standbyImg.dataset.want = '';
      standbyImg.hidden = true;
      els.logoUnit.classList.remove('is-custom');
      logoLayout();
    };
    standbyImg.hidden = false;
    standbyImg.src = url;
  }

  function logoLayout() {
    var w = viewW(), h = viewH();
    var portrait = isPortrait();
    var playing = app.dataset.state === 'playing';
    if (els.logoUnit.classList.contains('is-custom')) {
      els.logoUnit.style.setProperty('--logo-k', '1');
      var nw = standbyImg.naturalWidth || 1, nh = standbyImg.naturalHeight || 1;
      var aspect = nw / nh;
      var iw, ih;
      if (playing) {
        var ratio = clamp(state.logoSizePlaying, 0.04, 1.0) / 0.29;
        var kk = clamp(ratio, 0.35, 2.4);
        var maxH = h * (portrait ? 0.16 : 0.125) * kk;
        var maxW = w * (portrait ? 0.42 : 0.30) * kk;
        ih = Math.min(maxH, maxW / aspect);
        iw = ih * aspect;
      } else {
        var s = clamp(state.logoSizeStandby, 0.2, 2.0);
        iw = Math.min(w * 0.74 * s, h * 0.70 * s * aspect);
        ih = iw / aspect;
      }
      standbyImg.style.width = Math.max(8, Math.round(iw)) + 'px';
      standbyImg.style.height = Math.max(8, Math.round(ih)) + 'px';
      return;
    }
    var fitStandby = portrait
      ? Math.min(w * 0.78 / 420, h * 0.42 / 320)
      : Math.min(w * 0.74 / 480, h * 0.50 / 390);
    var fitPlaying = clamp(Math.min(w / 1280, h / 720), 0.55, 1.35) * 0.21 * (clamp(state.logoSizePlaying, 0.04, 1.0) / 0.29);
    var k = playing ? fitPlaying : fitStandby * clamp(state.logoSizeStandby, 0.2, 2.0);
    els.logoUnit.style.setProperty('--logo-k', k.toFixed(4));
  }

  // ───────────────────────── settings → visuals ─────────────────────────
  function resolvePerf() {
    var prev = perf.resolved;
    var p = clamp(Math.round(num(state.performanceMode, 0)), 0, 3);
    perf.resolved = p === 0 ? perf.auto : p;
    targetFps = perf.resolved === 1 ? 60 : (perf.resolved === 2 ? 30 : 20);
    els.renderValue.textContent = p === 0 ? ('AUTO · ' + PERF_NAMES[perf.resolved]) : PERF_NAMES[p];
    if (prev !== perf.resolved) initEmbers();
  }

  function applySettingsEffects() {
    var mode = clamp(Math.round(num(state.vizMode, 0)), 0, 2);
    state.vizMode = mode;
    app.dataset.mode = String(mode);
    els.modeValue.innerHTML = '<b>0' + (mode + 1) + '</b> ' + MODE_NAMES[mode].short;
    els.modeName.textContent = MODE_NAMES[mode].en;
    var fxIdx = clamp(Math.round(num(state.fxTexture, -1)), -1, 2);
    state.fxTexture = fxIdx;
    els.fxValue.textContent = FX_LABELS[fxIdx + 1] || 'OFF';
    if (mode === 1) {
      els.roLeftA.textContent = 'RADIAL ARRAY / 360°';
      els.roLeftB.textContent = '48 RAYS · ROT 0.07 RAD/S';
      els.roRightA.textContent = 'PEAK HOLD';
    }
    resolvePerf();
    applyBgColor();
    applyBgDim();
    applyBackground();
    applyStandbyAsset();
    logoLayout();
  }

  // ───────────────────────── canvas helpers ─────────────────────────
  function fitCanvas(cv, cssW, cssH, dpr) {
    var W = Math.max(1, Math.round(cssW * dpr));
    var H = Math.max(1, Math.round(cssH * dpr));
    if (cv.width !== W || cv.height !== H) { cv.width = W; cv.height = H; }
    var ctx = cv.getContext('2d');
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    return ctx;
  }
  function specDpr() {
    var d = (window.devicePixelRatio || 1) * zoomK;
    if (perf.resolved === 1) return Math.min(d, 2.4);
    if (perf.resolved === 2) return Math.min(d, 1.5);
    return 1;
  }
  function fxDpr() {
    var d = (window.devicePixelRatio || 1) * zoomK;
    return perf.resolved === 1 ? Math.min(d, 2.2) : Math.min(d, 1.25);
  }

  function barPath(ctx, x, y, w, h, r) {
    r = Math.min(r, w / 2, h);
    ctx.beginPath();
    ctx.moveTo(x, y + h);
    ctx.lineTo(x, y + r);
    ctx.quadraticCurveTo(x, y, x + r, y);
    ctx.lineTo(x + w - r, y);
    ctx.quadraticCurveTo(x + w, y, x + w, y + r);
    ctx.lineTo(x + w, y + h);
    ctx.closePath();
  }

  // ───────────────────────── ambient particles (restrained, no glow) ─────────────────────────
  // The backdrop base + scanlines (mv-bg) carry the motion. The ambient canvas
  // now draws ONLY a few small, crisp embers: no corner blooms, no bottom
  // waves, no circular pulse rings and no additive ('lighter') compositing —
  // so particles stay restrained and have no halo around them.
  var AMB_W = 960, AMB_H = 540;
  var embers = [];
  function makeEmber(anywhere) {
    return {
      x: Math.random() * AMB_W,
      y: anywhere ? AMB_H * (0.3 + Math.random() * 0.75) : AMB_H * (0.86 + Math.random() * 0.16),
      r: 0.45 + Math.random() * 0.9,
      vy: 8 + Math.random() * 14,
      vx: (Math.random() - 0.5) * 6,
      ph: Math.random() * TAU,
      sp: 0.4 + Math.random() * 1.1,
      warm: Math.random() < 0.7
    };
  }
  function initEmbers() {
    var n = perf.resolved === 1 ? 12 : (perf.resolved === 2 ? 7 : 0);
    if (embers.length > n) embers.length = n;
    while (embers.length < n) embers.push(makeEmber(true));
  }

  function drawAmbient(t, dt) {
    var c = ambCtx;
    c.setTransform(1, 0, 0, 1, 0, 0);
    c.globalAlpha = 1;
    c.globalCompositeOperation = 'source-over';
    c.clearRect(0, 0, AMB_W, AMB_H);
    var W = AMB_W, H = AMB_H;
    var energy = vis.energy, beat = vis.beat;

    // embers only — small crisp dots, normal compositing (no additive halo)
    if (embers.length) {
      for (var ek = 0; ek < embers.length; ek++) {
        var e = embers[ek];
        e.x += (e.vx + Math.sin(t * e.sp + e.ph) * 2.6) * dt;
        e.y -= e.vy * (0.7 + energy * 0.55 + beat * 0.3) * dt;
        if (e.y < -8) { e.y = H + 6; e.x = Math.random() * W; }
        if (e.x < -8) e.x = W + 8;
        if (e.x > W + 8) e.x = -8;
        var ea = (0.12 + 0.18 * Math.abs(Math.sin(t * e.sp + e.ph))) * (0.55 + energy * 0.4 + beat * 0.25);
        c.fillStyle = e.warm ? 'rgba(255,140,96,' + Math.min(0.55, ea).toFixed(3) + ')' : 'rgba(236,230,216,' + Math.min(0.5, ea).toFixed(3) + ')';
        c.beginPath();
        c.arc(e.x, e.y, e.r * (1 + beat * 0.16), 0, TAU);
        c.fill();
      }
    }

    c.globalCompositeOperation = 'source-over';
  }

  // ───────────────────────── rhythm textures (fx overlay) ─────────────────────────
  // Rebuilt for the restrained telemetry/LCD language: hard-edged lines and
  // square dots only (bone + orange), normal source-over compositing, no blur,
  // no glow, no soft waves. Low-alpha background texture, not foreground art.
  //   0 RULER  — a telemetry ruler whose ticks ride the spectrum + beat; a
  //              single playhead sweeps left -> right.
  //   1 MATRIX — a sparse square-dot matrix; beat crests light a band of dots
  //              and a slow scan column passes through.
  //   2 RASTER — segmented scan rows (dashes) that drift; beat opens the rows
  //              slightly and a scan band lifts the dashes it crosses.
  var fxWasActive = false;

  function drawFx(t, dt) {
    var tex = state.fxTexture;
    if (tex < 0) {
      if (fxWasActive) {
        var c0 = fxCanvas.getContext('2d');
        c0.setTransform(1, 0, 0, 1, 0, 0);
        c0.clearRect(0, 0, fxCanvas.width, fxCanvas.height);
        fxWasActive = false;
      }
      return;
    }
    fxWasActive = true;
    var W = viewW(), H = viewH();
    if (W < 8 || H < 8) return;
    var ctx = fitCanvas(fxCanvas, W, H, fxDpr());
    ctx.globalAlpha = 1;
    ctx.globalCompositeOperation = 'source-over';
    ctx.clearRect(0, 0, W, H);

    var low = perf.resolved === 3;
    var effTex = low ? 0 : tex;
    var amp = perf.resolved === 1 ? 1.0 : (perf.resolved === 2 ? 0.72 : 0.5);
    var high = perf.resolved === 1;

    if (effTex === 1) drawFxMatrix(ctx, W, H, t, amp, high);
    else if (effTex === 2) drawFxRaster(ctx, W, H, t, amp, high);
    else drawFxRuler(ctx, W, H, t, dt, amp, high);

    ctx.globalCompositeOperation = 'source-over';
    ctx.globalAlpha = 1;
  }

  // 0 — PULSE RULER
  function drawFxRuler(ctx, W, H, t, dt, amp, high) {
    var beat = vis.beat, energy = vis.energy, onset = vis.onsetFlash, bins = vis.bins;
    var n = high ? 76 : 42;
    var x0 = W * 0.085, x1 = W * 0.915;
    var midY = H * 0.68;
    var maxH = H * 0.048 * amp;
    var sweep = ((t * 0.07) % 1 + 1) % 1;
    var sweepX = x0 + (x1 - x0) * sweep;
    var tickW = Math.max(1, W * 0.0011);
    ctx.fillStyle = rgba(C.bone, '0.12');
    ctx.fillRect(x0, midY - 0.5, x1 - x0, 1);
    for (var i = 0; i < n; i++) {
      var xn = (i + 0.5) / n;
      var x = x0 + (x1 - x0) * xn;
      var bi = Math.min(bins.length - 1, Math.floor(xn * bins.length));
      var v = Math.max(0, bins[bi] || 0);
      var dx = (x - sweepX) / (W * 0.075);
      var sw = Math.exp(-dx * dx);
      var lag = 0.5 + 0.5 * Math.sin(xn * TAU * 1.6 - t * 1.25);
      var hh = (0.16 + 0.52 * Math.pow(v, 1.15) + 0.24 * sw * (0.35 + 0.65 * beat) + 0.16 * lag * energy) * maxH;
      if (i % 6 === 0) hh = Math.max(hh, maxH * 0.15);
      var hot = sw * (0.30 + 0.70 * beat) + Math.max(0, v - 0.50) * 0.9 + onset * sw * 0.6;
      var col = hot > 0.48 ? C.orangeSoft : C.bone;
      var a = Math.min(0.64, 0.17 + 0.36 * Math.min(1, hot) + 0.10 * energy);
      ctx.fillStyle = rgba(col, a.toFixed(3));
      ctx.fillRect(x - tickW / 2, midY - hh, tickW, hh * 2);
      if (i % 8 === 0) {
        ctx.fillStyle = rgba(C.bone, '0.24');
        ctx.fillRect(x - 1, midY - 1, 2, 2);
      }
    }
    ctx.fillStyle = rgba(C.orange, Math.min(0.72, 0.26 + 0.36 * beat).toFixed(3));
    ctx.fillRect(sweepX - 1, midY - maxH * 1.35, 2, maxH * 2.7);
  }

  // 1 — DOT MATRIX
  function drawFxMatrix(ctx, W, H, t, amp, high) {
    var beat = vis.beat, energy = vis.energy, onset = vis.onsetFlash;
    var cols = high ? 46 : 28;
    var rows = high ? 22 : 13;
    var x0 = W * 0.06, x1 = W * 0.94, y0 = H * 0.11, y1 = H * 0.89;
    var dx = (x1 - x0) / (cols - 1), dy = (y1 - y0) / (rows - 1);
    var dot = Math.max(1.4, W * 0.00145);
    var sweep = ((t * 0.06) % 1 + 1) % 1;
    var sweepX = x0 + (x1 - x0) * sweep;
    for (var r = 0; r < rows; r++) {
      var yn = (r + 0.5) / rows;
      var rowWave = Math.pow(0.5 + 0.5 * Math.sin(yn * TAU * 1.5 + t * 0.6), 4);
      for (var c = 0; c < cols; c++) {
        var xn = (c + 0.5) / cols;
        var x = x0 + c * dx, y = y0 + r * dy;
        var wave = 0.5 + 0.5 * Math.sin(xn * TAU * 2.4 + yn * 4.0 - t * 1.35);
        var crest = Math.pow(wave, 6);
        var sx = (x - sweepX) / (W * 0.07);
        var sw = Math.exp(-sx * sx);
        var a = 0.038 + 0.055 * energy
          + (0.12 + 0.42 * beat + 0.26 * onset) * crest * (0.5 + 0.5 * energy)
          + 0.18 * sw * (0.30 + 0.70 * beat)
          + 0.12 * beat * rowWave * Math.abs(Math.sin(xn * TAU * 1.5 + t * 0.8));
        if (a < 0.035) continue;
        var hot = crest * 0.8 + sw * 0.7 + rowWave * beat * 0.40;
        ctx.fillStyle = rgba(hot > 0.58 ? C.orangeSoft : C.bone, Math.min(0.68, a).toFixed(3));
        ctx.fillRect(x - dot / 2, y - dot / 2, dot, dot);
      }
    }
  }

  // 2 — SEGMENTED RASTER
  function drawFxRaster(ctx, W, H, t, amp, high) {
    var beat = vis.beat, energy = vis.energy, onset = vis.onsetFlash;
    var rows = high ? 9 : 5;
    var x0 = W * 0.045, x1 = W * 0.955;
    var y0 = H * 0.14, y1 = H * 0.86;
    var cols = high ? 66 : 38;
    var cellW = (x1 - x0) / cols;
    var dashW = Math.max(1.5, cellW * 0.62);
    var tick = Math.max(1, W * 0.0011);
    var sweep = ((t * 0.05) % 1 + 1) % 1;
    var sx = x0 + (x1 - x0) * sweep;
    var mid = (rows - 1) / 2;
    for (var r = 0; r < rows; r++) {
      var spread = 1 + (beat * 0.08 + onset * 0.05) * amp * (0.4 + Math.abs(r - mid) / Math.max(1, mid));
      var y = H * 0.5 + (y0 + (y1 - y0) * (rows === 1 ? 0.5 : r / (rows - 1)) - H * 0.5) * spread;
      var dashShift = Math.floor(t * 3.5 + r * 0.7);
      var band = Math.max(0, Math.sin(r * 1.3 + t * 0.9 - 1.2));
      for (var c = 0; c < cols; c++) {
        if (((c + dashShift) % 5) === 4) continue;   // drifting 4-on / 1-off dashes
        var xn = (c + 0.5) / cols;
        var x = x0 + c * cellW;
        var dx = (x - sx) / (W * 0.085);
        var sw = Math.exp(-dx * dx);
        var wave = Math.max(0, Math.sin(xn * TAU * 1.6 - t * 1.15 + r * 0.55));
        var a = 0.045 + 0.065 * energy
          + 0.34 * beat * wave * wave * (0.35 + 0.65 * band)
          + 0.30 * sw * (0.25 + 0.75 * beat + 0.35 * onset);
        if (a < 0.035) continue;
        var hot = sw * 0.8 + wave * wave * beat * 0.6;
        ctx.fillStyle = rgba(hot > 0.56 || (r % 3 === 1 && wave > 0.55) ? C.orangeSoft : C.bone, Math.min(0.58, a).toFixed(3));
        ctx.fillRect(x, y - tick / 2, dashW, tick);
      }
    }
  }

  function spawnPulseBump() {
    var W = viewW();
    vis.pulses.push({
      x: W * (0.14 + Math.random() * 0.72),
      w: 0.7 + Math.random() * 0.7,
      vx: 0.09 + Math.random() * 0.13,
      life: 1.0
    });
    if (vis.pulses.length > 12) vis.pulses.shift();
  }
  function stepPulseBumps(dt) {
    var W = viewW();
    for (var i = vis.pulses.length - 1; i >= 0; i--) {
      var p = vis.pulses[i];
      p.x -= W * p.vx * dt;
      p.life *= Math.exp(-dt / 0.55);
      if (p.life < 0.035 || p.x < -W * 0.2) vis.pulses.splice(i, 1);
    }
  }

  // ───────────────────────── spectrum: 0 mirrored bars ─────────────────────────
  function drawMirrored(ctx, W, H, t) {
    var n = NBINS;
    var padX = Math.max(10, W * 0.024);
    var usable = W - padX * 2;
    var slot = usable / n;
    var barW = Math.max(2, Math.min(slot * 0.58, 24));
    var baseY = H * 0.665;
    var topPad = Math.max(12, H * 0.065);
    var maxH = Math.max(16, baseY - topPad);
    var reflectMax = Math.max(6, H - baseY - 8);
    var beat = vis.beat, onset = vis.onsetFlash, energy = vis.energy;

    // base glow
    var g = ctx.createLinearGradient(0, baseY - maxH * 0.92, 0, baseY + 8);
    g.addColorStop(0, 'rgba(255,91,42,0)');
    g.addColorStop(0.72, 'rgba(255,91,42,' + (0.025 + energy * 0.08 + beat * 0.05).toFixed(3) + ')');
    g.addColorStop(1, 'rgba(255,91,42,' + (0.055 + energy * 0.12 + beat * 0.09).toFixed(3) + ')');
    ctx.fillStyle = g;
    ctx.fillRect(padX, baseY - maxH * 0.92, usable, maxH * 0.92 + 9);

    // horizontal guides
    ctx.lineWidth = 1;
    for (var k = 1; k <= 3; k++) {
      var gy = Math.round(baseY - maxH * k / 4) + 0.5;
      ctx.strokeStyle = k === 2 ? 'rgba(236,230,216,.09)' : 'rgba(236,230,216,.055)';
      ctx.beginPath(); ctx.moveTo(padX, gy); ctx.lineTo(W - padX, gy); ctx.stroke();
    }

    // baseline + ticks
    ctx.strokeStyle = 'rgba(236,230,216,.28)';
    ctx.beginPath(); ctx.moveTo(padX, baseY + 0.5); ctx.lineTo(W - padX, baseY + 0.5); ctx.stroke();
    // minor ticks at every log-band edge (0..48); major ticks exactly at the
    // labelled frequencies (true log-frequency x, matching the HTML axis).
    for (var ti = 0; ti <= n; ti++) {
      var tx = padX + ti * slot;
      ctx.fillStyle = 'rgba(236,230,216,.15)';
      ctx.fillRect(tx - 0.5, baseY + 4.5, 1, 2.5);
    }
    for (var ai = 0; ai < AXIS_FREQS.length; ai++) {
      var ax = padX + logFreqPos(AXIS_FREQS[ai]) * usable;
      ctx.fillStyle = 'rgba(236,230,216,.42)';
      ctx.fillRect(ax - 0.5, baseY + 4.5, 1, 5.5);
    }

    // bar gradients (shared)
    var grad = ctx.createLinearGradient(0, baseY, 0, baseY - maxH);
    grad.addColorStop(0, 'rgba(255,91,42,.96)');
    grad.addColorStop(0.36, 'rgba(255,112,62,.97)');
    grad.addColorStop(0.7, 'rgba(255,174,122,.97)');
    grad.addColorStop(1, 'rgba(247,239,222,.99)');
    var gradRef = ctx.createLinearGradient(0, baseY + 2, 0, baseY + Math.max(8, reflectMax));
    gradRef.addColorStop(0, 'rgba(255,110,64,.46)');
    gradRef.addColorStop(0.5, 'rgba(255,91,42,.16)');
    gradRef.addColorStop(1, 'rgba(255,91,42,0)');

    for (var i = 0; i < n; i++) {
      var v = clamp01(vis.bins[i]);
      var x = padX + i * slot + (slot - barW) / 2;
      var pulse = 1 + beat * 0.055;
      var h = Math.max(1.5, Math.min(maxH, logHeight(v) * BAR_HEIGHT_MAX * maxH * pulse + onset * 0.013 * maxH));
      // reflection
      var rh = Math.min(reflectMax, h * 0.52);
      if (rh > 1) {
        ctx.fillStyle = gradRef;
        ctx.fillRect(x, baseY + 2.5, barW, rh);
      }
      // main bar
      ctx.fillStyle = grad;
      barPath(ctx, x, baseY - h, barW, h, Math.min(barW * 0.42, 3.2));
      ctx.fill();
      // peak-hold cap
      var p = clamp01(vis.peaks[i]);
      if (p > 0.018) {
        var py = baseY - Math.min(maxH, logHeight(p) * BAR_HEIGHT_MAX * maxH) - 4.6;
        ctx.fillStyle = p > 0.55 ? 'rgba(248,241,226,.96)' : 'rgba(236,230,216,.72)';
        ctx.fillRect(x - 1, py, barW + 2, 1.7);
      }
    }

    // onset flash across the baseline
    if (onset > 0.02) {
      var og = ctx.createLinearGradient(0, baseY - 30, 0, baseY + 12);
      og.addColorStop(0, 'rgba(255,91,42,0)');
      og.addColorStop(0.82, 'rgba(255,120,70,' + (0.22 * onset).toFixed(3) + ')');
      og.addColorStop(1, 'rgba(255,91,42,0)');
      ctx.fillStyle = og;
      ctx.fillRect(padX, baseY - 30, usable, 42);
      ctx.fillStyle = 'rgba(255,176,124,' + (0.6 * onset).toFixed(3) + ')';
      ctx.fillRect(padX, baseY - 0.6, usable, 1.8);
    }
  }

  // ───────────────────────── spectrum: 1 radial array ─────────────────────────
  function drawRadial(ctx, W, H, t) {
    // Restrained radial instrument: 48 hard-edged radial bars (bone + orange
    // only), hairline calibration rings, an outer tick ring and one thin
    // rotating scan hairline. No glow, no radar wedge, no echo rings, no ray
    // halos and no "VJ" hub icon — the centre is a minimal crosshair reticle.
    var cx = W / 2, cy = H / 2;
    var Rmax = Math.max(30, Math.min(W * 0.385, H * 0.415));
    var R0 = Math.max(16, Math.min(W, H) * 0.082);
    var beat = vis.beat, onset = vis.onsetFlash;
    var rot = t * 0.045;
    ctx.save();
    ctx.lineCap = 'butt';

    // faint crosshair hairlines
    ctx.strokeStyle = 'rgba(236,230,216,.055)';
    ctx.lineWidth = 1;
    ctx.beginPath(); ctx.moveTo(Math.round(cx) + 0.5, cy - Rmax * 1.18); ctx.lineTo(Math.round(cx) + 0.5, cy + Rmax * 1.18); ctx.stroke();
    ctx.beginPath(); ctx.moveTo(cx - Rmax * 1.18, Math.round(cy) + 0.5); ctx.lineTo(cx + Rmax * 1.18, Math.round(cy) + 0.5); ctx.stroke();

    // calibration rings (hairline; outer dashed)
    ctx.strokeStyle = 'rgba(236,230,216,.095)';
    ctx.beginPath(); ctx.arc(cx, cy, Rmax * 0.52, 0, TAU); ctx.stroke();
    ctx.save();
    ctx.setLineDash([2, 7]);
    ctx.strokeStyle = 'rgba(236,230,216,.15)';
    ctx.beginPath(); ctx.arc(cx, cy, Rmax * 0.80, 0, TAU); ctx.stroke();
    ctx.restore();

    // outer calibrated tick ring (72 ticks, slow rotation, every 6th orange)
    var ringR = Rmax + 7;
    for (var q = 0; q < 72; q++) {
      var a = rot + (q / 72) * TAU;
      var major = q % 6 === 0;
      var r1 = ringR + (major ? 1.5 : 0), r2 = ringR + (major ? 8 : 4.5);
      ctx.strokeStyle = major ? 'rgba(255,91,42,.66)' : 'rgba(236,230,216,.24)';
      ctx.lineWidth = major ? 1.5 : 1;
      ctx.beginPath();
      ctx.moveTo(cx + Math.cos(a) * r1, cy + Math.sin(a) * r1);
      ctx.lineTo(cx + Math.cos(a) * r2, cy + Math.sin(a) * r2);
      ctx.stroke();
    }

    // baseline ring
    ctx.strokeStyle = 'rgba(236,230,216,.32)';
    ctx.lineWidth = 1;
    ctx.beginPath(); ctx.arc(cx, cy, R0 + 3, 0, TAU); ctx.stroke();

    // 48 radial bars — single hard strokes (no wide halo pass), butt caps
    var inner = R0 + 5;
    var barBase = Math.max(1.6, Math.min(3.6, W * 0.0032));
    for (var i = 0; i < NBINS; i++) {
      var ang = -Math.PI / 2 + (i / NBINS) * TAU;
      var v = clamp01(vis.bins[i]);
      var p = clamp01(vis.peaks[i]);
      var outer = inner + Math.pow(v, 0.9) * (Rmax - inner);
      var col = i < 10 ? C.orange : C.bone;
      var alpha = Math.min(0.95, (0.30 + v * 0.62 + beat * 0.06) * (i < 10 ? 1 : 0.86));
      ctx.strokeStyle = rgba(col, alpha.toFixed(3));
      ctx.lineWidth = barBase + v * 2.0;
      ctx.beginPath();
      ctx.moveTo(cx + Math.cos(ang) * inner, cy + Math.sin(ang) * inner);
      ctx.lineTo(cx + Math.cos(ang) * outer, cy + Math.sin(ang) * outer);
      ctx.stroke();
      // peak marker: tiny hard square, no glow
      if (p > 0.04) {
        var pr = inner + Math.pow(p, 0.9) * (Rmax - inner) + 5;
        var px = cx + Math.cos(ang) * pr, py = cy + Math.sin(ang) * pr;
        var psz = Math.max(1.6, W * 0.0021);
        ctx.fillStyle = rgba(C.bone, '0.84');
        ctx.fillRect(px - psz / 2, py - psz / 2, psz, psz);
      }
    }

    // small orange calibration ticks on the inner ring every 6 bands
    for (var k2 = 0; k2 < NBINS; k2 += 6) {
      var a2 = -Math.PI / 2 + (k2 / NBINS) * TAU;
      var rr = R0 + 3;
      ctx.strokeStyle = 'rgba(255,91,42,.5)';
      ctx.lineWidth = 1;
      ctx.beginPath();
      ctx.moveTo(cx + Math.cos(a2) * rr, cy + Math.sin(a2) * rr);
      ctx.lineTo(cx + Math.cos(a2) * (rr - 4), cy + Math.sin(a2) * (rr - 4));
      ctx.stroke();
    }

    // one thin rotating scan hairline (replaces the old filled radar wedge)
    var sa = ((t * 0.28) % TAU + TAU) % TAU;
    var sr = Rmax * 1.04;
    ctx.strokeStyle = 'rgba(236,230,216,.17)';
    ctx.lineWidth = 1;
    ctx.beginPath();
    ctx.moveTo(cx + Math.cos(sa) * (R0 + 9), cy + Math.sin(sa) * (R0 + 9));
    ctx.lineTo(cx + Math.cos(sa) * sr, cy + Math.sin(sa) * sr);
    ctx.stroke();
    var ex = cx + Math.cos(sa) * sr, ey = cy + Math.sin(sa) * sr;
    ctx.fillStyle = 'rgba(255,91,42,.72)';
    ctx.fillRect(ex - 1.5, ey - 1.5, 3, 3);

    // centre reticle (replaces the old radial-gradient hub with the "VJ" text)
    var hubR = R0 * 0.78;
    ctx.fillStyle = 'rgba(8,10,11,.94)';
    ctx.beginPath(); ctx.arc(cx, cy, hubR, 0, TAU); ctx.fill();
    ctx.strokeStyle = 'rgba(236,230,216,.46)';
    ctx.lineWidth = 1;
    ctx.beginPath(); ctx.arc(cx, cy, hubR, 0, TAU); ctx.stroke();
    // crosshair arms
    var arm = hubR * 0.46;
    ctx.strokeStyle = 'rgba(236,230,216,.44)';
    ctx.beginPath(); ctx.moveTo(cx - arm, cy + 0.5); ctx.lineTo(cx + arm, cy + 0.5); ctx.stroke();
    ctx.beginPath(); ctx.moveTo(cx + 0.5, cy - arm); ctx.lineTo(cx + 0.5, cy + arm); ctx.stroke();
    // four short orange arcs on the ring (beat-reactive), never a full ring
    ctx.strokeStyle = 'rgba(255,91,42,' + Math.min(0.9, 0.42 + beat * 0.36).toFixed(3) + ')';
    ctx.lineWidth = 1.4;
    for (var ca = 0; ca < 4; ca++) {
      var a0 = ca * Math.PI / 2 + Math.PI / 4 - 0.22;
      ctx.beginPath(); ctx.arc(cx, cy, hubR + 3.5, a0, a0 + 0.44); ctx.stroke();
    }
    // centre: a hard orange square dot (no letter / no icon)
    var dsz = Math.max(2.5, hubR * 0.16);
    ctx.fillStyle = 'rgba(255,91,42,.94)';
    ctx.fillRect(cx - dsz / 2, cy - dsz / 2, dsz, dsz);
    ctx.restore();
  }

  // ───────────────────────── spectrum: 2 waterfall (scrolling history) ─────────────────────────
  var wf = null;
  var WF_ROWS_N = WF_ROWS;
  var WF_COLS = NBINS;

  function initWaterfall() {
    if (wf) return;
    var off = document.createElement('canvas');
    off.width = WF_COLS;
    off.height = WF_ROWS_N;
    var octx = off.getContext('2d');
    var img = octx.createImageData(WF_COLS, WF_ROWS_N);
    var lut = new Uint8ClampedArray(256 * 3);
    var stops = [
      [0.00, 7, 10, 12],
      [0.14, 20, 13, 12],
      [0.34, 92, 32, 18],
      [0.56, 255, 91, 42],
      [0.76, 255, 150, 92],
      [0.90, 246, 226, 196],
      [1.00, 255, 248, 235]
    ];
    for (var i = 0; i < 256; i++) {
      var v = i / 255;
      var si = 0;
      while (si < stops.length - 2 && v > stops[si + 1][0]) si++;
      var a = stops[si], b = stops[si + 1];
      var f = clamp01((v - a[0]) / Math.max(1e-6, b[0] - a[0]));
      lut[i * 3] = a[1] + (b[1] - a[1]) * f;
      lut[i * 3 + 1] = a[2] + (b[2] - a[2]) * f;
      lut[i * 3 + 2] = a[3] + (b[3] - a[3]) * f;
    }
    // fill with baseline colour
    var d = img.data;
    for (var p = 0; p < WF_COLS * WF_ROWS_N; p++) {
      d[p * 4] = 7; d[p * 4 + 1] = 10; d[p * 4 + 2] = 12; d[p * 4 + 3] = 255;
    }
    octx.putImageData(img, 0, 0);
    wf = { off: off, octx: octx, img: img, lut: lut, acc: 0 };
  }

  function pushWaterfallRow() {
    if (!wf) initWaterfall();
    var d = wf.img.data;
    var rowBytes = WF_COLS * 4;
    d.copyWithin(rowBytes, 0, (WF_ROWS_N - 1) * rowBytes);
    var lut = wf.lut;
    for (var i = 0; i < WF_COLS; i++) {
      var v = clamp01(vis.bins[i]);
      var idx = Math.round(255 * Math.pow(v, 0.68));
      if (idx < 0) idx = 0; if (idx > 255) idx = 255;
      var o = i * 4;
      d[o] = lut[idx * 3]; d[o + 1] = lut[idx * 3 + 1]; d[o + 2] = lut[idx * 3 + 2]; d[o + 3] = 255;
    }
    wf.octx.putImageData(wf.img, 0, 0);
  }

  function drawWaterfall(ctx, W, H, t) {
    if (!wf) initWaterfall();
    var padX = Math.max(10, W * 0.024);
    var usable = W - padX * 2;
    // baseline fill
    ctx.fillStyle = '#070a0c';
    ctx.fillRect(0, 0, W, H);
    // history bitmap scaled up
    ctx.imageSmoothingEnabled = true;
    if ('imageSmoothingQuality' in ctx) ctx.imageSmoothingQuality = perf.resolved === 3 ? 'low' : 'medium';
    ctx.drawImage(wf.off, padX, 0, usable, H);
    ctx.imageSmoothingEnabled = true;

    // reading grid
    ctx.lineWidth = 1;
    ctx.strokeStyle = 'rgba(236,230,216,.07)';
    for (var c = 0; c <= 48; c += 6) {
      var gx = Math.round(padX + (c / 48) * usable) + 0.5;
      ctx.beginPath(); ctx.moveTo(gx, 0); ctx.lineTo(gx, H); ctx.stroke();
    }
    for (var r = 1; r < 6; r++) {
      var gy = Math.round((r / 6) * H) + 0.5;
      ctx.strokeStyle = r === 3 ? 'rgba(236,230,216,.1)' : 'rgba(236,230,216,.05)';
      ctx.beginPath(); ctx.moveTo(padX, gy); ctx.lineTo(W - padX, gy); ctx.stroke();
    }
    // left/right edge fade into panel
    var fl = ctx.createLinearGradient(padX, 0, padX + 34, 0);
    fl.addColorStop(0, 'rgba(7,10,12,.92)');
    fl.addColorStop(1, 'rgba(7,10,12,0)');
    ctx.fillStyle = fl; ctx.fillRect(padX, 0, 34, H);
    var fr = ctx.createLinearGradient(W - padX - 34, 0, W - padX, 0);
    fr.addColorStop(0, 'rgba(7,10,12,0)');
    fr.addColorStop(1, 'rgba(7,10,12,.92)');
    ctx.fillStyle = fr; ctx.fillRect(W - padX - 34, 0, 34, H);

    // live "now" strip at the top edge: peak ticks + orange hairline
    var slot = usable / 48;
    var beat = vis.beat, onset = vis.onsetFlash;
    for (var i = 0; i < 48; i++) {
      var x = padX + i * slot + slot / 2;
      var p = clamp01(vis.peaks[i]);
      var v = clamp01(vis.bins[i]);
      if (p > 0.02) {
        var th = 3 + p * 14;
        ctx.fillStyle = 'rgba(248,241,226,' + (0.5 + p * 0.4).toFixed(3) + ')';
        ctx.fillRect(x - 1, 0, 2, th);
      }
      ctx.fillStyle = 'rgba(255,140,90,' + (0.35 + v * 0.5).toFixed(3) + ')';
      ctx.fillRect(x - 1, 0, 2, 2 + v * 3);
    }
    ctx.fillStyle = 'rgba(255,91,42,' + (0.75 + onset * 0.25).toFixed(3) + ')';
    ctx.fillRect(padX, 0, usable, 1.6);
    if (onset > 0.03) {
      var og = ctx.createLinearGradient(0, 0, 0, 46);
      og.addColorStop(0, 'rgba(255,120,70,' + (0.28 * onset).toFixed(3) + ')');
      og.addColorStop(1, 'rgba(255,91,42,0)');
      ctx.fillStyle = og;
      ctx.fillRect(padX, 0, usable, 46);
    }
  }

  // ───────────────────────── spectrum dispatcher ─────────────────────────
  function drawSpectrum(t) {
    if (app.dataset.state !== 'playing') return;
    var cssW = els.spectrumWrap.clientWidth, cssH = els.spectrumWrap.clientHeight;
    if (cssW < 12 || cssH < 12) return;
    var dpr = specDpr();
    var ctx = fitCanvas(specCanvas, cssW, cssH, dpr);
    ctx.globalAlpha = 1;
    ctx.globalCompositeOperation = 'source-over';
    ctx.clearRect(0, 0, cssW, cssH);
    ctx.lineCap = 'butt';
    ctx.lineJoin = 'miter';
    ctx.textAlign = 'start';
    ctx.textBaseline = 'alphabetic';
    var mode = state.vizMode;
    if (mode === 1) drawRadial(ctx, cssW, cssH, t);
    else if (mode === 2) drawWaterfall(ctx, cssW, cssH, t);
    else drawMirrored(ctx, cssW, cssH, t);
  }

  // ───────────────────────── standby signal carrier strip ─────────────────────────
  function drawCarrier(t) {
    var cssW = carrierCanvas.clientWidth;
    var cssH = carrierCanvas.clientHeight || 26;
    if (cssW < 12) return;
    var dpr = Math.min((window.devicePixelRatio || 1) * zoomK, perf.resolved === 1 ? 2.4 : 1.5);
    var ctx = fitCanvas(carrierCanvas, cssW, cssH, dpr);
    ctx.clearRect(0, 0, cssW, cssH);
    var n = 48;
    var slot = cssW / n;
    var bw = Math.max(2, Math.min(slot * 0.5, 7));
    var baseY = cssH - 4;
    var maxH = cssH - 8;
    ctx.strokeStyle = 'rgba(236,230,216,.14)';
    ctx.lineWidth = 1;
    ctx.beginPath(); ctx.moveTo(0, baseY + 0.5); ctx.lineTo(cssW, baseY + 0.5); ctx.stroke();
    var beat = vis.beat;
    for (var i = 0; i < n; i++) {
      var v = clamp01(vis.bins[i]);
      var h = Math.max(1.2, Math.min(maxH, (v * (1 + beat * 0.25) + 0.035) * maxH));
      var x = i * slot + (slot - bw) / 2;
      var col = i < 10 ? C.orange : (i >= 28 ? C.cyan : C.bone);
      ctx.fillStyle = rgba(col, (0.38 + v * 0.55 + beat * 0.1).toFixed(3));
      ctx.fillRect(x, baseY - h, bw, h);
      var p = clamp01(vis.peaks[i]);
      if (p > 0.04) {
        ctx.fillStyle = 'rgba(236,230,216,.55)';
        ctx.fillRect(x, baseY - Math.min(maxH, p * maxH) - 1.5, bw, 1);
      }
    }
  }

  // ───────────────────────── main signal step ─────────────────────────
  var sig = new Float32Array(NBINS);

  function stepSignal(dt, t) {
    var demo = demoActive();
    var useIdle = false;
    var liveBeat = 0, liveOnset = 0, livePeak = 0;
    var stale = false;
    if (demo) {
      if (demoHasTrack) {
        var r = demoGroove(t, sig);
        liveBeat = r.beat; liveOnset = r.onset; livePeak = r.peak;
      } else {
        var r2 = idleSignal(t, sig);
        liveBeat = r2.beat; liveOnset = r2.onset; livePeak = r2.peak;
      }
    } else {
      stale = (nowMs() - state._signalAt) > 420;
      liveBeat = stale ? 0 : state.beat;
      liveOnset = stale ? 0 : state.onset;
      livePeak = state.peak;
      if ((!state.hasTrack && !state.running) || (state.binsEnergy < 0.0025 && liveBeat < 0.05)) {
        useIdle = true;
        var r3 = idleSignal(t, sig);
        liveBeat = r3.beat; liveOnset = r3.onset; livePeak = Math.max(livePeak, r3.peak);
      } else {
        for (var i = 0; i < NBINS; i++) sig[i] = state.bins[i];
      }
    }

    // smoothing (fast attack, slow release)
    var attack = 1 - Math.exp(-dt / 0.045);
    var release = 1 - Math.exp(-dt / 0.20);
    var sum = 0, bass = 0, mid = 0, treb = 0;
    for (var j = 0; j < NBINS; j++) {
      var target = clamp01(sig[j]);
      var cur = vis.bins[j];
      cur += (target - cur) * (target > cur ? attack : release);
      if (cur < 0.0002) cur = 0;
      vis.bins[j] = cur;
      sum += cur;
      if (j < 8) bass += cur;
      else if (j < 24) mid += cur;
      else treb += cur;
    }
    vis.bass = bass / 8;
    vis.mid = mid / 16;
    vis.treble = treb / 24;
    var targetEnergy = sum / NBINS;
    vis.energy += (targetEnergy - vis.energy) * (1 - Math.exp(-dt / 0.10));

    // beat / onset envelope
    var beatT = clamp01(liveBeat);
    vis.beat = Math.max(beatT, vis.beat * Math.exp(-dt / 0.23));
    var rise = beatT - vis.prevRawBeat;
    var onsetNow = (liveOnset > 0.35) || (rise > 0.22);
    vis.prevRawBeat = beatT;

    if (onsetNow) {
      vis.kick = Math.min(1.6, vis.kick + 1.0);
      vis.onsetFlash = 1;
      spawnPulseBump();
      if (embers.length) {
        for (var e = 0; e < 3; e++) {
          var em = embers[Math.floor(Math.random() * embers.length)];
          if (em) { em.y = Math.min(em.y, AMB_H * 0.86); em.vy = 10 + Math.random() * 16; }
        }
      }
    }
    vis.onsetFlash *= Math.exp(-dt / 0.24);
    vis.kick *= Math.exp(-dt / 0.19);
    if (vis.onsetFlash < 0.002) vis.onsetFlash = 0;

    // peak readout (snapshot peak; fall back to a derived level)
    var pTarget = clamp01(livePeak);
    if (pTarget <= 0.001) pTarget = clamp01(0.12 + Math.max(vis.bass, vis.mid) * 0.75);
    vis.peak += (pTarget - vis.peak) * (1 - Math.exp(-dt / 0.11));

    // per-bin peak-hold caps
    for (var k = 0; k < NBINS; k++) {
      var v = vis.bins[k];
      if (v >= vis.peaks[k]) { vis.peaks[k] = v; vis.peakHold[k] = 0.11; }
      else {
        vis.peakHold[k] -= dt;
        if (vis.peakHold[k] <= 0) {
          vis.peaks[k] = Math.max(v, vis.peaks[k] - dt * 0.62);
          if (vis.peaks[k] < 0.004) vis.peaks[k] = 0;
        }
      }
    }

    // waterfall history always records while a track is on screen (so mode switches are instant)
    if (app.dataset.state === 'playing') {
      if (!wf) initWaterfall();
      wf.acc += dt;
      var interval = 1 / 48;
      var guard = 0;
      while (wf.acc >= interval && guard < 3) { wf.acc -= interval; pushWaterfallRow(); guard++; }
      if (wf.acc > interval * 3) wf.acc = 0;
    }

    stepPulseBumps(dt);
  }

  // ───────────────────────── DOM readouts ─────────────────────────
  var uiAcc = 0;
  var onsetOn = false;
  function uiTick(force) {
    var pct = Math.round(clamp01(vis.peak) * 100);
    lcdSet(els.lcdPeak, 'peak', String(Math.max(0, Math.min(100, pct))));
    els.beatNum.textContent = clamp01(vis.beat).toFixed(2);
    els.beatFill.style.width = Math.round(clamp01(vis.beat) * 100) + '%';
    var on = vis.onsetFlash > 0.32;
    if (on !== onsetOn) { onsetOn = on; els.onsetDot.classList.toggle('is-on', on); }
    if (state.vizMode === 1) els.roRightB.textContent = clamp01(vis.peak).toFixed(2);
    var cdot = vis.beat > 0.25;
    if (els.carrierDot && els.carrierDot.classList.contains('is-on') !== cdot) els.carrierDot.classList.toggle('is-on', cdot);
    if (force) { /* immediate refresh */ }
  }

  // ───────────────────────── performance auto (0=auto) ─────────────────────────
  function perfMonitor(cost, dt) {
    vis.fpsAvg = vis.fpsAvg ? vis.fpsAvg * 0.94 + (1 / Math.max(0.001, dt)) * 0.06 : 1 / dt;
    if (state.performanceMode !== 0) return;
    perfStat.sum += cost;
    perfStat.n++;
    if (perfStat.n >= 40) {
      var avg = perfStat.sum / perfStat.n;
      perfStat.sum = 0; perfStat.n = 0;
      var tNow = nowMs();
      if (tNow - perfStat.lastSwitch > 3500) {
        if (avg > 11 && perf.auto < 3) {
          perf.auto++;
          perfStat.lastSwitch = tNow;
          perfStat.good = 0;
          resolvePerf();
        } else if (avg < 3.2 && perf.auto > 1) {
          perfStat.good++;
          if (perfStat.good >= 4) {
            perf.auto--; perfStat.lastSwitch = tNow; perfStat.good = 0;
            resolvePerf();
          }
        } else {
          perfStat.good = 0;
        }
      }
    }
  }

  // ───────────────────────── animation loop ─────────────────────────
  var lastFrameAt = -1e9;
  var lastT = 0;
  var started = false;

  function loop() {
    window.requestAnimationFrame(loop);
    var pnow = nowMs();
    var interval = 1000 / targetFps;
    if (pnow - lastFrameAt < interval - 1.2) return;
    var dt = lastT ? (pnow - lastT) / 1000 : 0.016;
    if (!(dt > 0)) dt = 0.016;
    if (dt > 0.07) dt = 0.07;
    lastT = pnow;
    lastFrameAt = pnow;
    var t0 = nowMs();
    step(dt, pnow / 1000);
    var cost = nowMs() - t0;
    lastCost = cost;
    vis.lastCost = cost;
    perfMonitor(cost, dt);
    if (!started) {
      started = true;
      document.body.classList.add('is-ready');
      document.body.classList.remove('is-booting');
    }
    if (!readyPosted) {
      readyPosted = true;
      tickClock(true);
      post({ type: 'ready', version: VERSION, demo: demoActive(), bridge: hasBridge, viewport: [window.innerWidth, window.innerHeight], dpr: window.devicePixelRatio || 1 });
    }
  }

  function step(dt, t) {
    vis.frames++;
    stepSignal(dt, t);
    drawAmbient(t, dt);
    drawFx(t, dt);
    if (app.dataset.state === 'playing') drawSpectrum(t);
    else drawCarrier(t);
    // stage bloom follows the rhythm (cheap direct style, no CSS var invalidation cascade)
    els.stageGlow.style.opacity = (0.11 + vis.energy * 0.34 + vis.beat * 0.3 + vis.onsetFlash * 0.12).toFixed(3);
    uiAcc += dt;
    if (uiAcc >= 0.085) { uiAcc = 0; uiTick(false); }
    tickClock(false);
  }

  // ───────────────────────── keyboard / window chrome (JS side) ─────────────────────────
  var nativeFullscreen = false;
  var hasNativeState = false;

  function requestFullscreenToggle() {
    if (hasBridge) { post({ type: 'key', key: 'f' }); return; }
    try {
      if (document.fullscreenElement) { if (document.exitFullscreen) document.exitFullscreen(); }
      else if (document.documentElement.requestFullscreen) { var p = document.documentElement.requestFullscreen(); if (p && p.catch) p.catch(function () {}); }
      else if (document.documentElement.webkitRequestFullscreen) { document.documentElement.webkitRequestFullscreen(); }
    } catch (e) {}
  }
  function requestClose() {
    if (hasBridge) { post({ type: 'key', key: 'escape' }); return; }
    try { window.close(); } catch (e) {}
  }

  window.addEventListener('keydown', function (ev) {
    if (ev.metaKey || ev.ctrlKey || ev.altKey) return;
    var k = ev.key;
    if (k === 'f' || k === 'F') {
      ev.preventDefault();
      requestFullscreenToggle();
    } else if (k === 'Escape' || k === 'Esc') {
      ev.preventDefault();
      if (hasBridge) post({ type: 'key', key: 'escape' });
    }
  });

  els.btnFull.addEventListener('click', function (ev) { ev.stopPropagation(); requestFullscreenToggle(); });
  els.btnClose.addEventListener('click', function (ev) { ev.stopPropagation(); requestClose(); });

  // drag the borderless window by its top rail (native does the pointer tracking)
  els.topbar.addEventListener('pointerdown', function (ev) {
    if (ev.button !== 0) return;
    if (ev.target && ev.target.closest && ev.target.closest('button')) return;
    if (nativeFullscreen || !hasBridge) return;
    post({ type: 'dragStart' });
  });
  els.topbar.addEventListener('dblclick', function (ev) {
    if (ev.target && ev.target.closest && ev.target.closest('button')) return;
    requestFullscreenToggle();
  });

  // custom resize handles (windowed only) — native tracks the drag
  Array.prototype.forEach.call(document.querySelectorAll('.rz'), function (el) {
    el.addEventListener('pointerdown', function (ev) {
      if (ev.button !== 0) return;
      if (nativeFullscreen || !hasBridge) return;
      ev.preventDefault();
      ev.stopPropagation();
      post({ type: 'resizeStart', edge: el.getAttribute('data-edge') || 'se' });
    });
  });

  // cursor auto-hide while fullscreen
  var cursorTimer = 0;
  window.addEventListener('pointermove', function () {
    document.body.classList.remove('cursor-idle');
    if (cursorTimer) clearTimeout(cursorTimer);
    cursorTimer = setTimeout(function () {
      if (nativeFullscreen) document.body.classList.add('cursor-idle');
    }, 2600);
  }, { passive: true });

  // browser-only fullscreen fallback sync
  document.addEventListener('fullscreenchange', function () {
    if (hasBridge) return;
    var fs = !!document.fullscreenElement;
    nativeFullscreen = fs;
    document.body.classList.toggle('is-fullscreen', fs);
    document.body.classList.toggle('is-windowed', !fs);
    if (!fs) document.body.classList.remove('cursor-idle');
  });

  // native → page
  function onNativeState(st) {
    if (!st || typeof st !== 'object') return;
    if (typeof st.fullscreen === 'boolean') {
      hasNativeState = true;
      nativeFullscreen = st.fullscreen;
      document.body.classList.toggle('is-fullscreen', st.fullscreen);
      document.body.classList.toggle('is-windowed', !st.fullscreen);
      if (!st.fullscreen) document.body.classList.remove('cursor-idle');
    }
  }
  function onCloseRequest() {
    document.body.classList.add('is-closing');
  }
  function setDemo(on) {
    if (on) { demoForced = true; }
    else { demoForced = false; demoDisabled = true; }
    syncPresentation(false);
  }

  // ───────────────────────── resize / layout ─────────────────────────
  var resizePending = false;
  function onResize() {
    if (resizePending) return;
    resizePending = true;
    window.requestAnimationFrame(function () {
      resizePending = false;
      applyZoom();
      fitTitle();
      logoLayout();
    });
  }
  window.addEventListener('resize', onResize);
  window.addEventListener('orientationchange', onResize);
  if (window.ResizeObserver) {
    try {
      var ro = new ResizeObserver(function () { onResize(); });
      ro.observe(els.spectrumWrap);
      ro.observe(els.title.parentElement || els.title);
    } catch (e) {}
  }

  // ───────────────────────── public API ─────────────────────────
  function getState() {
    return {
      version: VERSION,
      ready: readyPosted,
      demo: demoActive(),
      demoForced: demoForced,
      receivedUpdate: receivedUpdate,
      track: app.dataset.state || 'standby',
      hasTrack: effectiveTrack().hasTrack,
      title: els.title.textContent,
      artist: els.artist.textContent,
      album: state.album,
      conf: state.conf,
      coverPath: effectiveTrack().coverPath,
      trackId: state.trackId,
      vizMode: state.vizMode,
      fxTexture: state.fxTexture,
      performanceMode: state.performanceMode,
      perfResolved: perf.resolved,
      targetFps: targetFps,
      bgMode: state.bgMode,
      bgActive: app.classList.contains('has-media'),
    bgColor: state.bgColor,
    bgOverlayDepth: state.bgOverlayDepth,
    djName: state.djName,
      logoCustom: els.logoUnit.classList.contains('is-custom'),
      logoK: els.logoUnit.style.getPropertyValue('--logo-k'),
      coverProcedural: coverIsProcedural,
      coverLoaded: coverImg.classList.contains('is-loaded'),
      nativeFullscreen: nativeFullscreen,
      hasBridge: hasBridge,
      frames: vis.frames,
      lastCostMs: vis.lastCost,
      peak: +vis.peak.toFixed(3),
      beat: +vis.beat.toFixed(3),
      onsetFlash: +vis.onsetFlash.toFixed(3),
      energy: +vis.energy.toFixed(3),
      binsLen: vis.bins.length,
      bins: Array.prototype.map.call(vis.bins, function (v) { return +v.toFixed(3); }),
      titleFontPx: els.title.style.getPropertyValue('--title-size'),
      viewport: [window.innerWidth, window.innerHeight],
      designViewport: [Math.round(viewW()), Math.round(viewH())],
      zoom: +zoomK.toFixed(3),
      dpr: window.devicePixelRatio || 1,
      status: els.statusText.textContent,
      statusKind: els.statusPill.dataset.kind || ''
    };
  }

  var api = {
    version: VERSION,
    update: update,
    onNativeState: onNativeState,
    onCloseRequest: onCloseRequest,
    setDemo: setDemo,
    getState: getState,
    refresh: function () { applySettingsEffects(); syncPresentation(true); uiTick(true); },
    requestFullscreenToggle: requestFullscreenToggle,
    requestClose: requestClose
  };
  window.VJViz = api;
  window.vjVizUpdate = update;

  // ───────────────────────── boot ─────────────────────────
  function boot() {
    try {
      applyZoom();
      app.style.setProperty('--bg-base', state.bgColor);
      els.bgDim.style.opacity = state.bgOverlayDepth.toFixed(3);
      lcdMount(els.lcdIndex, '03');
      lcdMount(els.lcdPeak, '00');
      lcdVals.index = '03'; lcdVals.peak = '00';
      initWaterfall();
      initEmbers();
      applySettingsEffects();
      syncPresentation(true);
      tickClock(true);
      logoLayout();
      window.requestAnimationFrame(loop);
      // demo-active pages that never receive an update should still say "ready" even if rAF is throttled
      setTimeout(function () {
        if (!started) { started = true; document.body.classList.add('is-ready'); document.body.classList.remove('is-booting'); }
        if (!readyPosted) {
          readyPosted = true;
          tickClock(true);
          post({ type: 'ready', version: VERSION, demo: demoActive(), bridge: hasBridge, viewport: [window.innerWidth, window.innerHeight], dpr: window.devicePixelRatio || 1 });
        }
      }, 700);
    } catch (err) {
      reportError('boot', err && err.message ? err.message : String(err));
    }
  }

  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', boot);
  else boot();
})();
