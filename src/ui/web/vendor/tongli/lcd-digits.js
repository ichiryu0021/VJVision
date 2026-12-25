/* ==========================================================================
   57 段数码管 · 矢量呈现方案（不含动画）
   --------------------------------------------------------------------------
   依赖 lcd-segments.js（57 条段路径 + 0-9 各自点亮的段）。
   输出结构：

     .lcd[--lcd-n=4]
       .lcd-cells                 ← 每个数字一个 <svg>，内含 57 个 <use>
         svg.lcd-cell × N
       .lcd-lit                   ← 文本源（读屏 / 取值），视觉隐藏

   颜色由 CSS 负责（.lcd-cell use / .lcd-cell use.on），本文件不写任何 fill。
   ========================================================================== */

(function (global) {
  'use strict';

  const DATA = global.LCD_SEGMENTS || { ids: [], paths: {}, glyphs: {}, viewBox: '0 0 2070 3227' };
  const MAX_CHARS = 12;
  const SVG_NS = 'http://www.w3.org/2000/svg';
  let observers = null;
  let syncQueued = false;

  /** 段位表里有的字符才能显示（数字 / 大小写字母 / 常见标点） */
  function renderable(text) {
    if (!text || text.length > MAX_CHARS) return false;
    return Array.from(text).every((ch) => Object.prototype.hasOwnProperty.call(DATA.glyphs, ch));
  }

  function escapeHtml(text) {
    return String(text).replace(/[&<>"']/g, (ch) => ({
      '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;',
    }[ch]));
  }

  /** 57 条段路径只插一次，挂到 body 上 */
  function mountDefs() {
    if (document.getElementById('lcd-seg-defs')) return;
    const defs = Object.keys(DATA.paths)
      .map((id) => `<path id="lcdseg-${id}" d="${DATA.paths[id]}"/>`).join('');
    const holder = document.createElement('div');
    holder.innerHTML = `<svg id="lcd-seg-defs" class="lcd-seg-defs" aria-hidden="true" focusable="false"><defs>${defs}</defs></svg>`;
    document.body.appendChild(holder.firstElementChild);
  }

  function cellMarkup() {
    const uses = DATA.ids.map((id) => `<use href="#lcdseg-${id}"/>`).join('');
    return `<svg class="lcd-cell" viewBox="${DATA.viewBox}" aria-hidden="true" focusable="false">${uses}</svg>`;
  }

  /** 生成结构（不点亮任何段） */
  function markup(value) {
    const text = String(value == null ? '' : value);
    if (!renderable(text)) {
      return `<span class="lcd lcd-plain"><span class="lcd-lit">${escapeHtml(text)}</span></span>`;
    }
    const cells = Array.from(text, () => cellMarkup()).join('');
    return `<span class="lcd" style="--lcd-n:${text.length}" role="img" aria-label="${escapeHtml(text)}">`
      + `<span class="lcd-cells" aria-hidden="true">${cells}</span>`
      + `<span class="lcd-lit">${text}</span>`
      + '</span>';
  }

  /** 把文本逐位同步到格子上（只改变化的格） */
  function sync(root) {
    if (!root) return;
    const lit = root.querySelector('.lcd-lit');
    const cells = root.querySelectorAll('.lcd-cell');
    if (!lit || !cells.length) return;
    const text = (lit.textContent || '').trim();
    cells.forEach((cell, index) => {
      const ch = text[index] || '';
      if (cell.dataset.ch === ch) return;
      cell.dataset.ch = ch;
      const on = new Set(DATA.glyphs[ch] || []);
      const uses = cell.querySelectorAll('use');
      for (let i = 0; i < DATA.ids.length && i < uses.length; i += 1) {
        uses[i].classList.toggle('on', on.has(DATA.ids[i]));
      }
    });
  }

  function syncAll() {
    document.querySelectorAll('.lcd:not(.lcd-plain)').forEach(sync);
  }

  function scheduleSync() {
    if (syncQueued) return;
    syncQueued = true;
    requestAnimationFrame(() => {
      syncQueued = false;
      syncAll();
    });
  }

  /** 在 host 里生成结构并点亮 */
  function mount(host, value) {
    if (!host) return null;
    mountDefs();
    host.innerHTML = markup(value);
    const root = host.querySelector('.lcd');
    sync(root);
    return root;
  }

  /** 改值重绘（纯呈现，没有任何过渡动画） */
  function setValue(target, value) {
    const root = target && target.classList && target.classList.contains('lcd')
      ? target
      : (target ? target.querySelector('.lcd') : null);
    if (!root) return null;
    const text = String(value == null ? '' : value);
    // 非数字，或当前是普通字形兜底而新值是数字 —— 都要重新生成结构
    if (!renderable(text) || root.classList.contains('lcd-plain')) {
      return mount(root.parentElement || root, text);
    }
    const lit = root.querySelector('.lcd-lit');
    if (!lit) return null;
    lit.textContent = text;
    root.style.setProperty('--lcd-n', String(text.length));
    const cells = root.querySelectorAll('.lcd-cell');
    if (cells.length !== text.length) {
      // 位数变了：重建格子（保持同样的位置）
      const host = root.parentElement || root;
      return mount(host, text);
    }
    sync(root);
    return root;
  }

  /** 监听 DOM 变化，文本被外部改动（比如自己写的计数器）时自动同步 */
  function watch() {
    mountDefs();
    observers = [new MutationObserver(scheduleSync)];
    observers[0].observe(document.body, { childList: true, subtree: true, characterData: true });
    scheduleSync();
  }

  global.LCDDigits = { mount, setValue, sync, syncAll, write: markup, watch, data: DATA };
})(window);
