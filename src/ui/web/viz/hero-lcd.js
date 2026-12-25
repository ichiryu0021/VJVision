/* ==========================================================================
   hero-lcd.js — 57-segment random-wheel hero word
   --------------------------------------------------------------------------
   Ported from 二游档案 / themes/runtime/theme-loader.js (animateNumberWheel):
   each character starts at a random wheel position, rolls fast with an
   ease-out curve and settles left-to-right on the target glyph. The glyphs
   are the same Tongli 57-segment vectors already vendored in this visualizer.

   State flow
     standby : STANDBY  --roll-->  DJ name (custom, A-Z 0-9)
     playing : DJ name  --roll-->  ON AIR (red)  --FLIP shrink--> above disc
               3 s later --roll--> DJ name
     exit    : DJ name (small) --FLIP grow--> big standby word slot
   ========================================================================== */
(function () {
  'use strict';
  var SEG = window.LCD_SEGMENTS;
  var app = document.getElementById('app');
  var stage = document.getElementById('heroStage');
  var el = document.getElementById('heroLcd');
  if (!SEG || !app || !stage || !el || window.__VJHero) return;

  var SVGNS = 'http://www.w3.org/2000/svg';
  var WHEEL = '0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ';
  var DEFAULT_DJ = 'VJVISION';
  var MAX_DJ = 20;
  var SMALL_SLOTS = MAX_DJ;   // fixed 20-slot grid for the small top label (centre-anchored)
  var BIG_SLOTS = MAX_DJ;     // fixed 20-slot grid for the standby big word (left-anchored)
  var EASE = 'cubic-bezier(0.22, 1, 0.36, 1)';
  var EASE_IN = 'cubic-bezier(0.4, 0, 0.8, 0.6)';
  var T = {
    standbyLoop: 10000,   // STANDBY <-> DJ name switch interval (~10 s)
    // Left→right wave: every position starts on the PREVIOUS word's glyph,
    // begins spinning at index*startStagger, then locks at base+index*stagger
    // (both orders are left→right). Constant cadence; no decel / no settle.
    big:   { base: 520, stagger: 105, startStagger: 38, stepMs: 58 },
    enter: { base: 480, stagger: 90,  startStagger: 34, stepMs: 52 },
    small: { base: 360, stagger: 62,  startStagger: 24, stepMs: 44 },
    standby: { base: 420, stagger: 84, startStagger: 30, stepMs: 50 },
    flyIn: 680,
    flyOut: 760,
    onAirHold: 3000
  };

  var mq = window.matchMedia ? window.matchMedia('(prefers-reduced-motion: reduce)') : null;
  var reduce = !!(mq && mq.matches);
  var st = {
    playing: null,     // null before first snapshot
    word: 'STANDBY',
    dj: DEFAULT_DJ,
    title: '',
    rolling: false,
    redDj: false     // once ON AIR happens, the DJ name keeps the red accent
  };
  var layout = { anchor: 'big', m: null, geom: null, big: null };
  var curN = 0;
  var cellEls = [];
  var cellChars = [];
  var rollRaf = 0;
  var rollGen = 0;
  var flipAnim = null;
  var seq = 0;
  var timers = [];
  var resizeTimer = 0;
  var chromeEl = null, chromeObs = null, chromeOld = '', chromeLatest = '';

  /* ───────────────────────── small helpers ───────────────────────── */
  function clamp01(v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }
  function normaliseDj(v) {
    var s = String(v == null ? '' : v).toUpperCase().replace(/[^A-Z0-9 ]/g, '').replace(/\s+/g, ' ').trim().slice(0, MAX_DJ).trim();
    return s || DEFAULT_DJ;
  }
  function advance(n) { return 0.296 + Math.max(0, n - 1) * 0.3415; }
  // Centre a word inside the fixed 10-slot grid: ON AIR (6) -> slots 2..7,
  // DJ EXAMPLE (10) -> slots 0..9, a 7-char name -> slots 1..7. Every slot has
  // one permanent coordinate, like a real multi-segment display.
  function padSmall(text) {
    var s = String(text == null ? '' : text);
    var off = Math.floor((SMALL_SLOTS - s.length) / 2);
    if (off < 0) off = 0;
    var out = '';
    for (var i = 0; i < off; i++) out += ' ';
    out += s;
    while (out.length < SMALL_SLOTS) out += ' ';
    return out;
  }
  function appLocal(r) {
    var a = app.getBoundingClientRect();
    var z = parseFloat(app.style.zoom) || 1;
    return {
      left: (r.left - a.left) / z,
      top: (r.top - a.top) / z,
      width: r.width / z,
      height: r.height / z,
      right: (r.right - a.left) / z,
      bottom: (r.bottom - a.top) / z,
      cx: (r.left + r.width / 2 - a.left) / z,
      cy: (r.top + r.height / 2 - a.top) / z
    };
  }

  /* ───────────────────────── LCD cells ───────────────────────── */
  function ensureDefs() {
    if (document.getElementById('lcd-seg-defs')) return;
    var defs = Object.keys(SEG.paths || {}).map(function (id) {
      return '<path id="lcdseg-' + id + '" d="' + SEG.paths[id] + '"/>';
    }).join('');
    var holder = document.createElement('div');
    holder.innerHTML = '<svg id="lcd-seg-defs" class="lcd-seg-defs" aria-hidden="true" focusable="false"><defs>' + defs + '</defs></svg>';
    document.body.appendChild(holder.firstElementChild);
  }
  function cellMarkup() {
    return '<svg class="lcd-cell" viewBox="' + SEG.viewBox + '" aria-hidden="true" focusable="false">' +
      SEG.ids.map(function (id) { return '<use href="#lcdseg-' + id + '"/>'; }).join('') + '</svg>';
  }
  function buildCells(n) {
    var wrap = document.createElement('div');
    wrap.className = 'lcd-cells';
    wrap.innerHTML = new Array(n + 1).join(cellMarkup());
    el.innerHTML = '';
    el.appendChild(wrap);
    cellEls = Array.prototype.slice.call(wrap.children);
    cellChars = new Array(n);
  }
  function setChar(i, ch) {
    if (i < 0 || i >= cellEls.length) return;
    if (cellChars[i] === ch) return;
    cellChars[i] = ch;
    var on = SEG.glyphs[ch] || [];
    var uses = cellEls[i].children;
    for (var j = 0; j < SEG.ids.length && j < uses.length; j++) {
      uses[j].classList.toggle('on', on.indexOf(SEG.ids[j]) >= 0);
    }
  }
  function renderChars(text) {
    st.rendered = text;
    for (var i = 0; i < curN; i++) setChar(i, text.charAt(i) || ' ');
  }
  function setOnAir(on) { el.classList.toggle('is-onair', !!on); }
  function startRedFade() {
    if (!el.classList.contains('is-onair')) return;
    el.classList.add('is-color-fade');
    setOnAir(false);   // lit segments transition red -> paper white over 760ms
    later(920, function () { el.classList.remove('is-color-fade'); });
  }
  // Freeze the windowed chrome text ("STANDBY") while the big ON AIR wheel is
  // rolling; the interface should only change after every glyph has locked.
  function beginChromeFreeze() {
    chromeEl = document.getElementById('winChromeState');
    if (!chromeEl || chromeObs || !window.MutationObserver) return;
    chromeOld = chromeEl.textContent || '';
    chromeLatest = chromeOld;
    chromeObs = new MutationObserver(function () {
      if (!app.classList.contains('hero-entering')) return;
      chromeLatest = chromeEl.textContent;
      if (chromeEl.textContent !== chromeOld) chromeEl.textContent = chromeOld;
    });
    chromeObs.observe(chromeEl, { childList: true, characterData: true, subtree: true });
  }
  function endChromeFreeze() {
    if (chromeObs) { chromeObs.disconnect(); chromeObs = null; }
    if (chromeEl && !app.classList.contains('hero-entering') &&
        chromeEl.textContent === chromeOld && chromeLatest && chromeLatest !== chromeOld) {
      chromeEl.textContent = chromeLatest;
    }
  }
  function removeEnterHold(replay) {
    if (!app.classList.contains('hero-entering')) return;
    app.classList.remove('hero-entering');
    endChromeFreeze();
    if (replay) {
      var m = window.__VJVisionMotion;
      if (m && typeof m.replayEnter === 'function') {
        try { m.replayEnter(); } catch (e) {}
      }
    }
  }

  /* ───────────────────────── geometry ───────────────────────── */
  // Stable big-word geometry: measured with the win-standby layer's is-track
  // transform temporarily neutralised, then cached (refreshed at init / resize /
  // before enter). Without this, measuring while body.is-track applies
  // scale(.992) made the small label 0.8% smaller after ON AIR -> DJ name.
  function measureBigGeom() {
    var w = document.querySelector('.win-standby .ws-word');
    if (!w) return null;
    var sb = w.closest ? w.closest('.win-standby') : null;
    var prevT = '', prevTr = '';
    if (sb) {
      prevT = sb.style.transform; prevTr = sb.style.transition;
      sb.style.transition = 'none'; sb.style.transform = 'none';
    }
    var r = w.getBoundingClientRect();
    if (sb) { sb.style.transform = prevT; sb.style.transition = prevTr; }
    if (r.width < 2 || r.height < 2) return null;
    return appLocal(r);
  }
  function refreshBigGeom() {
    var g = measureBigGeom();
    if (g) layout.big = g;
  }
  function bigRect() {
    if (!layout.big) { var b = measureBigGeom(); if (b) layout.big = b; }
    return layout.big || null;
  }
  function targetInfo(em, h) {
    var g = layout.geom || measureGeom();
    if (!g) return null;
    // Fixed design-size for the small label in BOTH windowed and fullscreen
    // (local CSS px, before #app zoom): windowed disc ~326 -> 130, fullscreen
    // disc 380 -> capped at 130. Only very small windows shrink below this.
    // This keeps the multi-segment text from scaling when toggling fullscreen.
    var tw = Math.max(60, Math.min(130, g.discW * 0.40));
    // ONE fixed small glyph size for every word (ON AIR, DJ name, STANDBY):
    // defined by the 6-cell ON AIR width. Names longer than 6 cells grow to the
    // right from the fixed left edge instead of shrinking — so switching
    // ON AIR -> DJ name never changes the font size.
    var s = tw / (advance(6) * em);
    var sh = h * s;
    // Keep the small word above the "000°" axis label at the top of the disc
    // (the label sits 14 CSS above the orbit top). Its bottom edge must clear
    // the label by 8 CSS; small screens without the label use the orbit top.
    var bottomLimit = g.labelTop != null ? g.labelTop - 8 : g.orbitTop - 10;
    var cy = bottomLimit - sh / 2;
    if (cy - sh / 2 < g.floor + 6) cy = g.floor + 6 + sh / 2;  // windowed: clear the chrome
    if (cy + sh / 2 > g.discTop) cy = g.discTop - 5 - sh / 2;      // never cover the artwork
    // Centre-anchored: ON AIR (6 cells) is centred at the disc centre; any
    // longer DJ name keeps that SAME centre and expands symmetrically left and
    // right (same glyph size). `left` is the ON AIR left edge (for reference).
    return { cx: g.discCx, left: g.discCx - tw / 2, cy: cy, scale: s, targetW: tw, targetH: sh };
  }
  // Measure the cover geometry ONCE in a stable layout (no cover-col entrance
  // transform). Measuring during playEnter's translate/scale made the ON AIR
  // target differ from the 3 s-later DJ-name target by ~one cell.
  function measureGeom() {
    var disc = document.querySelector('.playing .cover-disc');
    var orbit = document.querySelector('.playing .orbit-outer');
    if (!disc || !orbit) return null;
    var d = appLocal(disc.getBoundingClientRect());
    if (d.width < 2) return null;
    // .orbit-outer is continuously rotating: its getBoundingClientRect()
    // grows/shrinks with the rotation angle. Use its untransformed CSS layout
    // height instead; the orbit is centred on the disc.
    var orbitH = parseFloat(window.getComputedStyle(orbit).height) || (d.height + 62);
    var full = document.body.classList.contains('is-fullscreen');
    var floor = 0;
    if (!full) {
      var chr = document.querySelector('.win-chrome');
      if (chr) floor = Math.max(0, appLocal(chr.getBoundingClientRect()).bottom);
    }
    var labelTop = null;
    var axn = document.querySelector('.playing .cover-stage .ax-n');
    if (axn) {
      var ar = appLocal(axn.getBoundingClientRect());
      if (ar.width > 0 && ar.height > 0) labelTop = ar.top;
    }
    return { discCx: d.cx, discTop: d.top, discW: d.width, orbitTop: d.cy - orbitH / 2, floor: floor, fullscreen: full, labelTop: labelTop };
  }
  function refreshGeom() {
    var g = measureGeom();
    if (g) layout.geom = g;
  }
  function computeMetrics(n) {
    var big = bigRect();
    if (!big) return null;
    // Fixed design em for ALL big words in windowed AND fullscreen: 166.5 local
    // px fits 20 reserved slots in the 1270-wide window; fullscreen uses the
    // same local em (its zoom scales everything 2x), so toggling fullscreen
    // never changes the text size. Only narrower windows reduce em further.
    var BIG_EM = 166.5;
    var appW = appLocal(app.getBoundingClientRect()).width;
    var avail = Math.max(big.width, appW - big.left - 40);
    var em = Math.min(BIG_EM, avail / advance(BIG_SLOTS));
    var h = 0.4615 * em;
    var w = advance(n) * em;
    var top = big.top + (big.height - h) / 2;
    var target = targetInfo(em, h) || { cx: big.left + w / 2, left: big.left, cy: big.top, scale: 1, targetW: w, targetH: h };
    var cy = top + h / 2;
    // transform-origin is 50% 50%; scaling keeps the element centre fixed.
    // Translate the centre to the anchor cx (disc centre) for every word length.
    var tx = target.cx - (big.left + w / 2);
    var ty = target.cy - cy;
    return {
      left: big.left, top: top, w: w, h: h, em: em,
      target: target,
      bigTransform: 'translate3d(0,0,0) scale(1)',
      smallTransform: 'translate3d(' + tx.toFixed(2) + 'px,' + ty.toFixed(2) + 'px,0) scale(' + target.scale.toFixed(4) + ')'
    };
  }
  function applyLayout(n, anchor) {
    var m = computeMetrics(n);
    if (!m) return false;
    if (curN !== n) { buildCells(n); curN = n; }
    el.style.left = m.left + 'px';
    el.style.top = m.top + 'px';
    el.style.width = m.w + 'px';
    el.style.height = m.h + 'px';
    el.style.setProperty('--lcd-size', m.em + 'px');
    el.style.transform = anchor === 'small' ? m.smallTransform : m.bigTransform;
    layout.anchor = anchor;
    layout.m = m;
    return true;
  }

  /* ───────────────────────── random character wheel ───────────────────────── */
  function makePlan(target, opt, prev, rollN, anchor) {
    var chars = Array.from(target);
    var prevChars = Array.from(prev == null ? '' : String(prev));
    var targetLen = chars.length;
    var n = rollN || targetLen;
    // For the small label (centred on the disc) longer/shorter words are
    // aligned on the SAME centre: pad the shorter one by whole cells on both
    // sides, so the anchor never moves and length grows left+right.
    var targetOff = anchor === 'small' ? Math.floor((n - targetLen) / 2) : 0;
    var prevOff = anchor === 'small' ? Math.floor((n - prevChars.length) / 2) : 0;
    // Only cells touched by the previous or target word roll; the outer blank
    // slots are static and do NOT extend the duration.
    var activeMax = anchor === 'small'
      ? Math.max(prevOff + prevChars.length, targetOff + targetLen)
      : Math.max(prevChars.length, targetLen);
    activeMax = Math.min(n, Math.max(1, activeMax));
    var plans = [];
    for (var index = 0; index < n; index++) {
      if (index >= activeMax) {
        plans.push({ ch: ' ', fromCh: ' ', fromIdx: -1, same: true, startAt: 0, stepMs: opt.stepMs, lockAt: 0 });
        continue;
      }
      // Begin from the previous word's glyph at this position (blank when the
      // previous word was shorter / had no cell here).
      var ch = (index >= targetOff && index < targetOff + targetLen) ? chars[index - targetOff] : ' ';
      var fromCh = (index >= prevOff && index < prevOff + prevChars.length) ? prevChars[index - prevOff] : ' ';
      var same = fromCh === ch;
      plans.push({
        ch: ch, fromCh: fromCh, fromIdx: WHEEL.indexOf(fromCh),
        same: same,
        startAt: index * (opt.startStagger || 0),
        stepMs: opt.stepMs,
        lockAt: opt.base + index * opt.stagger
      });
    }
    var lastLock = 0;
    plans.forEach(function (p) { if (p.lockAt && p.lockAt > lastLock) lastLock = p.lockAt; });
    return { plans: plans, lastLock: lastLock };
  }
  function frameAt(elapsed, plan) {
    var out = '';
    for (var i = 0; i < plan.plans.length; i++) {
      var p = plan.plans[i];
      if (p.same || elapsed >= p.lockAt) { out += p.ch; continue; }
      if (elapsed < p.startAt) { out += p.fromCh; continue; }
      // Constant cadence, constant direction — no deceleration, no settle.
      // step 0 is the previous glyph itself; then the wheel advances.
      var step = Math.floor((elapsed - p.startAt) / p.stepMs);
      var idx = p.fromIdx + step;
      out += idx < 0 ? ' ' : WHEEL[idx % WHEEL.length];
    }
    return out;
  }
  function cancelRoll() {
    rollGen++;
    if (rollRaf) { try { cancelAnimationFrame(rollRaf); } catch (e) {} rollRaf = 0; }
    st.rolling = false;
  }
  function rollTo(target, opt, onDone) {
    cancelRoll();
    var gen = rollGen;
    var anchor = layout.anchor === 'small' ? 'small' : 'big';
    var prevWord = st.word || '';
    st.word = target;
    var targetLen = target.length;
    // Both anchors use reserved fixed 20-slot grids: small = centre-anchored
    // (words centre-aligned inside), big = left-anchored (words start at slot 0).
    // Slot coordinates and element width never change between words.
    var rollN = MAX_DJ;
    if (opt && Object.prototype.hasOwnProperty.call(opt, 'onAir')) setOnAir(!!opt.onAir);
    if (reduce || !targetLen) {
      if (!applyLayout(rollN, anchor)) { if (onDone) onDone(); return; }
      renderChars(anchor === 'small' ? padSmall(target) : target);
      st.rolling = false;
      if (onDone) onDone();
      return;
    }
    // Keep the FULL previous word visible at frame 0. Small: 10 fixed slots
    // (prev/target centre-aligned inside them). Big: max(prev,target) left slots.
    if (!applyLayout(rollN, anchor)) { if (onDone) onDone(); return; }
    var plan = makePlan(target, opt, prevWord, rollN, anchor);
    st.rolling = true;
    renderChars(frameAt(0, plan));
    var startedAt = 0;
    function step(now) {
      if (gen !== rollGen) return;
      if (!startedAt) startedAt = now;
      var elapsed = now - startedAt;
      if (elapsed >= plan.lastLock) {
        rollRaf = 0;
        st.rolling = false;
        // Both grids keep their 20 reserved slots forever; trailing cells are
        // simply blank. Nothing is resized or re-laid-out at the end.
        renderChars(frameAt(plan.lastLock + 1, plan));
        if (onDone) onDone();
        return;
      }
      renderChars(frameAt(elapsed, plan));
      rollRaf = requestAnimationFrame(step);
    }
    rollRaf = requestAnimationFrame(step);
  }

  /* ───────────────────────── FLIP between big slot & above-disc slot ───────────────────────── */
  function cancelFlip() {
    if (flipAnim) { try { flipAnim.cancel(); } catch (e) {} flipAnim = null; }
  }
  function animateFlip(fromAnchor, toAnchor, duration, easing, onDone) {
    var n = curN;
    if (!applyLayout(n, fromAnchor)) { if (onDone) onDone(); return; }
    var m = layout.m;
    var from = fromAnchor === 'small' ? m.smallTransform : m.bigTransform;
    var to = toAnchor === 'small' ? m.smallTransform : m.bigTransform;
    el.style.transform = from;
    if (reduce || typeof el.animate !== 'function') {
      el.style.transform = to;
      layout.anchor = toAnchor;
      if (onDone) onDone();
      return;
    }
    cancelFlip();
    var anim = el.animate([{ transform: from }, { transform: to }], {
      duration: duration, easing: easing, fill: 'both'
    });
    flipAnim = anim;
    anim.finished.then(function () {
      if (flipAnim !== anim) return;
      el.style.transform = to;
      layout.anchor = toAnchor;
      try { anim.cancel(); } catch (e) {}
      flipAnim = null;
      if (onDone) onDone();
    }).catch(function () {});
  }

  /* ───────────────────────── timers / sequence guards ───────────────────────── */
  function clearTimers() {
    timers.forEach(function (id) { clearTimeout(id); });
    timers = [];
  }
  function later(ms, fn) {
    var id = setTimeout(function () {
      var k = timers.indexOf(id);
      if (k >= 0) timers.splice(k, 1);
      fn();
    }, ms);
    timers.push(id);
    return id;
  }
  function cancelAll() {
    seq++;
    clearTimers();
    cancelFlip();
    cancelRoll();
    el.classList.remove('is-color-fade');
  }

  /* ───────────────────────── sequences ───────────────────────── */
  function standbyCycle(my) {
    if (my !== seq || st.playing !== false || layout.anchor !== 'big' || flipAnim || st.rolling) return;
    var next = st.word === 'STANDBY' ? st.dj : 'STANDBY';
    if (next === st.word) return;
    setOnAir(next === 'STANDBY' ? false : st.redDj);
    rollTo(next, T.standby, function () {
      if (my !== seq) return;
      st.word = next;
      later(T.standbyLoop, function () { if (my === seq) standbyCycle(my); });
    });
  }

  function introStandby() {
    cancelAll();
    removeEnterHold(false);
    var my = seq;
    st.playing = false;
    st.title = '';
    st.redDj = false;
    setOnAir(false);
    st.word = 'STANDBY';
    if (!applyLayout(BIG_SLOTS, 'big')) { later(80, function () { if (my === seq) introStandby(); }); return; }
    renderChars('STANDBY');
    if (reduce) {
      st.word = st.dj;
    if (applyLayout(BIG_SLOTS, 'big')) renderChars(st.dj);
      return;
    }
    later(T.standbyLoop, function () { if (my === seq) standbyCycle(my); });
  }

  function enterPlaying() {
    cancelAll();
    var my = seq;
    st.playing = true;
    st.anchor = 'big';
    st.redDj = true;
    setOnAir(true);
    layout.anchor = 'big';
    if (!applyLayout(BIG_SLOTS, 'big')) return;
    if (reduce) {
      renderChars('ON AIR');
      removeEnterHold(true);
      applyLayout(SMALL_SLOTS, 'small');
      renderChars(padSmall('ON AIR'));
      layout.anchor = 'small';
      st.word = 'ON AIR';
      later(T.onAirHold, function () {
        if (my !== seq) return;
        st.word = st.dj;
        if (applyLayout(SMALL_SLOTS, 'small')) renderChars(padSmall(st.dj));
      });
      return;
    }
    // Safety: never leave the playing UI hidden if the roll stalls.
    setTimeout(function () {
      if (my === seq && app.classList.contains('hero-entering')) removeEnterHold(true);
    }, 4800);
    rollTo('ON AIR', T.enter, function () {
      if (my !== seq) return;
      st.word = 'ON AIR';
      removeEnterHold(true);
      // compact 6-cell block for the FLIP (visually identical: ON AIR starts at
      // the big left edge, same em); the callback then settles into the fixed
      // 20-slot small grid with ON AIR in slots 7..12 (same pixels).
      applyLayout(6, 'big');
      renderChars('ON AIR');
      animateFlip('big', 'small', T.flyIn, EASE, function () {
        if (my !== seq) return;
        layout.anchor = 'small';
        // settle into the same fixed 10-slot grid every small word uses (ON
        // AIR keeps slots 2..7; same coordinates as the 6-cell centred block).
        applyLayout(SMALL_SLOTS, 'small');
        renderChars(padSmall('ON AIR'));
        later(T.onAirHold, function () {
          if (my !== seq) return;
          rollTo(st.dj, T.small, function () { if (my !== seq) return; st.word = st.dj; });
        });
      });
    });
  }

  function onTrackChanged() {
    if (st.playing !== true) return;
    if (layout.anchor !== 'small' || flipAnim || st.rolling) return;
    if (st.word !== st.dj) return;
    cancelAll();
    var my = seq;
    setOnAir(true);
    rollTo('ON AIR', T.small, function () {
      if (my !== seq) return;
      st.word = 'ON AIR';
      later(T.onAirHold, function () {
        if (my !== seq) return;
        rollTo(st.dj, T.small, function () { if (my !== seq) return; st.word = st.dj; });
      });
    });
  }

  function exitToStandby() {
    cancelAll();
    removeEnterHold(false);
    var my = seq;
    st.playing = false;
    st.title = '';
    st.redDj = false;
    function afterBackAtBig() {
      if (my !== seq) return;
      layout.anchor = 'big';
      st.word = st.dj;
      // Back to the fixed 20-slot big grid, left-anchored at big.left.
      if (applyLayout(BIG_SLOTS, 'big')) renderChars(st.dj);
      if (el.classList.contains('is-onair')) startRedFade(); else setOnAir(false);
      // Idle loop: hold DJ name for ~10 s, then the standbyCycle alternates
      // STANDBY <-> DJ name, every change rolling through the random wheel.
      if (!reduce) later(T.standbyLoop, function () { if (my === seq) standbyCycle(my); });
    }
    if (reduce) {
      st.word = st.dj;
      setOnAir(false);
      if (applyLayout(BIG_SLOTS, 'big')) renderChars(st.dj);
      layout.anchor = 'big';
      return;
    }
    if (layout.anchor !== 'small') {
      // Left while still big (ON AIR roll in progress / before flight): settle
      // the big DJ name, then run the standby text cycle.
      st.word = st.dj;
      if (applyLayout(BIG_SLOTS, 'big')) renderChars(st.dj);
      layout.anchor = 'big';
      afterBackAtBig();
      return;
    }
    function flipBack() {
      if (my !== seq) return;
      st.word = st.dj;
      // Compact word-sized block, centred on the same disc centre: visually
      // identical to the word's slots in the 20-slot small grid, then FLIP to
      // the big left-anchored slot; afterBackAtBig re-settles into 20 slots.
      if (!applyLayout(st.dj.length, 'small')) return;
      renderChars(st.dj);
      startRedFade();          // red -> white while growing back to the big slot
      animateFlip('small', 'big', T.flyOut, EASE_IN, afterBackAtBig);
    }
    if (st.word !== st.dj) {
      // Leaving while ON AIR: first roll back to the DJ name (in the small
      // slot), then grow that DJ name back to the standby position.
      rollTo(st.dj, T.small, function () { if (my === seq) flipBack(); });
    } else {
      flipBack();
    }
  }

  function applyDjName(raw) {
    var d = normaliseDj(raw);
    if (d === st.dj) return;
    var old = st.dj;
    st.dj = d;
    // Live update only when the DJ name is the settled word on screen.
    if (st.rolling || flipAnim || st.word !== old) return;
    if (st.playing === false && layout.anchor === 'big') {
      cancelAll();
      var my = seq;
      setOnAir(st.redDj);
      rollTo(st.dj, T.standby, function () {
        if (my !== seq) return;
        st.word = st.dj;
        later(T.standbyLoop, function () { if (my === seq) standbyCycle(my); });
      });
    } else if (st.playing === true && layout.anchor === 'small') {
      rollTo(st.dj, T.small, function () { st.word = st.dj; });
    }
  }

  function syncVisibility() {
    // Standby logo scheme is temporarily disabled; the hero word is always shown
    // (the old win-has-logo hide path is gone).
    el.style.visibility = 'visible';
  }

  function relayout() {
    cancelAll();
    removeEnterHold(false);
    refreshGeom();
    refreshBigGeom();
    var my = seq;
    setOnAir(st.redDj);
    var text = st.playing === true ? st.dj : st.dj;
    st.word = text;
    if (st.playing === true) {
      if (applyLayout(SMALL_SLOTS, 'small')) renderChars(padSmall(text));
      layout.anchor = 'small';
    } else {
      if (applyLayout(BIG_SLOTS, 'big')) renderChars(text);
      layout.anchor = 'big';
      if (!reduce) later(T.standbyLoop, function () { if (my === seq) standbyCycle(my); });
    }
  }

  function onResize() {
    clearTimeout(resizeTimer);
    resizeTimer = setTimeout(relayout, 120);
  }

  /* ───────────────────────── snapshot hook ───────────────────────── */
  function hookUpdate() {
    var prev = window.VJViz && window.VJViz.update;
    if (typeof prev !== 'function') return;
    window.VJViz.update = function (snapshot) {
      var s = (snapshot && typeof snapshot === 'object') ? snapshot : {};
      if (Object.prototype.hasOwnProperty.call(s, 'djName')) applyDjName(s.djName);
      var has = Object.prototype.hasOwnProperty.call(s, 'hasTrack');
      var playing = has ? !!s.hasTrack : st.playing;
      var title = s.title == null ? '' : String(s.title);
      // Hold the standby picture while the big ON AIR wheel rolls; the music
      // UI is revealed by motion.replayEnter() when that roll lands.
      if (has && playing && (st.playing === null || st.playing === false)) {
        app.classList.add('hero-entering');
        refreshGeom();   // measure before playEnter's cover translate/scale begins
        refreshBigGeom();
        beginChromeFreeze();
      }
      if (has && !playing && st.playing === true) {
        app.classList.remove('hero-entering');
        endChromeFreeze();
      }
      var ret = prev.apply(this, arguments);
      if (has) {
        if (st.playing === null) {
          if (playing) { st.playing = true; st.title = title; enterPlaying(); }
          else introStandby();
        } else if (st.playing === false && playing) {
          st.playing = true;
          st.title = title;
          enterPlaying();
        } else if (st.playing === true && !playing) {
          exitToStandby();
        } else if (st.playing === true && playing) {
          if (title && title !== st.title) {
            st.title = title;
            onTrackChanged();
          }
        }
        if (playing) st.title = title;
      }
      syncVisibility();
      return ret;
    };
  }

  function init() {
    ensureDefs();
    document.body.classList.add('hero-ready');
    el.style.visibility = 'visible';
    st.playing = null;
    st.dj = DEFAULT_DJ;
    refreshGeom();
    refreshBigGeom();
    if (applyLayout(BIG_SLOTS, 'big')) renderChars('STANDBY');
    window.addEventListener('resize', onResize, { passive: true });
    if (window.ResizeObserver) {
      try { new ResizeObserver(onResize).observe(app); } catch (e) {}
    }
    if (mq && mq.addEventListener) {
      mq.addEventListener('change', function () {
        reduce = !!mq.matches;
        relayout();
      });
    }
    hookUpdate();
    window.__VJHero = {
      version: 'hero-lcd-1',
      timings: T,
      state: function () {
        return {
          playing: st.playing, word: st.word, dj: st.dj,
          rendered: st.rendered || '',
          anchor: layout.anchor, rolling: !!st.rolling,
          onAir: el.classList.contains('is-onair'),
          reduce: reduce,
          target: layout.m ? layout.m.target : null,
          big: layout.m ? { left: layout.m.left, top: layout.m.top, w: layout.m.w, h: layout.m.h } : null
        };
      }
    };
  }

  if (document.readyState === 'loading') document.addEventListener('DOMContentLoaded', init);
  else init();
})();
