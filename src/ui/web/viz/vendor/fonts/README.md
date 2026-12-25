# VJVision visual fonts

## Song information (2026-12-25 final font combo)

`--font-song: "Chakra Petch", "Glow Sans SC Normal", sans-serif`

- **Chakra Petch** (Regular 400 / Medium 500 / SemiBold 600 / Bold 700) — Latin letters, digits, ASCII punctuation. `OFL-ChakraPetch.txt` (SIL OFL 1.1, Copyright 2018 The Chakra Petch Project Authors). 773 glyphs.
- **Glow Sans SC Normal / 未来荧黑 常规** (Regular 400 / Medium 500 / Bold 700) — Chinese / Japanese (incl. kana) and other CJK. 32,094 glyphs; zero missing glyphs on the six Japanese test titles. `OFL-GlowSans.txt` is included exactly as supplied in the font pack; its actual text is **MIT License, Copyright © 2020 Celestial Phineas** (not OFL 1.1). MIT permits bundling/redistribution with the notice retained.
- Song-info weights: `.title` = 700, `.artist` = 500, `.album` = 400. Both families are downloaded nowhere at runtime; all embedded via qrc.

## Decorative fonts (unchanged)

- **Rajdhani** (Medium / SemiBold / Bold) — OFL 1.1, `Rajdhani-OFL.txt`. Mode names, `VJ` mark, Latin decorative labels.
- **ZCOOL KuHei / 站酷酷黑** — free-for-commercial-use Chinese display face; `ZCOOL-KuHei-LICENSE.txt`. Still bundled for decorative `--font-display`; **not used for song information**.
- Body/Chinese UI labels: Microsoft YaHei UI (system); `STANDBY`: Bahnschrift SemiCondensed 800 (system); mono/HUD/chrome: Cascadia Mono (system); LCD digits: Tongli (bundled in `vendor/tongli`).

## Removed

- Noto Sans SC Regular/Medium/Bold + license were only referenced by the song-info stack in `viz.css`; removed from `vendor/fonts` and `web.qrc` to save package size. (The console's `styles.css` still names the system font "Noto Sans SC" in `--font-body`; that is not this bundled file and was left unchanged.)
