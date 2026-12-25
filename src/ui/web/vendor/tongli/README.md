# 57 段数码管 · 矢量呈现方案

用 57 条**矢量段路径**做一段可复用的数码管显示：没点亮的段按底纹色画（＝「没显示部分的框架」），
点亮的段按亮色画。**只负责「长什么样」**，不含计数动画、不含业务逻辑、不依赖框架，运行时也不加载字体。

![demo](./preview.png)

---

## 1. 快速开始

```html
<link rel="stylesheet" href="./lcd-digits.css">
<script src="./lcd-segments.js"></script>
<script src="./lcd-digits.js"></script>

<div class="lcd-slot"></div>

<script>
  LCDDigits.mount(document.querySelector('.lcd-slot'), '4653');
</script>
```

改值（瞬间切换，无过渡）：

```js
LCDDigits.setValue(document.querySelector('.lcd-slot'), '4654');
```

> 用 `file://` 直接打开 demo 可能被浏览器拦（脚本/CORS），起个本地服务器即可，
> 例如 `python -m http.server` 或 `npx serve`。

---

## 2. 文件

| 文件 | 作用 |
| --- | --- |
| `lcd-segments.js` | 几何数据：57 条段路径 + 94 个字符（0–9 / A–Z / a–z / 常见标点）各自点亮的段（约 55 KB） |
| `lcd-digits.css` | 结构样式 + 配色变量（SVG 里不带 fill，颜色全在 CSS） |
| `lcd-digits.js` | 渲染器：插 defs、生成格子、按值点亮、监听文本变化 |
| `demo.html` | 演示：暗 / 亮两套配色、位数切换、自由输入、非数字兜底 |
| `editor.html` | **段位编辑器**：点格子改某个字符点亮哪些段，导出改动 JSON |
| `LICENSE-FONT.txt` | 矢量来源与字体署名（**分发时保留**） |

---

## 3. API

`window.LCDDigits`

| 方法 | 说明 |
| --- | --- |
| `mount(host, value)` | 在 `host` 里生成结构并点亮，返回 `.lcd` 根节点 |
| `setValue(target, value)` | 改值：位数变了会重建格子，其它只更新变化的格 |
| `sync(root)` / `syncAll()` | 手动把 `.lcd-lit` 的文本同步到格子（自己写计数器时用） |
| `watch()` | 监听 DOM 变化，文本被外部改动时自动同步 |
| `write(value)` | 只要 HTML 字符串时用 |
| `data` | 几何数据本身（`ids` / `paths` / `digits` / `viewBox`） |

`glyphs` 里有的字符才能用段位显示：0–9、A–Z、a–z、以及 `!"#$%&'()*+,-./:;<=>?@[\]^_`{|}~` 共 94 个。
含其它字符（中文、`—` 等）或超过 12 位时，整串自动降级成普通等宽字体。

---

## 4. 结构与着色

```html
<span class="lcd" style="--lcd-n:4" role="img" aria-label="4653">
  <span class="lcd-cells" aria-hidden="true">
    <svg class="lcd-cell" viewBox="0 0 2070 3227">
      <use href="#lcdseg-w01"/><use href="#lcdseg-w02"/>…（57 个）
    </svg>
    ×N
  </span>
  <span class="lcd-lit">4653</span>   <!-- 文本源：读屏 + 同步用，视觉隐藏 -->
</span>
```

- 57 条段路径只在 `<defs>` 里插一次，每格用 `<use>` 引用，改状态就是切换 `class="on"`。
- **颜色全部由 CSS 控制**：`.lcd-cell use` 是底纹，`.lcd-cell use.on` 是亮段
  （SVG 本身不带 `fill`，所以不会被写死的白色盖住）。

```css
.lcd {
  --lcd-size: 120px;               /* 字号：整块尺寸的基准 */
  --lcd-lit: #f2d35f;              /* 亮段颜色 */
  --lcd-ghost-color: #e9c74a;      /* 未点亮段颜色 */
  --lcd-ghost-alpha: .1;           /* 未点亮段透明度 */
  --lcd-glow: rgba(233,199,74,.3); /* 亮段辉光（drop-shadow） */
}
```

---

## 5. 尺寸怎么来的

`viewBox` 是 `0 0 2070 3227`（描摹出来的字形格），所以：

| 量 | 值 |
| --- | --- |
| 单格宽 | `.296em` |
| 单格高 | `.4615em`（= .296 × 3227 / 2070） |
| 格间距 | `.0455em` |
| 步进（宽 + 间距） | `.3415em`（与原始字体 advance 683/2000em 一致） |

改字号只动 `--lcd-size`，其余按比例走。

---

## 6. 为什么用矢量段

- **没有字体依赖**：不用 `@font-face`，不受字体加载影响；整套字符表（94 个）就是一份数据。
- **底纹是免费的**：57 段全部画出来，没点亮的那些天然就是「未显示段的框架」，
  不需要再叠一层底纹字形。
- **段缝是几何自带的**：段与段之间本来就有缝，不是描边或遮罩做出来的效果；
  矢量在任意尺寸下都按比例呈现，放大依然干净。
- **着色可控**：SVG 不带 fill，颜色完全交给主题变量。

---

## 7. 可调项

| 想要 | 改哪里 |
| --- | --- |
| 更大 / 更小 | `--lcd-size` |
| 底纹更明显 / 更淡 | `--lcd-ghost-alpha` |
| 换个底纹色调 | `--lcd-ghost-color` |
| 不要辉光 | `--lcd-glow: transparent` |
| 换数字风格 | 改 `lcd-segments.js` 的 `paths`（段几何）与 `digits`（每个数字点亮哪些段） |

---

## 8. 段位编辑器（editor.html）

检查 / 修正某个字符点亮哪些段：

1. 打开 `editor.html`，左边点字符（或用 `←` `→` 切换），中间点格子里的段＝点亮 / 熄灭
2. 改动自动存在浏览器本地（localStorage），关页面不丢
3. 右上「复制改动 JSON」/「下载 JSON」导出差异表，格式：

```json
{ "E": ["w01","w02","w03","…"], "8": ["w01","…"] }
```

- 只导出和内置表不同的字符；点「撤销」「恢复该字符」「恢复全部」可回退
- 「导入 JSON…」可以把之前导出的改动读回来继续改
- 段 id 就是 SVG 里的段名：`w*` = 白色分段，`g*` = 浅灰分段

把导出的 JSON 交给维护者，就能写回 `lcd-segments.js` 的 `glyphs` 表。

## 9. 许可

- **段几何**：按通力（KONE）电梯 57 段数码管官网公开的分段样式自行描摹，属于本项目的二创矢量数据；
  不含任何第三方字体文件。详见 `LICENSE-FONT.txt`。
- 早期版本曾借用社区二创字体《KONE 57-segment LCD》作为「每个字符点亮哪些段」的参考，
  该字体既未随本方案分发，也已不再参与渲染。
- 「KONE」为通力公司商标；本方案为非官方实现，与该品牌无隶属关系。
- **本方案代码**（`lcd-digits.css` / `lcd-digits.js` / `demo.html` / `editor.html`）：可自由取用、修改。
