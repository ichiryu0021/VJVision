/* VJVision 3.0 — macOS console bridge shim.
 *
 * Injected by ConsoleWindowController as a WKUserScript at document start,
 * before src/ui/web/app.js runs. It provides a minimal, in-process
 * window.chrome.webview compatibility layer for the existing WebView2 page:
 *
 *   JS -> native : window.chrome.webview.postMessage(object)
 *                  -> window.webkit.messageHandlers.vjConsole.postMessage(object)
 *   native -> JS : evaluateJavaScript("window.__vjConsoleReceive(object)")
 *                  -> 'message' listeners registered on window.chrome.webview
 *
 * No network, ports, eval, or external resources are involved. The page's
 * Content-Security-Policy stays in force; WKUserScript injection and the
 * native evaluateJavaScript entry point are not subject to it.
 *
 * Also reveals the page's frameless resize grips (.rz). The shared
 * styles.css declares `.rz { display: none; }` for the WebView2 host; app.js
 * already wires them to post {type:"window", action:"resize", edge} on
 * mousedown, so the shim only makes them hit-testable and leaves every other
 * CSS rule (including user-select) untouched. Drag/resize themselves are
 * performed by native AppKit code in ConsoleWindowController.
 *
 * It also adapts Windows-only copy for macOS without touching src/ui/web:
 *  - patches two Windows-only i18n strings (defaultLoopback, chainAudio) with
 *    CoreAudio/input-device wording as soon as i18n.js publishes
 *    window.VJ_I18N, plus again at DOMContentLoaded;
 *  - rewrites the static stack labels in index.html at DOMContentLoaded using
 *    exact (trimmed) text-node matches only: WASAPI -> COREAUDIO, WEBVIEW2 (or
 *    the older QT QUICK) -> WKWEBVIEW, "WASAPI → WEBVIEW2" / "WASAPI → QT QUICK"
 *    -> "CoreAudio → WKWebView", "WASAPI / FINGERPRINT / CHARGEBAR" ->
 *    "CoreAudio / FINGERPRINT / CHARGEBAR", "LOOPBACK / 44.1K / FLOAT32" ->
 *    "INPUT / 44.1K / FLOAT32";
 *  - replaces the hard-coded Windows path hint on #musicInput
 *    (D:\Music\Archive) with ~/Music/VJVision via its placeholder attribute.
 *
 * Latest-master UPDATE sidebar/modal, the djName input and both modal layers
 * are otherwise untouched. updateCheck / updateApply / updateOpenPage (JS ->
 * native) and update (native -> JS) pass straight through the bridge like any
 * other message; no native/AppModel change is needed for the shim.
 *
 * Deliberately NOT adapted: #updMode. app.js renders it from
 * state.update.installed as PORTABLE or INSTALLED · UAC. Per lead decision the
 * Mac updater sets installed=false, so the badge shows PORTABLE exactly as the
 * Windows UI does; the shim does not remap it.
 *
 * Keep this file self-contained ES5-compatible JavaScript: it must run before
 * any page script, and is injected into the page's main content world so that
 * app.js sees window.chrome.webview.
 */
(function () {
  'use strict';

  var SHIM_VERSION = '1.0.0';
  var HANDLER_NAME = 'vjConsole';
  var RECEIVE_NAME = '__vjConsoleReceive';
  var STYLE_ID = 'vj-console-macos-shim-style';
  var MAX_PENDING = 256;

  if (window[RECEIVE_NAME] && window.__vjConsoleShim && window.__vjConsoleShim.installed) {
    return; // injected twice; keep the first instance
  }

  var nativeHandler = null;
  try {
    var messageHandlers = window.webkit && window.webkit.messageHandlers;
    nativeHandler = messageHandlers && messageHandlers[HANDLER_NAME];
  } catch (e) {
    nativeHandler = null;
  }
  var nativeAvailable = !!(nativeHandler && typeof nativeHandler.postMessage === 'function');

  var listeners = [];
  var pendingInbound = [];

  function errorText(err) {
    if (err && err.stack) return String(err.stack);
    if (err && err.message) return String(err.message);
    try { return String(err); } catch (e) { return 'unknown error'; }
  }

  /* Report an exception that happened inside page code called by the bridge,
     mirroring the page's own window 'error' -> {type:"jsError"} handling. */
  function reportError(detail) {
    if (!nativeAvailable) return;
    try {
      nativeHandler.postMessage({ type: 'jsError', detail: String(detail) });
    } catch (e) { /* never let diagnostics break message delivery */ }
  }

  function postMessage(message) {
    if (!nativeAvailable) return false;
    try {
      nativeHandler.postMessage(message);
      return true;
    } catch (e) {
      // WebKit structured clone rejects functions/symbols/cycles.
      reportError('console shim postMessage failed: ' + errorText(e));
      return false;
    }
  }

  function makeMessageEvent(data) {
    try {
      if (typeof window.MessageEvent === 'function') {
        return new window.MessageEvent('message', {
          data: data,
          origin: 'vjvision-native',
          source: null,
          ports: []
        });
      }
    } catch (e) { /* fall through to a plain event-shaped object */ }
    return { type: 'message', data: data, origin: 'vjvision-native', source: null, ports: [] };
  }

  function deliver(entry, listener) {
    try {
      listener.call(webview, entry.event);
    } catch (err) {
      reportError('console message listener error: ' + errorText(err));
    }
  }

  /* Called by native evaluateJavaScript:
       window.__vjConsoleReceive(<JSON object literal>)
     Queues messages that arrive before the first listener is added, so an
     early windowState or init is not lost. */
  function receive(payload) {
    var entry = { data: payload, event: makeMessageEvent(payload) };
    if (listeners.length === 0) {
      if (pendingInbound.length >= MAX_PENDING) pendingInbound.shift();
      pendingInbound.push(entry);
      return true;
    }
    var snapshot = listeners.slice();
    for (var i = 0; i < snapshot.length; i += 1) deliver(entry, snapshot[i]);
    var onmessage = webview.onmessage;
    if (typeof onmessage === 'function') {
      try {
        onmessage.call(webview, entry.event);
      } catch (err2) {
        reportError('console onmessage listener error: ' + errorText(err2));
      }
    }
    return true;
  }

  function addEventListener(type, listener) {
    if (type !== 'message' || typeof listener !== 'function') return;
    if (listeners.indexOf(listener) === -1) listeners.push(listener);
    if (pendingInbound.length > 0 && listeners.length > 0) {
      var queue = pendingInbound;
      pendingInbound = [];
      for (var i = 0; i < queue.length; i += 1) {
        var entry = queue[i];
        var snapshot = listeners.slice();
        for (var j = 0; j < snapshot.length; j += 1) deliver(entry, snapshot[j]);
      }
    }
  }

  function removeEventListener(type, listener) {
    if (type !== 'message') return;
    var index = listeners.indexOf(listener);
    if (index !== -1) listeners.splice(index, 1);
  }

  function dispatchEvent(event) {
    if (!event || event.type !== 'message') return false;
    return receive(event.data);
  }

  var webview = {
    postMessage: postMessage,
    addEventListener: addEventListener,
    removeEventListener: removeEventListener,
    dispatchEvent: dispatchEvent,
    onmessage: null
  };

  /* Expose window.chrome.webview, preserving any pre-existing window.chrome. */
  try {
    var chromeObject = window.chrome;
    if (!chromeObject || (typeof chromeObject !== 'object' && typeof chromeObject !== 'function')) {
      chromeObject = {};
      try {
        Object.defineProperty(window, 'chrome', {
          value: chromeObject,
          configurable: true,
          writable: true,
          enumerable: true
        });
      } catch (defineWindowError) {
        window.chrome = chromeObject;
      }
    }
    try {
      chromeObject.webview = webview;
    } catch (assignError) {
      Object.defineProperty(chromeObject, 'webview', {
        value: webview,
        configurable: true,
        writable: true
      });
    }
  } catch (e) {
    try { window.chrome = { webview: webview }; } catch (e2) { /* window frozen; app.js falls back to demo */ }
  }

  Object.defineProperty(window, RECEIVE_NAME, {
    value: receive,
    configurable: true,
    writable: false,
    enumerable: false
  });

  try {
    window.__vjConsoleShim = Object.freeze({
      installed: true,
      version: SHIM_VERSION,
      handlerName: HANDLER_NAME,
      nativeAvailable: nativeAvailable
    });
  } catch (e3) { /* diagnostics only */ }

  /* ---- macOS copy adaptation: patch the two Windows-only strings ----
     src/ui/web/i18n.js is loaded as a deferred script after this shim. We
     intercept its `window.VJ_I18N = {zh, en}` assignment (the property is
     configurable at document start) so the patched dictionary is already in
     place before app.js boot() calls applyI18n(); DOMContentLoaded and a
     zero-delay timer re-apply the patch defensively. Only the four entries
     below are changed; all other copy stays exactly as shipped. */
  var I18N_OVERRIDES = [
    ['zh', 'defaultLoopback', '默认输入设备'],
    ['zh', 'chainAudio', 'CoreAudio 输入采集'],
    ['en', 'defaultLoopback', 'Default input device'],
    ['en', 'chainAudio', 'CoreAudio input capture']
  ];

  function patchI18n(dictionary) {
    if (!dictionary || typeof dictionary !== 'object') return;
    for (var i = 0; i < I18N_OVERRIDES.length; i += 1) {
      var entry = I18N_OVERRIDES[i];
      var table = dictionary[entry[0]];
      if (table && typeof table === 'object') table[entry[1]] = entry[2];
    }
  }

  try {
    var initialI18n = window.VJ_I18N;
    patchI18n(initialI18n);
    var i18nDescriptor = Object.getOwnPropertyDescriptor(window, 'VJ_I18N');
    if (!i18nDescriptor || i18nDescriptor.configurable) {
      var storedI18n = initialI18n;
      Object.defineProperty(window, 'VJ_I18N', {
        configurable: true,
        enumerable: true,
        get: function () { return storedI18n; },
        set: function (value) {
          storedI18n = value;
          patchI18n(value);
        }
      });
    }
  } catch (i18nError) {
    /* DOMContentLoaded / timer below still patch the dictionary if assignment is blocked. */
  }

  function patchI18nAgain() {
    try { patchI18n(window.VJ_I18N); } catch (e) { /* copy adaptation is best-effort */ }
  }
  setTimeout(patchI18nAgain, 0);

  /* ---- macOS copy adaptation: static Windows-only stack labels ----
     index.html contains a few hard-coded, non-i18n labels that name Windows
     technologies. Replace them with macOS-accurate text at DOMContentLoaded.
     Matches are exact (trimmed) full text nodes, so only these labels change
     and every other string, class, id and listener stays untouched.

     Latest master (5197ca2) renamed the WebView label from "QT QUICK" to
     "WEBVIEW2" in the rail ribbon and the session eyebrow; both spellings are
     listed so this shim also works with the pre-parity page:
       rail ribbon spans: "WASAPI" -> "COREAUDIO", "WEBVIEW2"/"QT QUICK" -> "WKWEBVIEW"
       session eyebrow:  "WASAPI → WEBVIEW2" (or "WASAPI → QT QUICK")
                           -> "CoreAudio → WKWebView"
       session footer:   "WASAPI / FINGERPRINT / CHARGEBAR"
                           -> "CoreAudio / FINGERPRINT / CHARGEBAR"
       decode pipeline:  "LOOPBACK / 44.1K / FLOAT32" -> "INPUT / 44.1K / FLOAT32" */
  var STATIC_TEXT_REPLACEMENTS = [
    ['WASAPI', 'COREAUDIO'],
    ['WEBVIEW2', 'WKWEBVIEW'],
    ['QT QUICK', 'WKWEBVIEW'],
    ['WASAPI → WEBVIEW2', 'CoreAudio → WKWebView'],
    ['WASAPI → QT QUICK', 'CoreAudio → WKWebView'],
    ['WASAPI / FINGERPRINT / CHARGEBAR', 'CoreAudio / FINGERPRINT / CHARGEBAR'],
    ['LOOPBACK / 44.1K / FLOAT32', 'INPUT / 44.1K / FLOAT32']
  ];

  function patchStaticCopy() {
    try {
      if (!document.body) return;
      var showText = (window.NodeFilter && window.NodeFilter.SHOW_TEXT) || 4;
      var walker = document.createTreeWalker(document.body, showText, null, false);
      var node;
      while ((node = walker.nextNode())) {
        var text = node.nodeValue;
        if (!text) continue;
        var trimmed = text.trim();
        for (var i = 0; i < STATIC_TEXT_REPLACEMENTS.length; i += 1) {
          var pair = STATIC_TEXT_REPLACEMENTS[i];
          if (trimmed === pair[0]) {
            node.nodeValue = text.replace(pair[0], pair[1]);
            break;
          }
        }
      }
    } catch (e) { /* static copy adaptation is best-effort */ }
  }

  /* ---- one hard-coded Windows path hint: #musicInput placeholder ----
     The archive page's music-directory field ships with placeholder
     "D:\Music\Archive". Replace only that exact attribute value; the input's
     id, listeners, data-* hooks and value handling stay untouched. */
  function patchMacPlaceholders() {
    try {
      var musicInput = document.getElementById('musicInput');
      if (musicInput && musicInput.getAttribute('placeholder') === 'D:\\Music\\Archive') {
        musicInput.setAttribute('placeholder', '~/Music/VJVision');
      }
    } catch (e) { /* attribute adaptation is best-effort */ }
  }

  /* ---- frameless resize grips: make the existing .rz elements hittable ---- */
  var SHIM_CSS = [
    '/* VJVision macOS bridge: styles.css hides .rz for WebView2; reveal the grips so app.js can ask native to resize. */',
    'body:not(.is-maximized) .rz { display: block !important; }',
    'body.is-maximized .rz { display: none !important; }',
    '/* Native NSEvent tracking handles titlebar drags; do not opt the titlebar into a browser drag region. */',
    '.titlebar { -webkit-app-region: no-drag !important; }'
  ].join('\n');

  function installStyle() {
    try {
      var host = document.head || document.documentElement;
      if (!host || document.getElementById(STYLE_ID)) return;
      var style = document.createElement('style');
      style.id = STYLE_ID;
      style.appendChild(document.createTextNode(SHIM_CSS));
      host.appendChild(style);
    } catch (e) { /* the window still works without visible .rz handles */ }
  }

  function onDomContentLoaded() {
    patchI18nAgain();
    patchStaticCopy();
    patchMacPlaceholders();
    installStyle();
  }

  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', onDomContentLoaded, { once: true });
  } else {
    onDomContentLoaded();
  }
})();
