# Test fonts

Fonts for the cases of system fonts and color emoji: read by the suites, never compiled into a library
and never shipped, so their licences sit beside them here and not in `THIRD-PARTY-NOTICES.txt`. Each is a subset made
with fontTools 4.66.1 by `make_fonts.sh`, which holds the exact commands:

```
python3 -m venv <venv> && <venv>/bin/python -I -m pip install fonttools==4.66.1
tests/fonts/make_fonts.sh <venv>/bin/python <downloads> tests/fonts
```

Made twice from the same sources, every file came out byte for byte the same.

| file | bytes | made from | licence |
| --- | --- | --- | --- |
| `NotoSansJP-Subset.otf` | 9652 | Noto Sans JP Regular, CFF | `OFL-NotoSansCJK.txt` |
| `NotoSansSC-Subset.otf` | 9720 | Noto Sans SC Regular, CFF | `OFL-NotoSansCJK.txt` |
| `NotoColorEmoji-Subset.ttf` | 98372 | Noto Color Emoji, CBDT/CBLC at 109 ppem, its `ccmp` | `OFL-NotoColorEmoji.txt` |
| `BungeeColor-Subset.ttf` | 3668 | Bungee Color Regular, COLR v0 and CPAL over `glyf` | `OFL-BungeeColor.txt` |
| `Builtin-Collection.ttc` | 37372 | Inter and JetBrains Mono NL, as `thirdparty/fonts` holds them | `OFL-Inter.txt`, `OFL-JetBrainsMono.txt` |

## Sources

| source | URL | SHA-256 |
| --- | --- | --- |
| `NotoSansJP-Regular.otf` | https://github.com/notofonts/noto-cjk/raw/Sans2.004/Sans/SubsetOTF/JP/NotoSansJP-Regular.otf | `dff723ba59d57d136764a04b9b2d03205544f7cd785a711442d6d2d085ac5073` |
| `NotoSansSC-Regular.otf` | https://github.com/notofonts/noto-cjk/raw/Sans2.004/Sans/SubsetOTF/SC/NotoSansSC-Regular.otf | `faa6c9df652116dde789d351359f3d7e5d2285a2b2a1f04a2d7244df706d5ea9` |
| `NotoColorEmoji.ttf` (2.051) | https://github.com/googlefonts/noto-emoji/raw/v2.051/fonts/NotoColorEmoji.ttf | `72a635cb3d2f3524c51620cdde406b217204e8a6a06c6a096ff8ed4b5fd6e27b` |
| `BungeeColor-Regular.ttf` | https://raw.githubusercontent.com/google/fonts/e9ba362c89bceb147d5ea616ecd5ff10094f3b39/ofl/bungeecolor/BungeeColor-Regular.ttf | `cf21a786e54f43694f4edbb51a38f81331a4c3414217c524c8cb2d091aa7fd63` |
| Inter, JetBrains Mono | `thirdparty/fonts/font_inter_regular.hpp`, `font_jetbrains_mono_regular.hpp`, unpacked by `unpack_builtin.py` (its Adler-32 checked) | - |

The licences: `noto-cjk` at Sans2.004 `LICENSE` and `noto-emoji` at v2.051 `fonts/LICENSE` (the same OFL text, no
Reserved Font Name), Bungee Color's `OFL.txt` beside it in google/fonts (no Reserved Font Name), Inter's and JetBrains
Mono's as `thirdparty/fonts` has them.

## What each holds, and why

- **Noto Sans JP and SC**: 直 骨 今 写 化 角 字 文 言 語 漢, whose JP and SC forms differ (a case tells the faces apart
  by them); 永 and 体, alike in both; あ-お, ア-オ, 、。「」, Ａ (full width), ○ and ① (East Asian Ambiguous), and the
  space. **龍 (U+9F8D) is left out on purpose**: both sources have it, so a case that asks for it draws the box.
- **Noto Color Emoji**: 😀; the family 👨‍👩‍👧‍👦 (its four members and ZWJ); 👋🏽 (the wave and a skin tone); 🇯🇵 (J and
  P); the keycap 1️⃣ (the font maps no U+FE0F - its ligature is `1` + U+20E3); England's tag flag (🏴, the tags g b e n
  and the cancel tag); ☺ U+263A, for ☺ alone and ☺️; ❤ U+2764, text by default. `ccmp` is kept: the ligatures among
  these (lookup type 4) and the contextual lookups (types 1, 2, 5, 6). **😃 (U+1F603) is left out on purpose.**
- **Bungee Color**: P Y C O A B with their color layers and the nine palettes.
- **The collection**: two faces, each cut to printable ASCII and U+2192 with its kerning, sharing what tables they can.
  Karla is not in it: its copyright reserves the names "Karla" and "Karla Tamil", and a subset is a modified version,
  which the OFL forbids to carry a reserved name.
