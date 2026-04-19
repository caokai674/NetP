---
name: svg-animations
description: Create beautiful, performant SVG graphics, illustrations, layouts, and animations. Use this skill when the user asks to create or optimize SVG graphics, icons, posters, exhibition boards, infographics, dashboards, animated logos, path animations, morphing shapes, loading spinners, or any animated/static SVG content. Covers layout workflow, typography, overflow control, SMIL animations, CSS-driven SVG animation, path drawing effects, shape morphing, motion paths, gradients, masks, and filters.
---

这个 skill 不只适用于“动画”，也适用于**静态 SVG 展板、信息图、海报、流程图、图标系统、仪表盘插画**。

如果任务是：

- 新建一个 SVG 图形、插画、图标或动画
- 优化已有 SVG 的排版、层级、配色、留白
- 修复文字溢出、遮挡、错位、比例失衡
- 导出适合打印、网页展示或预览审查的 SVG / PNG

那么就应该使用这个 skill。

SVG 本质上是图像标记语言：每个元素都是 DOM 节点，既可以被样式化，也可以被动画化；但与此同时，**SVG 的文字排版能力远弱于 HTML**。实际项目里，最常见的问题不是“不会画路径”，而是：

- 文本不会自动换行
- 字体渲染和预估宽度不稳定
- 不同渲染器里行高、字重、字距表现不一致
- 看代码感觉没问题，导出 PNG 后却出现溢出、遮挡、错位

所以这个 skill 的重点不应只是“会写 SVG 语法”，而是要采用**先布局、再渲染、再看图修**的工作流。

## 实操工作流（非常重要）

### 1. 先确认 SVG 的用途

先分清是下面哪一类：

- **网页内联 SVG**：适合 CSS / JS 动画和交互
- **独立 SVG 文件**：适合图标、插画、打印稿、展示板
- **打印 / 展板 SVG**：必须关注物理尺寸、留白、安全边界、导出清晰度
- **动画 SVG**：必须考虑性能、兼容性、减少动态偏好

用途不同，布局策略和导出策略都不同。

### 2. 先搭骨架，不要一开始就堆文本细节

优先建立：

- `viewBox`
- 外边距（safe margin）
- 主分栏 / 主区块
- 卡片尺寸
- 标题层级
- 主视觉和证据区位置

对展板、信息图、仪表盘类 SVG，建议先画：

- 总背景
- 顶部标题区
- 中部主图区
- 底部补充信息区

确认比例后再填文字。

### 3. SVG 文字必须“手动排版”

**SVG 不会像 HTML 那样自动按容器宽度换行。**

所以实操时要遵守这些规则：

- 长句必须主动拆成多行 `<text>` 或 `<tspan>`
- 不要假设“看起来差不多能装下”
- 中文标题要预留更宽安全边界
- 一张卡片里标题和正文要用不同字号 / 字重类
- 同一块信息宁可多两行，也不要硬挤成一行

如果是评委展板、海报、说明卡片，宁可牺牲一点紧凑度，也不要冒溢出风险。

### 4. 每做一轮排版，都要立即渲染检查

不要只看源码坐标。

推荐循环：

1. 修改 SVG
2. 导出 PNG 预览
3. 直接看图
4. 只修一个局部问题
5. 再导出、再确认

典型命令：

```bash
rsvg-convert -o /tmp/preview.png board.svg
```

对于打印板、展板、答辩海报，这一步不是可选项，是必做项。

### 5. 优先做“稳定布局”，再谈视觉花活

真实项目里，失败最多的不是缺少滤镜，而是：

- 卡片内容挤压
- 标题撞到正文
- 右侧说明框超出边界
- 底部区块被上方内容挤没

所以优先级应该是：

1. 信息可读
2. 结构稳定
3. 视觉统一
4. 动画和装饰

不要反过来。

## 静态 SVG 展板 / 信息图经验

### 1. 用“阅读路径”组织版面，而不是平均铺满

对评审型版面，优先考虑阅读顺序：

1. 标题 / 一句话价值
2. 核心指标
3. 问题定义
4. 方法主图
5. 证据矩阵
6. 创新 / 价值 / 结论

不要机械地把区域平均切块。

### 2. 顶部最容易出问题

顶部区通常同时包含：

- 大标题
- 副标题
- 摘要说明
- 右侧说明卡片
- 指标卡片

这里最容易发生互相遮挡。稳妥做法：

- 左右分栏明确
- 左侧标题区限宽
- 右侧说明卡单独限宽
- 标题文案控制在 2~3 行
- 摘要控制在 2~4 行

### 3. 卡片内文字不要贴边

经验值：

- 卡片内边距至少 `16~24`
- 小字行距适当放大
- 标题与正文之间留明显间隔
- 最后一行文字下方留安全余量

如果刚好“贴着边但没出界”，在不同字体环境下依然可能出问题。

### 4. CJK 文本要保守估计宽度

中文、日文、韩文在不同环境下的宽度表现更不稳定。

实操建议：

- 中文长句尽量切短
- 同一行避免混入过多英文大写缩写
- 对 `BPF Map`、`NetPredictor`、`QoS` 这类术语预留额外空间
- 评审用图里少写过长的解释句，多拆成要点句

### 5. 用类管理字号，不要在每个元素上散写

推荐把以下类单独抽出来：

- title
- subtitle
- section
- card title
- body
- small
- caption

这样后面统一缩放时不会失控。

## SVG 文本溢出修复清单

看到文字超出、撞边、压线时，按下面顺序修：

1. **先看渲染图，不要只看源码**
2. 缩短文案，而不是第一时间缩到很小
3. 手动拆行
4. 增大卡片高度或宽度
5. 增加左/右内边距
6. 再考虑降低字号
7. 修完立即重新导出 PNG 复查

不要一上来就靠 `font-size` 硬压，通常会把层级一起压坏。

## 建议的交付工作流

当用户要求“优化 SVG”时，优先按这个顺序执行：

1. 阅读现有 SVG 结构
2. 找出主分区、样式类、可复用定义
3. 渲染当前版本并直接看图
4. 记录最明显的问题：溢出、遮挡、密度、层级、留白
5. 一次只修一类问题
6. 每轮修完重新渲染
7. 最后再导出目标 PNG / SVG / PDF

如果只改代码不看图，极容易连续犯排版错误。

下面的内容继续保留 SVG 基础语法、动画方法和常见配方，适合作为参考手册使用。

## SVG Fundamentals

### Coordinate System
SVGs use a coordinate system defined by `viewBox="minX minY width height"`. The viewBox is your canvas — all coordinates are relative to it, making SVGs resolution-independent.

```svg
<svg viewBox="0 0 200 200" xmlns="http://www.w3.org/2000/svg">
  <!-- 200x200 unit canvas, scales to any size -->
</svg>
```

### Shape Primitives

```svg
<rect x="10" y="10" width="80" height="40" rx="4" fill="#1a1a1a" />
<circle cx="50" cy="50" r="30" fill="#e63946" />
<ellipse cx="50" cy="50" rx="40" ry="20" fill="#457b9d" />
<line x1="10" y1="10" x2="90" y2="90" stroke="#2a9d8f" stroke-width="2" />
<polygon points="50,5 95,90 5,90" fill="#e9c46a" />
<polyline points="10,80 40,20 70,60 100,10" fill="none" stroke="#264653" stroke-width="2" />
```

### The `<path>` Element — The Power Tool

The `d` attribute defines a path using commands. Uppercase = absolute, lowercase = relative.

| Command | Purpose | Syntax |
|---------|---------|--------|
| M/m | Move to | `M x y` |
| L/l | Line to | `L x y` |
| H/h | Horizontal line | `H x` |
| V/v | Vertical line | `V y` |
| C/c | Cubic bézier | `C x1 y1, x2 y2, x y` |
| S/s | Smooth cubic bézier | `S x2 y2, x y` |
| Q/q | Quadratic bézier | `Q x1 y1, x y` |
| T/t | Smooth quadratic | `T x y` |
| A/a | Elliptical arc | `A rx ry rotation large-arc sweep x y` |
| Z/z | Close path | `Z` |

**Cubic Bézier** (`C`): Two control points define the curve. The first control point sets the departure angle, the second sets the arrival angle.

```svg
<path d="M 10 80 C 40 10, 65 10, 95 80" stroke="#000" fill="none" stroke-width="2" />
```

**Smooth Cubic** (`S`): Reflects the previous control point automatically — perfect for chaining fluid S-curves.

```svg
<path d="M 10 80 C 40 10, 65 10, 95 80 S 150 150, 180 80" stroke="#000" fill="none" />
```

**Arc** (`A`): `rx ry x-rotation large-arc-flag sweep-flag x y`
- `large-arc-flag`: 0 = small arc, 1 = large arc (>180°)
- `sweep-flag`: 0 = counterclockwise, 1 = clockwise

```svg
<!-- Heart shape using arcs and quadratic curves -->
<path d="M 10,30 A 20,20 0,0,1 50,30 A 20,20 0,0,1 90,30 Q 90,60 50,90 Q 10,60 10,30 Z"
      fill="#e63946" />
```

### Grouping and Transforms

```svg
<g transform="translate(50, 50) rotate(45)" opacity="0.8">
  <rect x="-20" y="-20" width="40" height="40" fill="#264653" />
</g>
```

Use `<g>` to group elements for collective transforms, styling, and animation targets.

### Gradients, Masks, and Filters

```svg
<defs>
  <!-- Linear gradient -->
  <linearGradient id="grad" x1="0%" y1="0%" x2="100%" y2="100%">
    <stop offset="0%" stop-color="#e63946" />
    <stop offset="100%" stop-color="#457b9d" />
  </linearGradient>

  <!-- Radial gradient -->
  <radialGradient id="glow" cx="50%" cy="50%" r="50%">
    <stop offset="0%" stop-color="#fff" stop-opacity="0.8" />
    <stop offset="100%" stop-color="#fff" stop-opacity="0" />
  </radialGradient>

  <!-- Mask -->
  <mask id="reveal">
    <rect width="100%" height="100%" fill="black" />
    <circle cx="100" cy="100" r="50" fill="white" />
  </mask>

  <!-- Blur filter -->
  <filter id="blur">
    <feGaussianBlur in="SourceGraphic" stdDeviation="3" />
  </filter>
</defs>

<rect width="200" height="200" fill="url(#grad)" />
<rect width="200" height="200" fill="url(#grad)" mask="url(#reveal)" />
<circle cx="50" cy="50" r="20" filter="url(#blur)" fill="#e63946" />
```

---

## CSS Animations on SVG

Many SVG attributes are valid CSS properties: `fill`, `stroke`, `opacity`, `transform`, `stroke-dasharray`, `stroke-dashoffset`, etc.

### Basic CSS Animation

```css
.pulse {
  animation: pulse 2s ease-in-out infinite;
  transform-origin: center;
}
@keyframes pulse {
  0%, 100% { transform: scale(1); opacity: 1; }
  50% { transform: scale(1.15); opacity: 0.7; }
}
```

### Stroke Drawing Animation (The Classic)

The most iconic SVG animation. Uses `stroke-dasharray` and `stroke-dashoffset` to make a path appear to draw itself.

**How it works:**
1. Set `stroke-dasharray` to the path's total length (one giant dash + one giant gap)
2. Set `stroke-dashoffset` to the same length (shifts the dash off-screen)
3. Animate `stroke-dashoffset` to 0 (slides the dash into view)

```svg
<svg viewBox="0 0 200 200">
  <path class="draw" d="M 20 100 C 20 50, 80 50, 80 100 S 140 150, 140 100"
        fill="none" stroke="#1a1a1a" stroke-width="3" />
</svg>

<style>
  .draw {
    stroke-dasharray: 300;
    stroke-dashoffset: 300;
    animation: draw 2s ease forwards;
  }
  @keyframes draw {
    to { stroke-dashoffset: 0; }
  }
</style>
```

**Getting exact path length in JS:**
```js
const path = document.querySelector('.draw');
const length = path.getTotalLength();
path.style.strokeDasharray = length;
path.style.strokeDashoffset = length;
```

### Staggered Multi-Path Drawing

```css
.line-1 { animation-delay: 0s; }
.line-2 { animation-delay: 0.3s; }
.line-3 { animation-delay: 0.6s; }
```

### CSS `d` Property Animation

Modern browsers support animating the `d` attribute directly in CSS:

```css
path {
  d: path("M 10,30 A 20,20 0,0,1 50,30 A 20,20 0,0,1 90,30 Q 90,60 50,90 Q 10,60 10,30 z");
  transition: d 0.5s ease;
}
path:hover {
  d: path("M 10,50 A 20,20 0,0,1 50,10 A 20,20 0,0,1 90,50 Q 90,80 50,100 Q 10,80 10,50 z");
}
```

**Requirement:** Both paths must have the same number and types of commands for interpolation to work.

---

## SMIL Animations (Native SVG)

SMIL animations are declared directly inside SVG markup. They work even when SVG is loaded as an `<img>` or CSS `background-image` — where CSS and JS can't reach.

### `<animate>` — Animate Any Attribute

```svg
<circle cx="50" cy="50" r="20" fill="#e63946">
  <animate attributeName="r" from="20" to="40" dur="1s"
           repeatCount="indefinite" />
</circle>
```

With keyframes:
```svg
<animate attributeName="cx"
         values="50; 150; 100; 50"
         keyTimes="0; 0.33; 0.66; 1"
         dur="3s" repeatCount="indefinite" />
```

### `<animateTransform>` — Transform Animations

```svg
<rect x="-20" y="-20" width="40" height="40" fill="#264653">
  <animateTransform attributeName="transform" type="rotate"
                    from="0" to="360" dur="4s" repeatCount="indefinite" />
</rect>
```

Types: `translate`, `scale`, `rotate`, `skewX`, `skewY`

### `<animateMotion>` — Move Along a Path

```svg
<circle r="5" fill="#e63946">
  <animateMotion dur="3s" repeatCount="indefinite" rotate="auto">
    <mpath href="#motionPath" />
  </animateMotion>
</circle>
<path id="motionPath" d="M 20,50 C 20,0 80,0 80,50 S 140,100 140,50"
      fill="none" stroke="#ccc" />
```

`rotate="auto"` orients the element tangent to the path. `rotate="auto-reverse"` flips it 180°.

### `<set>` — Discrete Value Changes

```svg
<rect width="40" height="40" fill="#264653">
  <set attributeName="fill" to="#e63946" begin="1s" />
</rect>
```

### Timing and Synchronization

```svg
<!-- Chain animations by referencing IDs -->
<animate id="first" attributeName="cx" to="150" dur="1s" fill="freeze" />
<animate attributeName="cy" to="150" dur="1s" begin="first.end" fill="freeze" />
<animate attributeName="r" to="30" dur="0.5s" begin="first.end + 0.5s" fill="freeze" />
```

Trigger values:
- `begin="click"` — on click
- `begin="2s"` — after 2 seconds
- `begin="other.end"` — when another animation ends
- `begin="other.end + 1s"` — 1s after another ends
- `begin="other.repeat(2)"` — on 2nd repeat of another

### Easing with `calcMode` and `keySplines`

```svg
<animate attributeName="cx" values="50;150" dur="1s"
         calcMode="spline" keySplines="0.42 0 0.58 1" />
```

`calcMode` options: `linear` (default), `discrete`, `paced`, `spline`

`keySplines` takes cubic-bezier control points (x1 y1 x2 y2) per interval. Common easings:
- Ease-in-out: `0.42 0 0.58 1`
- Ease-out: `0 0 0.58 1`
- Bounce-ish: `0.34 1.56 0.64 1`

### Shape Morphing with SMIL

Both shapes must have identical command structures (same number of points, same command types):

```svg
<path fill="#e63946">
  <animate attributeName="d" dur="2s" repeatCount="indefinite"
    values="M 50,10 L 90,90 L 10,90 Z;
            M 50,90 L 90,10 L 10,10 Z;
            M 50,10 L 90,90 L 10,90 Z" />
</path>
```

---

## Animation Patterns & Recipes

### Loading Spinner

```svg
<svg viewBox="0 0 50 50">
  <circle cx="25" cy="25" r="20" fill="none" stroke="#1a1a1a"
          stroke-width="3" stroke-linecap="round"
          stroke-dasharray="90 150" stroke-dashoffset="0">
    <animateTransform attributeName="transform" type="rotate"
                      from="0 25 25" to="360 25 25" dur="1s"
                      repeatCount="indefinite" />
    <animate attributeName="stroke-dashoffset" values="0;-280"
             dur="1.5s" repeatCount="indefinite" />
  </circle>
</svg>
```

### Animated Checkmark

```svg
<svg viewBox="0 0 52 52">
  <circle cx="26" cy="26" r="24" fill="none" stroke="#4caf50"
          stroke-width="2" class="draw"
          style="stroke-dasharray:150;stroke-dashoffset:150;
                 animation:draw .6s ease forwards" />
  <path fill="none" stroke="#4caf50" stroke-width="3"
        stroke-linecap="round" stroke-linejoin="round"
        d="M14 27l7 7 16-16" class="draw"
        style="stroke-dasharray:50;stroke-dashoffset:50;
               animation:draw .4s ease .5s forwards" />
</svg>
```

### Morphing Hamburger to X

```svg
<svg viewBox="0 0 24 24" id="menu">
  <path id="top" d="M 3,6 L 21,6" stroke="#1a1a1a" stroke-width="2" stroke-linecap="round">
    <animate attributeName="d" to="M 5,5 L 19,19" dur="0.3s" begin="menu.click" fill="freeze" />
  </path>
  <path id="mid" d="M 3,12 L 21,12" stroke="#1a1a1a" stroke-width="2" stroke-linecap="round">
    <animate attributeName="opacity" to="0" dur="0.1s" begin="menu.click" fill="freeze" />
  </path>
  <path id="bot" d="M 3,18 L 21,18" stroke="#1a1a1a" stroke-width="2" stroke-linecap="round">
    <animate attributeName="d" to="M 5,19 L 19,5" dur="0.3s" begin="menu.click" fill="freeze" />
  </path>
</svg>
```

### Gradient Animation (Color Shift)

```svg
<defs>
  <linearGradient id="shift" x1="0%" y1="0%" x2="100%" y2="0%">
    <stop offset="0%">
      <animate attributeName="stop-color"
               values="#e63946;#457b9d;#2a9d8f;#e63946"
               dur="4s" repeatCount="indefinite" />
    </stop>
    <stop offset="100%">
      <animate attributeName="stop-color"
               values="#457b9d;#2a9d8f;#e63946;#457b9d"
               dur="4s" repeatCount="indefinite" />
    </stop>
  </linearGradient>
</defs>
<rect width="200" height="100" fill="url(#shift)" rx="8" />
```

### Breathing / Pulsing Glow

```svg
<circle cx="100" cy="100" r="30" fill="#e63946">
  <animate attributeName="r" values="30;35;30" dur="2s"
           calcMode="spline" keySplines="0.4 0 0.6 1;0.4 0 0.6 1"
           repeatCount="indefinite" />
  <animate attributeName="opacity" values="1;0.6;1" dur="2s"
           calcMode="spline" keySplines="0.4 0 0.6 1;0.4 0 0.6 1"
           repeatCount="indefinite" />
</circle>
```

### Wave / Liquid Effect

```svg
<path fill="#457b9d" opacity="0.7">
  <animate attributeName="d" dur="5s" repeatCount="indefinite"
    values="M 0,40 C 30,35 70,45 100,40 L 100,100 L 0,100 Z;
            M 0,40 C 30,50 70,30 100,40 L 100,100 L 0,100 Z;
            M 0,40 C 30,35 70,45 100,40 L 100,100 L 0,100 Z"
    calcMode="spline" keySplines="0.4 0 0.6 1;0.4 0 0.6 1" />
</path>
```

---

## Best Practices

1. **Always define a `viewBox`** — this is the real canvas. For responsive SVGs, prefer letting the container size it. For print boards / posters, it is acceptable to set physical `width` / `height` **in addition to** `viewBox`.

2. **`<defs>` for reusable definitions** — gradients, filters, masks, clipPaths, and reusable shapes belong in `<defs>`.

3. **Prefer SMIL for self-contained SVGs** (icons, logos loaded via `<img>`) — CSS/JS won't work there. Use CSS animations when the SVG is inlined and you want to coordinate with the rest of the page.

4. **Shape morphing requires matching commands** — same number of path commands, same types, same order. If shapes differ, add invisible intermediate points to equalize.

5. **`stroke-linecap="round"`** makes line animations look polished.

6. **`fill="freeze"`** in SMIL keeps the final animation state. Without it, the element snaps back.

7. **`transform-origin: center`** in CSS — SVG transforms default to the origin (0,0), not the element center. Always set this explicitly.

8. **Use `getTotalLength()`** in JS to get exact path lengths for stroke animations instead of guessing.

9. **Layer animations with `<g>` groups** — animate the group transform separately from individual element properties for complex choreography.

10. **Performance:** SVG animations are GPU-composited when animating `transform` and `opacity`. Animating `d`, `points`, or layout attributes triggers repaints — use sparingly on complex SVGs.

11. **`will-change: transform`** on animated SVG elements helps the browser optimize compositing.

12. **Accessibility:** Add `role="img"` and `<title>` / `<desc>` elements. Use `prefers-reduced-motion` media query to disable animations for users who request it:

```css
@media (prefers-reduced-motion: reduce) {
  svg * {
    animation: none !important;
    transition: none !important;
  }
}
```

13. **Static layout work needs raster preview checks** — after important edits, export the SVG to PNG and inspect the rendered image directly. Do not trust coordinates alone.

14. **SVG text does not auto-wrap like HTML** — manually break long copy into multiple `<text>` or `<tspan>` lines, especially for CJK copy and card-based layouts.

15. **Protect safe areas in cards and panels** — keep visible inner padding and leave extra space below the last line; “barely fits” often fails in another renderer or font environment.

16. **Optimize content before shrinking typography** — shorten copy, split lines, or resize the container before aggressively reducing `font-size`.

17. **For large boards, design by reading path** — title/value first, then method, then evidence, then conclusion. Equal block sizes do not guarantee readable information hierarchy.

18. **Render-check-edit is the default loop** — modify one issue class at a time, re-render, and verify before moving to the next fix. This is especially important for exhibition boards, infographics, and dense SVG layouts.
