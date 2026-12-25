/* ==========================================================================
   VJVision 3.0 — motion-v3 (based on motion-v2)
   Longer, composed industrial transitions + crisp HUD power-on flicker.
   v3: zoom-safe old-title clone (no half-size text), exit font-size lock,
       double-layer cover crossfade inside the continuous .cover-spin wrapper.

   STANDBY → NOW PLAYING
     standby slides/fades out 0.38s (cubic-bezier(0.22,1,0.36,1))
     cover / info+meta / spectrum stagger at 0 / 95 / 190 ms, each 0.69–0.72s
     (total ≈0.91s) + 0.72s signal-lock line sweep + 3-step info flicker
   NOW PLAYING → STANDBY
     modules retract in 0.34–0.36s (fill:both until .playing hides at 0.42s)
     standby layer waits 0.22s then slides in over 0.72s (total ≈0.94s)
     + 2-step STANDBY power-on flicker at landing
   Track change
     old title clone exits 0.28s and is removed → new info enters after 0.28s
     over 0.60s (total 0.88s, strictly sequential) + 3-step title flicker
     cover old art cross-fades over 0.66s, disc nudge 0.68s; spin never stops
     spectrum update is never delayed
   All flicker/transition animations are generation-guarded and cancelled on
   rapid cuts or state changes; prefers-reduced-motion disables everything.
   ========================================================================== */
(function () {
  'use strict';
  if (window.__VJVisionMotion) return;
  var VJViz = window.VJViz;
  if (!VJViz || typeof VJViz.update !== 'function') return;

  var originalUpdate = VJViz.update;
  var app = document.getElementById('app');
  var mq = window.matchMedia ? window.matchMedia('(prefers-reduced-motion: reduce)') : null;
  var reduce = !!(mq && mq.matches);

  var EASE = 'cubic-bezier(0.22, 1, 0.36, 1)';
  var EASE_IN = 'cubic-bezier(0.4, 0, 0.8, 0.6)';

  var T = {
    enterCover: 700, enterInfo: 690, enterSpec: 720,
    enterInfoDelay: 95, enterSpecDelay: 190,
    enterSweepDelay: 190, enterSweepDur: 720, enterFlickerAt: 420,
    exitCover: 360, exitCoverDelay: 40, exitInfo: 340, exitSpec: 350, exitSpecDelay: 20,
    trackOut: 280, trackInDelay: 280, trackIn: 600, trackRapidIn: 560,
    trackSweepDelay: 200, trackSweepDur: 720, trackFlickerAt: 540, rapidFlickerAt: 240,
    // cover crossfade: outgoing art 1→0 (0..380 ms), incoming art 0→1
    // (280..840 ms), aligning with the 280 ms title-out / 280+600 ms
    // title-in rhythm (0.88 s total).
    coverOut: 380, coverInDelay: 280, coverIn: 560, coverNudge: 680,
    infoFlickerDur: 270, badgeFlickerDur: 240,
    standbyFlickerAt: 700, standbyFlickerDur: 260
  };

  /* crisp opacity-step flicker: held levels with ~4–5ms edges (linear between
     adjacent offsets), never a slow pulse. */
  var FLICKER_INFO = [
    { opacity: 1, offset: 0 },
    { opacity: 1, offset: 0.13 },
    { opacity: 0.22, offset: 0.145 },
    { opacity: 0.22, offset: 0.285 },
    { opacity: 1, offset: 0.30 },
    { opacity: 1, offset: 0.49 },
    { opacity: 0.45, offset: 0.505 },
    { opacity: 0.45, offset: 0.64 },
    { opacity: 1, offset: 0.655 },
    { opacity: 1, offset: 0.82 },
    { opacity: 0.66, offset: 0.835 },
    { opacity: 0.66, offset: 0.915 },
    { opacity: 1, offset: 0.93 },
    { opacity: 1, offset: 1 }
  ];
  var FLICKER_BADGE = [
    { opacity: 1, offset: 0 },
    { opacity: 1, offset: 0.12 },
    { opacity: 0.22, offset: 0.14 },
    { opacity: 0.22, offset: 0.34 },
    { opacity: 1, offset: 0.36 },
    { opacity: 1, offset: 0.58 },
    { opacity: 0.45, offset: 0.60 },
    { opacity: 0.45, offset: 0.76 },
    { opacity: 1, offset: 0.78 },
    { opacity: 1, offset: 1 }
  ];

  var lastPlaying = null;
  var lastInfo = '';
  var lastCover = '';
  var stateGen = 0;
  var trackGen = 0;
  var coverGen = 0;
  var stateAnims = [];
  var trackAnims = [];
  var coverAnims = [];
  var standbyAnims = [];
  var flickerAnims = [];
  var oldTrackClone = null;
  var infoTransition = false;
  var exitTypeLocks = [];
  var sweepTimers = [];
  var energy = 0;
  var lastEnergyAt = 0;
  var lastEnergyWritten = -1;
  var stats = { updates: 0, extraMs: 0 };

  function num(v) { v = Number(v); return isFinite(v) ? v : 0; }
  function clamp(v, a, b) { return v < a ? a : (v > b ? b : v); }
  function q(sel) { return document.querySelector(sel); }
  function qa(sel) { return Array.prototype.slice.call(document.querySelectorAll(sel)); }
  function elAnim(el, frames, opts) {
    if (!el || reduce) return null;
    try { return el.animate(frames, opts); } catch (e) { return null; }
  }
  function cancelAnims(list) {
    for (var i = 0; i < list.length; i++) { try { list[i].cancel(); } catch (e) {} }
    list.length = 0;
  }
  function clearFlickers() { cancelAnims(flickerAnims); }

  /* ───────────────────────── crisp HUD flicker ─────────────────────────── */
  function playFlicker(el, delay, duration, profile) {
    if (!el || reduce) return;
    var frames = profile === 'info' ? FLICKER_INFO : FLICKER_BADGE;
    var a = elAnim(el, frames, {
      duration: duration, delay: delay, easing: 'linear', fill: 'none'
    });
    if (!a) return;
    flickerAnims.push(a);
    a.finished.then(function () {
      var i = flickerAnims.indexOf(a);
      if (i >= 0) flickerAnims.splice(i, 1);
    }).catch(function () {});
  }

  function playInfoFlicker(base, rapid) {
    if (reduce) return;
    var infoDur = rapid ? 250 : T.infoFlickerDur;
    var badgeDur = rapid ? 220 : T.badgeFlickerDur;
    // power-on synchronisation: title + artist first, badges / micro-labels just after
    playFlicker(q('.playing .title'), base, infoDur, 'info');
    playFlicker(q('.playing .artist-row'), base + 15, infoDur, 'info');
    playFlicker(q('.playing .now-state'), base + 45, badgeDur, 'badge');
    playFlicker(q('.playing .now-tag'), base + 45, badgeDur, 'badge');
    playFlicker(q('.playing .sp-index'), base + 75, badgeDur, 'badge');
  }

  /* ───────────────────────── dynamic background ───────────────────────── */
  function injectBackgrounds() {
    if (!app || !document.querySelector('.stage') || document.getElementById('winStandby') === null) return;
    if (app.querySelector('.mv-bg-playing')) return;
    var art = [
      '<span class="mv-scanband"></span>',
      '<span class="mv-scanline"></span>'
    ].join('');
    var playingBg = document.createElement('div');
    playingBg.className = 'mv-bg mv-bg-playing';
    playingBg.setAttribute('aria-hidden', 'true');
    playingBg.innerHTML = art;
    var stage = app.querySelector('.stage');
    app.insertBefore(playingBg, stage); // z-index 5: above bg-grid, below fxCanvas 6 / stage 10

    var sb = document.getElementById('winStandby');
    if (sb) {
      var sbBg = document.createElement('div');
      sbBg.className = 'mv-bg mv-bg-standby';
      sbBg.setAttribute('aria-hidden', 'true');
      sbBg.innerHTML = art;
      sb.insertBefore(sbBg, sb.firstChild); // z-index 1 inside standby: behind copy/index/HUD
    }
  }

  /* ───────────────────────── signal-lock feedback ───────────────────────── */
  function pulseDot() {
    if (reduce) return;
    var dot = q('.playing .tag-dot');
    if (!dot) return;
    try {
      dot.animate([{ opacity: 1 }, { opacity: 0.35 }, { opacity: 1 }, { opacity: 0.6 }, { opacity: 1 }],
        { duration: 520, easing: 'ease-out' });
    } catch (e) {}
  }

  function clearSweeps() {
    for (var i = 0; i < sweepTimers.length; i++) clearTimeout(sweepTimers[i]);
    sweepTimers.length = 0;
    qa('.mv-lock-sweep').forEach(function (n) { if (n.parentNode) n.parentNode.removeChild(n); });
  }

  function runLockSweep(delay, duration) {
    clearSweeps();
    if (reduce) return;
    var t = setTimeout(function () {
      sweepTimers = [];
      var meta = q('.playing .meta-strip');
      if (!meta) return;
      var r = meta.getBoundingClientRect();
      if (!(r.width > 20)) return;
      var ar = app.getBoundingClientRect();
      var z = parseFloat(app.style.zoom) || 1;
      var wrap = document.createElement('div');
      wrap.className = 'mv-lock-sweep';
      wrap.setAttribute('aria-hidden', 'true');
      // #app is CSS-zoomed on large screens: use app-local layout px (÷ zoom)
      // so the 1-device-px sweep still sits exactly on the meta-strip edge.
      wrap.style.left = ((r.left - ar.left) / z).toFixed(2) + 'px';
      wrap.style.top = ((r.bottom - 1 - ar.top) / z).toFixed(2) + 'px';
      wrap.style.width = (r.width / z).toFixed(2) + 'px';
      wrap.style.height = (1 / z).toFixed(3) + 'px';
      var inner = document.createElement('i');
      wrap.appendChild(inner);
      app.appendChild(wrap);
      var D = duration || 720;
      try {
        var a1 = inner.animate(
          [{ transform: 'translate3d(-110%,0,0)' }, { transform: 'translate3d(300%,0,0)' }],
          { duration: D, easing: 'cubic-bezier(0.22, 0.8, 0.2, 1)', fill: 'both' }
        );
        var a2 = wrap.animate(
          [{ opacity: 0 }, { opacity: 0.95 }, { opacity: 0.9 }, { opacity: 0 }],
          { duration: D, easing: 'linear', fill: 'both' }
        );
        Promise.all([a1.finished, a2.finished]).then(
          function () { if (wrap.parentNode) wrap.remove(); },
          function () { if (wrap.parentNode) wrap.remove(); }
        );
        setTimeout(function () { if (wrap.parentNode) wrap.remove(); }, D + 200);
      } catch (e) { if (wrap.parentNode) wrap.remove(); }
      pulseDot();
    }, Math.max(0, delay || 0));
    sweepTimers.push(t);
  }

  /* ───────────────────────── helpers ───────────────────────── */
  function currentCoverSrc() {
    var img = document.getElementById('coverImg');
    return img ? img.src : '';
  }

  // Lock the last title/artist/album px size for the whole playing → standby
  // exit. WAAPI only fades/slides modules; this pin guarantees no late
  // fitTitle() / ResizeObserver / zoom change can shrink the text mid-exit.
  function clearExitTypeLocks() {
    for (var i = 0; i < exitTypeLocks.length; i++) {
      var it = exitTypeLocks[i];
      if (it && it.el) { it.el.style.fontSize = ''; it.el.style.lineHeight = ''; }
    }
    exitTypeLocks = [];
  }
  function lockExitTypeSizes() {
    clearExitTypeLocks();
    var sels = ['.title', '.artist', '.album'];
    for (var i = 0; i < sels.length; i++) {
      var el = q('.playing ' + sels[i]);
      if (!el) continue;
      var cs = getComputedStyle(el);
      exitTypeLocks.push({ el: el, fontSize: cs.fontSize, lineHeight: cs.lineHeight });
      el.style.fontSize = cs.fontSize;
      el.style.lineHeight = cs.lineHeight;
    }
  }

  function resetTrackMotion() {
    clearExitTypeLocks();
    cancelAnims(trackAnims);
    if (oldTrackClone && oldTrackClone.parentNode) oldTrackClone.remove();
    oldTrackClone = null;
    infoTransition = false;
    var tb = q('.playing .title-block');
    if (tb) { tb.style.opacity = ''; tb.style.transform = ''; }
  }

  function resetCoverMotion() {
    coverGen++;
    cancelAnims(coverAnims);
    qa('.mv-cover-old, .mv-cover-new').forEach(function (n) { if (n.parentNode) n.parentNode.removeChild(n); });
    var disc = q('.playing .cover-disc');
    if (disc) { try { disc.style.transform = ''; } catch (e) {} }
  }

  function cancelStandbyMotion() { cancelAnims(standbyAnims); }

  // Clone the current title block at its exact viewport box; the clone exits
  // while the original (updated underneath) is held at opacity 0.
  function captureOldTitleBlock() {
    var tb = q('.playing .title-block');
    if (!tb) return null;
    var r = tb.getBoundingClientRect();
    var ar = app.getBoundingClientRect();
    var z = parseFloat(app.style.zoom) || 1;
    // The clone lives INSIDE #app (which is CSS-zoomed on large screens), so
    // its fonts/vw lengths match the playing layer exactly. Convert the
    // viewport rect back to #app-local layout px (÷ zoom) and subtract the
    // app origin; a body-level clone used to render at 1× → half-size text.
    var left = (r.left - ar.left) / z;
    var top = (r.top - ar.top) / z;
    var width = r.width / z;
    var height = r.height / z;
    var clone = tb.cloneNode(true);
    var withIds = clone.querySelectorAll('[id]');
    for (var i = 0; i < withIds.length; i++) withIds[i].removeAttribute('id');
    clone.classList.add('mv-old-track');
    clone.style.position = 'absolute';
    clone.style.left = left.toFixed(2) + 'px';
    clone.style.top = top.toFixed(2) + 'px';
    clone.style.width = width.toFixed(2) + 'px';
    clone.style.height = height.toFixed(2) + 'px';
    clone.style.margin = '0';
    clone.style.zIndex = '200';
    clone.style.pointerEvents = 'none';
    clone.style.opacity = '1';
    clone.style.transform = 'none';
    clone.style.overflow = 'hidden';
    app.appendChild(clone);
    oldTrackClone = clone;
    return clone;
  }

  /* ───────────────────────── STANDBY -> PLAYING ───────────────────────── */
  function playEnter() {
    var gen = ++stateGen;
    cancelAnims(stateAnims);
    cancelStandbyMotion();
    resetTrackMotion();
    resetCoverMotion();
    clearSweeps();
    clearFlickers();
    if (reduce) return;

    var cover = q('.playing .cover-col');
    var nowRow = q('.playing .now-row');
    var tb = q('.playing .title-block');
    var meta = q('.playing .meta-strip');
    var spec = q('.playing .spectrum-panel');

    function add(el, frames, duration, delay, easing) {
      if (!el) return;
      var a = elAnim(el, frames, { duration: duration, delay: delay, easing: easing, fill: 'both' });
      if (!a) return;
      stateAnims.push(a);
      a.finished.then(function () {
        if (gen === stateGen) { try { a.cancel(); } catch (e) {} }
      }).catch(function () {});
    }

    add(cover, [
      { opacity: 0, transform: 'translate3d(-28px,0,0) scale(0.985)' },
      { opacity: 1, transform: 'translate3d(0,0,0) scale(1)' }
    ], T.enterCover, 0, EASE);

    [nowRow, tb, meta].forEach(function (el) {
      add(el, [
        { opacity: 0, transform: 'translate3d(0,18px,0)' },
        { opacity: 1, transform: 'translate3d(0,0,0)' }
      ], T.enterInfo, T.enterInfoDelay, EASE);
    });

    add(spec, [
      { opacity: 0, transform: 'translate3d(0,24px,0) scale(0.994)' },
      { opacity: 1, transform: 'translate3d(0,0,0) scale(1)' }
    ], T.enterSpec, T.enterSpecDelay, EASE);

    // 190 ms delay + 720 ms = 910 ms; sweep begins with the spectrum landing.
    runLockSweep(T.enterSweepDelay, T.enterSweepDur);
    playInfoFlicker(T.enterFlickerAt, false);
  }

  /* ───────────────────────── PLAYING -> STANDBY ───────────────────────── */
  function animateStandbyIn(gen) {
    if (reduce) return;
    cancelAnims(standbyAnims);
    var items = [
      ['.win-standby .ws-copy', [{ opacity: 0, transform: 'translate3d(0,18px,0)' }, { opacity: 1, transform: 'translate3d(0,0,0)' }], 640, 260],
      ['.win-standby .ws-index', [{ opacity: 0, transform: 'translate3d(20px,0,0)' }, { opacity: 1, transform: 'translate3d(0,0,0)' }], 600, 320],
      ['.win-standby .ws-hud', [{ opacity: 0, transform: 'translate3d(0,10px,0)' }, { opacity: 1, transform: 'translate3d(0,0,0)' }], 580, 320],
      ['.win-standby .ws-corner-l, .win-standby .ws-corner-r', [{ opacity: 0 }, { opacity: 1 }], 500, 400],
      ['.win-standby .ws-edge', [{ opacity: 0 }, { opacity: 1 }], 500, 440]
    ];
    for (var i = 0; i < items.length; i++) {
      (function (item) {
        qa(item[0]).forEach(function (el) {
          var a = elAnim(el, item[1], { duration: item[2], delay: item[3], easing: EASE, fill: 'both' });
          if (!a) return;
          standbyAnims.push(a);
          a.finished.then(function () {
            if (gen === stateGen) { try { a.cancel(); } catch (e) {} }
          }).catch(function () {});
        });
      })(items[i]);
    }
    // power-on flicker on the STANDBY word as it lands (~0.94s total)
    playFlicker(q('.win-standby .ws-word'), T.standbyFlickerAt, T.standbyFlickerDur, 'badge');
  }

  function playExit() {
    var gen = ++stateGen;
    cancelAnims(stateAnims);
    cancelStandbyMotion();
    resetTrackMotion();
    resetCoverMotion();
    clearSweeps();
    clearFlickers();
    if (reduce) return;
    // freeze the last playing sizes for the whole exit (see lockExitTypeSizes)
    lockExitTypeSizes();

    var cover = q('.playing .cover-col');
    var nowRow = q('.playing .now-row');
    var tb = q('.playing .title-block');
    var meta = q('.playing .meta-strip');
    var spec = q('.playing .spectrum-panel');

    function add(el, frames, duration, delay) {
      if (!el) return;
      var a = elAnim(el, frames, { duration: duration, delay: delay, easing: EASE_IN, fill: 'both' });
      if (!a) return;
      stateAnims.push(a);
      // Keep exit animations filled (opacity 0) until the parent is hidden at
      // 0.42s; cancelling earlier would let modules pop back during fade-out.
      a.finished.catch(function () {});
    }

    add(cover, [
      { opacity: 1, transform: 'translate3d(0,0,0) scale(1)' },
      { opacity: 0, transform: 'translate3d(-24px,0,0) scale(0.992)' }
    ], T.exitCover, T.exitCoverDelay);
    [nowRow, tb, meta].forEach(function (el) {
      add(el, [
        { opacity: 1, transform: 'translate3d(0,0,0)' },
        { opacity: 0, transform: 'translate3d(20px,0,0)' }
      ], T.exitInfo, 0);
    });
    add(spec, [
      { opacity: 1, transform: 'translate3d(0,0,0)' },
      { opacity: 0, transform: 'translate3d(0,16px,0)' }
    ], T.exitSpec, T.exitSpecDelay);

    animateStandbyIn(gen);
    setTimeout(function () {
      if (gen === stateGen && app && app.dataset.state === 'standby') {
        cancelAnims(stateAnims);
        clearExitTypeLocks();
      }
    }, 580);
  }

  /* ───────────────────────── cover & title transitions ───────────────────────── */
  function animateCover(oldSrc, changed) {
    if (reduce) return;
    var gen = ++coverGen;
    cancelAnims(coverAnims);
    qa('.mv-cover-old, .mv-cover-new').forEach(function (n) { if (n.parentNode) n.parentNode.removeChild(n); });
    var disc = q('.playing .cover-disc');
    if (!disc) return;
    var spin = q('.playing .cover-spin');
    if (!spin) return;
    var img = document.getElementById('coverImg');
    if (!img) return;

    var nudge = elAnim(disc, [{ transform: 'scale(0.984)' }, { transform: 'scale(1)' }], {
      duration: T.coverNudge, easing: EASE, fill: 'both'
    });
    if (nudge) {
      coverAnims.push(nudge);
      nudge.finished.then(function () {
        if (gen === coverGen) { try { nudge.cancel(); } catch (e) {} }
      }).catch(function () {});
    }

    if (!changed || !oldSrc) return;

    // Outgoing cover as a layer INSIDE .cover-spin: it inherits the same
    // continuous 72 s spin transform as #coverImg, so the record never stops
    // or jumps rotation during the crossfade. While we wait for a real
    // (probe-loaded) new cover, this layer simply holds the old image.
    var oldOv = document.createElement('img');
    oldOv.className = 'mv-cover-old';
    oldOv.alt = '';
    oldOv.draggable = false;
    oldOv.src = oldSrc;
    oldOv.style.opacity = '1';
    spin.appendChild(oldOv);

    var finished = false;
    function cleanupLayers() {
      if (oldOv.parentNode) oldOv.parentNode.removeChild(oldOv);
      qa('.mv-cover-new').forEach(function (n) { if (n.parentNode) n.parentNode.removeChild(n); });
    }
    function startFade(newSrc) {
      if (finished || gen !== coverGen) return;
      finished = true;
      var newOv = document.createElement('img');
      newOv.className = 'mv-cover-new';
      newOv.alt = '';
      newOv.draggable = false;
      newOv.src = newSrc;
      newOv.style.opacity = '0';
      spin.appendChild(newOv);
      var out = elAnim(oldOv, [{ opacity: 1 }, { opacity: 0 }], {
        duration: T.coverOut, easing: EASE_IN, fill: 'both'
      });
      var inn = elAnim(newOv, [{ opacity: 0 }, { opacity: 1 }], {
        duration: T.coverIn, delay: T.coverInDelay, easing: EASE, fill: 'both'
      });
      if (!out || !inn) {
        oldOv.remove(); newOv.remove();
        return;
      }
      coverAnims.push(out, inn);
      inn.finished.then(function () {
        if (gen !== coverGen) return;
        cleanupLayers();
        cancelAnims(coverAnims);
      }).catch(function () {
        if (gen === coverGen) cleanupLayers();
      });
    }

    // Procedural SVG placeholders and cached covers are already in #coverImg.
    // A real local cover is swapped in asynchronously by applyCover's probe —
    // in that case wait (old layer on top) until #coverImg.src actually
    // changes, then run the same double-layer crossfade.
    var cur = img.src || '';
    var loaded = !!(img.complete && (img.naturalWidth === undefined || img.naturalWidth > 0));
    if (loaded && cur && cur !== oldSrc) {
      startFade(cur);
      return;
    }
    var startedAt = (window.performance && performance.now) ? performance.now() : Date.now();
    (function waitNewSrc() {
      if (finished || gen !== coverGen) return;
      var s = img.src || '';
      var ok = !!(img.complete && (img.naturalWidth === undefined || img.naturalWidth > 0));
      if (ok && s && s !== oldSrc) { startFade(s); return; }
      var now = (window.performance && performance.now) ? performance.now() : Date.now();
      if (now - startedAt > 1600) {
        // no new artwork arrived: reveal whatever #coverImg currently shows,
        // never leave a stuck overlay / ghost layer behind.
        cleanupLayers();
        return;
      }
      requestAnimationFrame(waitNewSrc);
    })();
  }

  function startTrackTransition(oldClone, oldSrc, rapidCut, coverChanged) {
    var gen = ++trackGen;
    cancelAnims(trackAnims);
    clearFlickers();
    var tb = q('.playing .title-block');
    infoTransition = !reduce;

    if (reduce) {
      if (oldClone && oldClone.parentNode) oldClone.remove();
      oldTrackClone = null;
      if (tb) { tb.style.opacity = ''; tb.style.transform = ''; }
      infoTransition = false;
      animateCover(oldSrc, coverChanged);
      return;
    }

    if (oldClone && oldClone.parentNode) {
      // normal track change: old info slides out 280 ms, is removed, THEN the
      // new info enters after 280 ms over 600 ms (total 880 ms, no ghosting).
      oldTrackClone = oldClone;
      var a = elAnim(oldClone, [
        { opacity: 1, transform: 'translate3d(0,0,0)' },
        { opacity: 0, transform: 'translate3d(30px,-8px,0)' }
      ], { duration: T.trackOut, easing: EASE_IN, fill: 'both' });
      if (a) {
        trackAnims.push(a);
        a.finished.then(function () {
          if (oldClone.parentNode) oldClone.remove();
          if (oldTrackClone === oldClone) oldTrackClone = null;
        }).catch(function () { if (oldClone.parentNode) oldClone.remove(); });
      } else {
        oldClone.remove();
        oldTrackClone = null;
      }
      if (tb) {
        tb.style.opacity = '0';
        var b = elAnim(tb, [
          { opacity: 0, transform: 'translate3d(0,16px,0)' },
          { opacity: 1, transform: 'translate3d(0,0,0)' }
        ], { duration: T.trackIn, delay: T.trackInDelay, easing: EASE, fill: 'both' });
        if (b) {
          trackAnims.push(b);
          b.finished.then(function () {
            if (gen === trackGen) {
              tb.style.opacity = '';
              tb.style.transform = '';
              infoTransition = false;
              cancelAnims(trackAnims);
            }
          }).catch(function () {});
        } else { tb.style.opacity = ''; infoTransition = false; }
      }
    } else {
      // rapid cut: previous transition already cancelled; clean overwrite-in
      if (tb) {
        tb.style.opacity = '0';
        var b2 = elAnim(tb, [
          { opacity: 0, transform: 'translate3d(0,16px,0)' },
          { opacity: 1, transform: 'translate3d(0,0,0)' }
        ], { duration: T.trackRapidIn, delay: 0, easing: EASE, fill: 'both' });
        if (b2) {
          trackAnims.push(b2);
          b2.finished.then(function () {
            if (gen === trackGen) {
              tb.style.opacity = '';
              tb.style.transform = '';
              infoTransition = false;
              cancelAnims(trackAnims);
            }
          }).catch(function () {});
        } else { tb.style.opacity = ''; infoTransition = false; }
      }
    }

    animateCover(oldSrc, coverChanged);
    runLockSweep(rapidCut ? 0 : T.trackSweepDelay, T.trackSweepDur);
    playInfoFlicker(rapidCut ? T.rapidFlickerAt : T.trackFlickerAt, rapidCut);
  }

  /* ───────────────────────── energy -> CSS (throttled) ───────────────────────── */
  function updateEnergy(s, playing) {
    if (!app) return;
    if (reduce) {
      energy = 0;
      if (lastEnergyWritten !== 0) { app.style.setProperty('--mv-energy', '0'); lastEnergyWritten = 0; }
      return;
    }
    var now = (window.performance && performance.now) ? performance.now() : Date.now();
    if (!playing) {
      energy += (0 - energy) * 0.2;
      if (energy < 0.004) energy = 0;
      if (energy !== lastEnergyWritten) {
        app.style.setProperty('--mv-energy', energy.toFixed(3));
        lastEnergyWritten = energy;
      }
      lastEnergyAt = now;
      return;
    }
    if (now - lastEnergyAt < 85) return;
    lastEnergyAt = now;
    var peak = clamp(num(s.peak), 0, 1);
    var beat = clamp(num(s.beat), 0, 1);
    var target = clamp(peak * 0.72 + beat * 0.28, 0, 1);
    energy += (target - energy) * 0.32;
    if (Math.abs(energy - lastEnergyWritten) > 0.006) {
      lastEnergyWritten = energy;
      app.style.setProperty('--mv-energy', energy.toFixed(3));
    }
  }

  /* ───────────────────────── update wrapper ───────────────────────── */
  function motionUpdate(snapshot) {
    var t0 = (window.performance && performance.now) ? performance.now() : 0;
    var s = (snapshot && typeof snapshot === 'object' && !Array.isArray(snapshot)) ? snapshot : {};
    var hasState = Object.prototype.hasOwnProperty.call(s, 'hasTrack');
    var newPlaying = hasState ? !!s.hasTrack : lastPlaying;
    var title = s.title == null ? '' : String(s.title);
    var artist = s.artist == null ? '' : String(s.artist);
    var album = s.album == null ? '' : String(s.album);
    var info = hasState ? (newPlaying ? (title + '\u0001' + artist + '\u0001' + album) : '') : lastInfo;
    var cover = lastCover;
    if (hasState) {
      if (newPlaying) {
        if (s.coverDataUrl) {
          var cd = String(s.coverDataUrl);
          cover = 'd:' + cd.length + ':' + cd.slice(0, 64) + ':' + cd.slice(-64);
        } else if (s.coverPath) {
          cover = 'p:' + String(s.coverPath || '');
        } else {
          // No external artwork: viz.js generates a deterministic placeholder
          // from the track key, so the visible cover changes with the track
          // metadata. Give it a distinct signature so the crossfade runs for
          // procedural covers too (motion-v2 only nudged them).
          cover = 'g:' + info;
        }
      } else {
        cover = '';
      }
    }

    var ev = null;
    if (hasState) {
      if (lastPlaying === null) {
        if (newPlaying) ev = 'enter';
      } else if (!lastPlaying && newPlaying) {
        ev = 'enter';
      } else if (lastPlaying && !newPlaying) {
        ev = 'leave';
      } else if (lastPlaying && newPlaying && lastInfo !== '' && info !== lastInfo) {
        ev = 'track';
      }
    }
    var coverOnly = !ev && hasState && newPlaying && lastPlaying === true && lastInfo !== '' && cover !== lastCover && lastCover !== '';

    // release any previous exit size lock before fitTitle()/cover update runs
    if (ev === 'enter' || ev === 'track') clearExitTypeLocks();

    var oldClone = null;
    var oldSrc = null;
    var rapidCut = false;
    if (ev === 'track') {
      if (stateAnims.length) { stateGen++; cancelAnims(stateAnims); }
      if (infoTransition) {
        rapidCut = true;
        resetTrackMotion();
      } else if (!reduce) {
        oldClone = captureOldTitleBlock();
      }
    }
    if (!reduce && (ev === 'track' || coverOnly)) oldSrc = currentCoverSrc();

    var ret = originalUpdate.apply(this, arguments);

    if (hasState) {
      if (ev === 'enter') {
        lastPlaying = true;
        lastInfo = info;
        lastCover = cover;
        playEnter();
      } else if (ev === 'leave') {
        lastPlaying = false;
        lastInfo = '';
        lastCover = '';
        playExit();
      } else if (ev === 'track') {
        lastPlaying = true;
        var coverChanged = cover !== lastCover;
        lastInfo = info;
        lastCover = cover;
        startTrackTransition(oldClone, oldSrc, rapidCut, coverChanged);
      } else {
        lastPlaying = newPlaying;
        lastInfo = info;
        lastCover = cover;
        if (coverOnly) animateCover(oldSrc, true);
      }
    }

    updateEnergy(s, hasState ? newPlaying : !!lastPlaying);
    var t1 = (window.performance && performance.now) ? performance.now() : 0;
    stats.updates++;
    stats.extraMs += Math.max(0, t1 - t0);
    return ret;
  }

  /* ───────────────────────── reduced motion changes ───────────────────────── */
  function cancelAllMotion() {
    stateGen++;
    trackGen++;
    cancelAnims(stateAnims);
    cancelAnims(standbyAnims);
    resetTrackMotion();
    resetCoverMotion();
    clearSweeps();
    clearFlickers();
  }
  function onReduceChange() {
    reduce = !!(mq && mq.matches);
    if (reduce) {
      cancelAllMotion();
      energy = 0;
      if (app) { app.style.setProperty('--mv-energy', '0'); lastEnergyWritten = 0; }
    }
  }
  if (mq) {
    if (mq.addEventListener) mq.addEventListener('change', onReduceChange);
    else if (mq.addListener) mq.addListener(onReduceChange);
  }

  // install after viz.js has exposed VJViz; background DOM is already parsed.
  injectBackgrounds();
  VJViz.update = motionUpdate;
  if (window.vjVizUpdate) window.vjVizUpdate = motionUpdate;

  window.__VJVisionMotion = {
    version: 'motion-v3',
    timings: T,
    isReduced: function () { return reduce; },
  stats: function () {
    return { updates: stats.updates, avgExtraMs: stats.updates ? stats.extraMs / stats.updates : 0 };
  },
  cancelAll: cancelAllMotion,
  // Re-run the playing-page entrance after the hero word has finished rolling
  // to ON AIR (the initial enter ran hidden under .hero-entering).
  replayEnter: playEnter
};
})();
