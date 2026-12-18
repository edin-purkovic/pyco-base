# fonts

The built-in fonts (`text::font_t`, which `ui::font_t` is), compressed into C arrays with
imgui's `binary_to_compressed_c -u8`. `pyco_base/src/fonts.cpp` is the only place that includes them.

| file | face | licence |
|------|------|---------|
| `font_inter_regular.hpp` | Inter Regular, 18pt optical size (Rasmus Andersson / The Inter Project Authors) | SIL Open Font License 1.1 (`OFL-Inter.txt`) |
| `font_jetbrains_mono_regular.hpp` | JetBrains Mono Regular, no-ligature cut (The JetBrains Mono Project Authors) | SIL Open Font License 1.1 (`OFL-JetBrainsMono.txt`) |
| `font_karla_regular.hpp` | Karla Regular 1.000 (Jonathan Pinhorn), the original file as imgui shipped it | SIL Open Font License 1.1 (`OFL-Karla.txt`), Reserved Font Names "Karla" and "Karla Tamil" |

The text module (`pyco_base/src/text/face.cpp`) decompresses them on first use and parses them
with `thirdparty/stb/stb_truetype.h`.

Three faces, one job each: Inter for UI, JetBrains Mono for code and columns of numbers, and
Karla as a second sans (and the narrow face `set_fallback` is tested against - its glyph set
has no U+2192 where Inter's does). Inter and JetBrains Mono declare no Reserved Font Name, so a
subset of either may keep its name. Karla declares two, so it is vendored byte for byte - the
array decompresses to the original file, its Adler-32 checked - and a subset or any other
change of it would have to be renamed.

No other face is shipped. imgui's sample set (Roboto Medium, Droid Sans, Cousine) was nothing the
library or the examples chose, and a bitmap face such as ProggyClean is a look an app chooses,
not one a UI library should ship. `face_options_t::pixel_font` stays, because an app that has
such a face still needs the phase and pen rules it asks for.

Two things decide which cut of a font to vendor:

- **Static instances only.** stb_truetype has no variable-axis support, so a
  `*-VariableFont*.ttf` is not usable - Inter comes from its `static/` directory. The 18pt
  optical size is the one drawn for small text, which is what UI runs at.
- **No ligatures in the code face.** Code and columns of numbers draw each character as itself,
  so JetBrains Mono is the `NL` (no-ligature) cut: identical on screen otherwise, and 65 KB
  smaller than the ligature build.

To regenerate: `binary_to_compressed_c -u8 <font>.ttf <Name> > font_<name>.hpp`.
`binary_to_compressed_c.cpp` beside these headers is Dear ImGui's tool, kept here when imgui
itself was removed: it produced every array in this directory and is the only thing that can
produce another, so vendoring it is what keeps the format readable. It is not part of the
build - compile it by hand: `c++ -O2 -o binary_to_compressed_c binary_to_compressed_c.cpp`.
MIT, like the rest of imgui: its licence is `LICENSE-imgui.txt` beside it. A binary carries none of it.

Distributing a binary that links pyco base means shipping these licences with it - see
`THIRD-PARTY-NOTICES.txt` at the repository root.
