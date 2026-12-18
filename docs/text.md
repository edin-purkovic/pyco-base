# text

`namespace pyco::text`: everything from a font file to a laid-out line.
Faces parsed by stb_truetype and rasterised by `shapes`, a glyph atlas the renderers sample,
one shaping function, measurement, line breaking with the Unicode boundary rules an editor
needs, and hit testing between points and text positions. Usable
without `ui` (a game drawing its own text) and without `graphics` (the software path). The
`ui` core's text leaves, `add_text` and `add_icon` are built on it and on nothing else.

## The context

`create(description_t { allocator, atlas_page_size (0 -> 1024), atlas_page_maximum (0 -> 8) })`
makes a context, `destroy` frees it. A text context is **per device, not per window**: several
ui contexts share its faces, metrics and atlas pages (`ui::description_t::text` names
one; a ui context made without one keeps a private context). It owns no GPU objects: pages
are CPU R8 bitmaps with a version counter, and every consumer keeps its own mirrors and
re-uploads a page whose version moved.

Sizes are **pixels** throughout - a ui context multiplies its points by its scale before it
gets here - and a size is the **em**: `pixel_size` 16 draws a 16-pixel em, the way every OS and
CSS measure a font - never the line height, and never a bitmap font's own "size", which is
usually its line and not its em.

## Faces

```cpp
face_t load_face(context, bytes, size, face_options_t { pixel_font, collection_index } = {}); // a TrueType / OpenType file or a face of a collection; the bytes must outlive the face
face_t builtin_face(context, font_t);                                       // inter, jetbrains_mono, karla - decompressed on first use
face_t system_face(context, postscript_name);                               // a face the system has installed ("Menlo-Regular"), read through its text system
void set_languages(context, languages);                                      // the system cascade's languages ("ja,en"; null: the person's own)
face_t oblique_face(context, source, slant);                                 // a synthesised oblique of another face: the same outlines sheared
face_t emboldened_face(context, source, weight);                            // a synthesised bold: the same outlines dilated; unlike the shear it changes advances
bool is_valid(context, face); bool pixel_font(context, face);
void set_fallback(context, face, fallback);                                 // a glyph missing in `face` is looked up down the chain
bool face_draws(context, face, codepoint);                                  // whether text in `face` draws it, by the shaper's own choice
face_metrics_t metrics(context, face, pixel_size);                          // ascent, descent (positive, below), line_gap, cap_height, x_height, underline_position / thickness, monospace, advance
```

**A face is loaded whole or not at all**. Every table a face is published with - its cmap and its blocks'
flags, its advances and ink, its kerning subtables, a system face's identity and sbix index - is had before its handle
is taken from the pool, so a refused room publishes nothing: the load answers `{}`, says so, and moves the context's
count of refusals (which a ui frame reads before it writes geometry back). A built-in face refused its bytes is asked
again on its next use. The caches - kerning pairs, sequences - keep nothing on a refusal and answer all the same. A
glyph's outline asks stb's vertices of the context's allocator, the size of each block carried in a header in front of
it, since stb frees with no size: a glyph with ink whose outline came back empty is a refused outline, not drawn this
frame, never a space. A CFF face keeps the process's allocator for stb, whose CFF path writes through its block
unasked. The cascade's refusal is the box for that one ask, kept for no one: a codepoint whose lookup
or whose face's load was refused is asked again, while a pool with no room keeps its said-once `CASCADE_NONE`.

The built-in fonts are compressed inside the library (`thirdparty/fonts`): Inter for UI,
JetBrains Mono for code, Karla as a second sans. A **pixel font** - a bitmap face drawn for one
size on the pixel grid - is loaded with `face_options_t::pixel_font` and is rasterised at one
sub-pixel phase on integer pens, because phases would blur exactly the face drawn for the grid.
None of the built-ins is one; an app that has such a face says so when it loads it.
A **collection** (`.ttc`, `.otc`) holds several faces: `face_options_t::collection_index` names
one, from 0, and one past the last is refused in words; a single face is a collection of one.

**A font file's cmap and metrics are read by pyco base itself** (`text/tables.cpp`):
the table directory, the cmap (formats 0, 4, 6 and 12 of its Unicode subtables, the full
repertoire's chosen over the BMP's), hhea, hmtx, maxp and the name table, for every file face.
stb_truetype is asked only what needs outlines - a glyph's shape and whether it has ink, and the
old `kern` table - so it opens only a file with them (`glyf` and `loca`, or `CFF`). A file of
**bitmaps alone**, as Noto Color Emoji is (`CBDT`/`CBLC`), loads all the same, with no outline:
its glyphs are its color table's, and a glyph it has no bitmap for draws the box - the style's
own `.notdef` at the style's size. A file with **`sbix`** is refused in words: sbix is drawn by the
system alone, and on macOS its one font, Apple Color Emoji, is a system face CoreText draws (read
as a file, its `glyf` glyphs are empty, and an emoji would be found and draw nothing). A file with
neither outlines nor bitmaps is refused. A suite case holds every reader to stb's own answers over
every codepoint of the first three planes and every glyph of every vendored font.

### System faces

`system_face(context, postscript_name)` loads a face the system has installed, by its PostScript
name. Its cmap, advances and metrics are the system's text system's answers -
CoreText on macOS, which reads what a font file parser here cannot, such as PingFang's `hvgl`
outlines - and **its outlines are filled by pyco base**, through `shapes`, exactly as a loaded
face's are: CoreText hands over a glyph's path (`CTFontCreatePathForGlyph`), in font units, and
from there the scale, the phase, the slant and the atlas are the module's own. So a system glyph
beside an app's comes from the same rasteriser, and an oblique or a bold of a system face is
derived as of any face. Menlo through CoreText and Menlo's file through stb fill the same pixels
(a quadratic's points arrive by two roads, CoreText's doubles and stb's integers, and land within
a few levels at an edge). Two things differ from a native Mac app's text at 18 px and below:
CoreText's own text renderer snaps vertical metrics to whole pixels there, and pyco base draws
every face's exact outline.

A name the system has no face of is refused in words - CoreText answers any name with *some*
face, so the answer's name is compared with the one asked. A system face's kerning is its GPOS
pairs, read as a loaded face's are (no `kern` table, no AAT `kerx`). A color face (Apple Color
Emoji) loads and draws nothing until color glyphs are drawn. A system face by
its name is macOS's alone; elsewhere the cascade below loads the system's faces as files.
CoreText's font objects are immutable and safe from any thread, so a system face is shaped and
measured from the workers as any face is.

### The system's cascade

**What the system shows, pyco base shows**: a codepoint that neither the style's
face nor its fallback chain has is drawn from the face the system shows it in. The system's text
system is asked - CoreText's cascade list on macOS, fontconfig's sorted list on Linux (Chromium's
shape), DirectWrite's system fallback on Windows; the Linux and Windows halves are written and not
yet built - and the answer's face is loaded once, found again by its PostScript name (or its file
and face). It is on by default; `description_t::no_system_fallback` turns it off, and a golden page
turns it off, since this machine's fonts are not tomorrow's.

- **Per base face.** The question is asked of the style's face's root: a system face is its own
  base; an app's file face stands in as the system's UI font, or its fixed-pitch font when the face
  is monospaced. The base changes the answer - Hebrew is SF Hebrew under the one and Courier New
  under the other.
- **Under the languages.** `description_t::languages` (BCP 47, comma-separated; null: the person's
  own - macOS's preferred languages, LANGUAGE / LC_ALL / LC_MESSAGES / LANG on Linux, Windows'
  preferred UI languages) picks a Han character's form: `ja` draws 直 from Hiragino, `zh-Hans`
  from PingFang SC. `set_languages(context, languages)` replaces them, with `set_fallback`'s
  contract - before text is shaped on other threads - and lets go of what the cascade answered,
  keeping the faces it loaded. A refused room keeps the languages before, and their answers.
- **Real weights first.** A bold or an oblique style asks at its own weight and slant, so a bold
  line's 直 is the system's own bold (PingFang is variable from 100 to 600, and the answer's
  instance is the one drawn). `emboldened_face` or `oblique_face` is applied to the answer only
  where its traits fall short: Thai under a monospaced bold has no bold face, and is synthesised.
- **Cached, read lock-free, per base face.** Each base face - the style's face itself, a bold or an
  oblique of a face included, so two bolds at two weights are answered each at its own - keeps its
  answers by presentation, plane, block and codepoint, every level allocated on its first miss and
  published by its flag, so a base that misses only in the BMP holds one plane, and a worker
  shaping a line asks nothing under the mutex twice.
- **No answer is the box.** An unassigned codepoint (LastResort, on macOS) loads nothing. Past
  `MAXIMUM_FACES` the cascade's face cannot be loaded: the codepoint draws the box and the log
  says so once. An app's face is never evicted for a system one.

### The synthesised oblique

None of the three built-in faces has an italic cut, and an app that wants one for a marker - a
provisional tab, a comment, an aside - would otherwise have to ship a second font file.
`oblique_face(context, source, slant)` answers with a **face of its own whose outlines lean**:
`slant` is the tangent of the angle the stems lean by, so 0.2 is the ~11 degrees a synthesised
italic leans everywhere, and a negative one leans the other way. A style names it like any other
face.

What makes it cheap is that it is a second *face* and not a mode: **nothing else in the module
knows about it.** Shaping, measurement, line breaking, the atlas key, the ui's styles and both
renderers are untouched, because a horizontal shear changes no advance - an oblique run is the
width of the upright one and breaks in the same places - and a leaning glyph is simply a glyph
that caches under a different face. The shear itself is two things in `face.cpp`: the outline's
points are sheared in font units, where the baseline is y = 0 by definition, and the bitmap box is
the **outline's own bounds** (`shapes::bounds`, curve extrema solved) rather than the glyph's
declared bounding box. The box had to change because the sheared image of a bounding box is a
parallelogram, and the box around *that* is slack wherever the extreme x and the extreme y are
reached at different points - six blank columns beside an `A` at 40 px, measured. For an upright
face the outline's bounds and the declared box are the same answer, which is why nothing moved.

What it **borrows** is everything about glyph identity: the bytes, the parse, the cmap and the
kerning are the source's, so what an oblique costs is its own atlas entries and the advance table
of each size it is used at. The rule that keeps that safe is worth stating, because it is the one
thing a second face could get wrong: *a fixed allocation may be shared by pointer, and a table
that grows has exactly one owner.* The cmap is fixed at load, so two faces writing it under the
one mutex is no different from two threads writing it; the kerning cache grows, so an oblique asks
the **source** for every pair rather than keeping a map of its own that a rehash could leave the
source holding a freed pointer to. The source must outlive the oblique, which it does - a face
lives as long as its context.

Three rules an app meets. The same source and the same slant answer with the **same face**, so a
caller may ask every frame, which is what an app whose italic follows the theme's font has to do.
A **fallback is not inherited**: an oblique starts with none, as a freshly loaded face does,
because the source's chain would put upright glyphs in the middle of a leaning word - point it at
an oblique of the fallback instead. And a **pixel font has no oblique** (it is drawn for the grid,
which is precisely what a shear ruins), nor has an oblique one: derive from the upright face and
say the slant you want. A synthesised oblique is a slanted roman and not an italic, which has
letterforms of its own - for a marker it is what every browser falls back to, and for body prose a
real italic file through `load_face` is the better answer and needs nothing from here.

### The synthesised bold

The same idea for weight, and for the same reason: none of the three built-in faces has a bold cut,
and a spreadsheet needs one in every header row. `emboldened_face(context, source, weight)` answers
with a face whose outlines are **dilated** - `weight` is the dilation in fractions of the em, so
0.02 is roughly what a browser applies for a synthetic bold and the number means the same thing at
every size. The drawing is a fill and a stroke of one outline composited with `max()`, which is
what `shapes` does for every path anyway, and it is why the stroke is round-capped and round-joined:
the growth is then exactly half the width in every direction, and the bitmap box is widened by that
much or the weight is shaved off all four sides.

It borrows what the oblique borrows and for the same reasons, and it differs in **the one way that
matters: a dilation changes advances.** A shear moves no point along the baseline, so an oblique can
take the source's numbers outright; every glyph of a bold is wider by about the dilation, so an
emboldened face owns an advance table per size with the dilation in it. A bold run is therefore
wider than the regular one and breaks in different places - which is what bold *is*, and it is why
nothing above the rasteriser has to know a face is bold. Two consequences worth stating. A glyph
with **no outline is not dilated**: there is no ink in a space to thicken, and widening it would put
the weight between the words instead of in them. And `metrics` carries the dilation too, because it
is the **second door onto how wide a glyph is** - a monospace bold's cell is dilated, and a code
editor does its column arithmetic from there rather than from the glyphs' advances.

There is one canonical face per (source, weight, slant), which is an **ordering rule**: emboldening
an oblique is refused, and `oblique_face(emboldened_face(f, w), s)` is the way to a bold italic.
Both orders would draw the same glyphs, which is exactly the problem - two handles for one drawing,
each caching its own atlas entries and its own tables. That a face can now be derived **twice** is
also why the kerning lookup walks to the **root** of the chain rather than hopping once: one hop
from a bold italic lands on the bold face in the middle, whose GPOS subtable list is the empty one
every derived face carries, so the pair falls back to a `kern` table a modern font does not have and
the kerning quietly vanishes. As with the oblique, the same source and weight answer with the same
face, a fallback is not inherited, and a pixel font has no bold. A real bold cut through `load_face`
is the better answer for a shipping application and needs nothing from here; this exists so the
library's own default face can draw a bold header without the app shipping a font.

Kerning comes from the face's **GPOS pair adjustment** lookups (formats 1 and 2, found behind
the extension lookups modern fonts wrap them in - stb_truetype does not follow those, which is
why Inter's `AV` came back unkerned through it) with stb's `kern`-table reader as the fallback
for faces without GPOS. It is **opt-in** through `text_style_t::kerning`: pairs are looked up
through a per-face cache under the context's mutex, and a UI label rarely needs it.

## Codepoints

UTF-8 everywhere. `decode(text, offset, &codepoint)` returns the offset after the sequence;
an invalid one - an overlong form, a surrogate, a value past U+10FFFF, a truncated or a stray
continuation byte - decodes to `REPLACEMENT_CHARACTER` and consumes one byte, so a broken file
still shows something at every position. `encode(codepoint, buffer)` writes the bytes back.

### A letter and its capital

```cpp
character_class_t character_class(codepoint); // { kind: other, letter, digit; letter_case: none, lowercase, uppercase }
uint32_t simple_uppercase(codepoint);         // its Simple_Uppercase_Mapping, or itself
bool face_draws(context, face, codepoint);    // whether text in `face` draws it, by the shaper's own choice
```

What an app asks to take a name's initials in any alphabet - "Šuma" is ŠU, "Проект" ПР - with no copy of Unicode's
data of its own. **The class and the capital** come from Unicode 16.0.0's UnicodeData.txt, generated by
`tools/unicode/generate_tables.py` beside the other tables:

- a letter is General_Category L*;
- its case is Lu (uppercase) or Ll (lowercase), and Lt, Lm and Lo have none (CJK, Hangul, Arabic, Devanagari);
- a digit is Nd, a decimal digit in any script;
- the capital is the simple mapping, one code point to one, with no locale (i is I, never İ) and no expansion (ß stays
  ß). A titlecase letter has no case of its own and still maps (ǅ to Ǆ). Georgian's Mkhedruli is lowercase and maps to
  Mtavruli (ა to Ა).

A surrogate, a value past U+10FFFF and anything unassigned are neither letter nor digit and map to themselves, by the
tables alone. Both are pure: no context, any thread.

### A code point's general category

```cpp
general_category_t general_category(codepoint); // unassigned, uppercase_letter, ..., other_punctuation, ..., private_use
```

What a reader asks when the kinds above say too little: CommonMark's emphasis is decided by whether the code points
beside a `*` are Unicode punctuation (P* and S*) or whitespace (Zs), an identifier's rule (UAX #31) asks for its marks
(Mn, Mc) and connectors (Pc). Every one of Unicode's 30 General_Category values is an enumerator, in Unicode's long
names lowercased (`spacing_mark` is Mc, `private_use` Co) and in its order. `unassigned` is 0 and is Cn: what Unicode has
not assigned, its noncharacters, and any value past U+10FFFF. A surrogate code point is `surrogate`, as Unicode lists it.

**Nothing of any one reader's grouping is in the enum.** A reader groups the categories itself, in a `switch` with no
`default`, so the compiler names every category it has not placed.

It comes from the same UnicodeData.txt, as one table of 3368 runs, searched by bisection. `character_class` is derived
from it: L* is a letter (Lu and Ll cased), Nd a digit, every other category neither. It answers exactly as it did when
its table held the letters and digits alone (`text_character_class_unchanged` holds it to that table, kept, over every
code point).

**Whether a face draws a code point** is the shaper's own choice, not a copy of it. `face_draws` asks what the shaper
asks for a run of that one code point: whether it draws nothing (a control, a line break, a zero width space), then
its presentation, then the glyph from the face, its fallback chain and the system's cascade. So it is true for what
the cascade would find, unless the context has `no_system_fallback`. A run of the code point has a glyph exactly where
it says true (`text_face_draws`).

### A text's case fold

```cpp
uint32_t case_fold(codepoint, folded[MAXIMUM_CASE_FOLD_CODEPOINTS]); // 1 to 3 code points: its fold, or itself
int32_t case_fold_compare(string_t first, string_t second);        // <0, 0, >0 by the folds; 0 = fold equal
```

What a text is compared by when case must not matter, as CommonMark matches a link's label to its definition. **The
fold** is Unicode 16.0.0's CaseFolding.txt, generated beside the other tables: its full folding, the C rows (one code
point to one) and the F rows (one to two or three), never the S rows (the simple fold, where F differs) or the T rows
(Turkic, a locale's). So:
- `ß` and `ẞ` fold to "ss", and "Straße" is "STRASSE" (the simple fold would keep `ß`, and `[ẞ]` would not find `[SS]`);
- `Σ`, `σ` and `ς` fold to `σ`;
- Cherokee folds to its capitals (`ꭰ` to `Ꭰ`), the Kelvin sign to `k`, the long `ſ` to `s`;
- `I` folds to `i` and `İ` to `i` and U+0307; `ı` has no fold.

A fold is not a lowercase, and not `simple_uppercase` turned around: the tables share nothing but their generator.

**The comparison** reads each text within its length, folding as it goes, and allocates nothing. It orders two texts
code point by folded code point, the one that runs out first the lesser, so its 0 is exactly "fold equal" and it is a
strict weak ordering: a list sorted by it is searched by bisection (a document with many references and many
definitions finds each in logarithmic time). A byte that begins no well-formed sequence is compared as itself, a unit
above every code point ordered by the byte. So two malformed texts are equal only byte for byte there, and a stray byte
is never equal to U+FFFD written out. Whitespace is compared as it is: CommonMark's collapsing of a label's runs of
whitespace and its trim are the parser's, done before it compares.

## Shaping

```cpp
struct text_style_t { face_t face; float32_t pixel_size; bool kerning; bool grid; float32_t letter_spacing; float32_t tab_width; };  // tab_width in spaces (on the grid, cells), 0 -> 4
struct glyph_t { uint32_t glyph, cluster; float32_t advance, pixel_size; vector2_t offset; face_t face, style_face; };  // 40 bytes
run_t shape(context, style, text, allocator);  // one run, no line breaks; free_run gives the glyphs back
```

**Shaping is one function.** The built-in shaper does cmap lookup, pair kerning when asked
and face fallback, one glyph per codepoint: a control character (a newline, a carriage
return, a soft hyphen) is a zero-advance glyph that draws nothing, a tab advances to the next
multiple of `tab_width` space advances **measured from the start of its own line** - a tab stop
is a column, so the pen the stops are counted from restarts at every newline - and clusters and
glyphs stay one to one. Complex
scripts, ligatures and bidirectional text are not built; the API carries clusters so a
shaping library could replace this one function. A glyph records the face that supplies its
outline (`face`: the style's, or a fallback), the face of the style it was shaped under
(`style_face`) and the size it was shaped at, so a paragraph of mixed spans and a renderer both
read everything they need from the glyph: the outline from `face`, the line's height and its
decoration (a line's underline is its first glyph's style's) from `style_face`.

**Emoji sequences and presentation**. A cluster of several codepoints - a ZWJ
family, a skin tone, a flag of two regional indicators, a keycap, a tag flag, a base and its VS16 -
is drawn as the one glyph its face makes of it, **and the glyphs stay one to one**: the sequence's
glyph on its first codepoint, every other codepoint of it a glyph that draws nothing at no advance,
so carets, hit testing, line breaking and the editor's caches work as they always have. A font
file's sequences are its GSUB ligatures (lookup type 4, and type 7 around it, under `ccmp`, `liga`
and `rlig`), read by pyco base; a system face's are the system's (Apple's are in AAT `morx`), shaped
by CoreText, its answers kept in a table of `SEQUENCE_CACHE_CAPACITY` cleared whole when full or when
the languages change. Before matching, a joiner, selector or tag character the face does not map is
removed (Noto maps no VS16, so its keycap is `1` + U+20E3); a cluster no face makes one glyph of draws
as its parts. Only a cluster that asks for an emoji, or whose face is a color face, is matched, so a
text face's own `ccmp` and `liga` are not applied: text shaping is what it was, and a text face's
ligatures wait for a full shaper. **Presentation**: a VS16 asks for an emoji, a VS15 for text;
without either, a codepoint that is Emoji_Presentation is an emoji and one that is only
Extended_Pictographic (☺, ❤) is text (Unicode 16.0.0's tables, `unicode_tables.h`, generated by
`tools/unicode/`). The chain is walked first for a face of that kind - a color face for an emoji,
any other for text - then the system is asked under it (text walks the system's cascade list past
its color faces, since CoreText answers a VS15 with its color face); **text presentation is a
preference**: where no text face has the codepoint, its color glyph draws rather than the box, as
Blink and CoreText do. VS15 and VS16, and the tag characters, never draw as glyphs of their own. The
grapheme walk's GB11 is finished: a ZWJ joins the next pictograph only after a pictograph and its
Extend, as UAX #29's own emoji rows check.

## Measurement and lines

```cpp
enum class wrap_t { none, word, character, word_then_character };
enum class truncate_t { none, end, middle };
enum class align_t { left, center, right };
struct layout_options_t { wrap_t wrap; truncate_t truncate; float32_t width; bool constrained; align_t align; const span_t *spans; uint32_t span_count; uint32_t maximum_lines; float32_t line_height; };
paragraph_t layout(context, style, text, options, allocator);   // lines and glyphs; free_paragraph gives them back
vector2_t measure(context, style, text, line_height = 0);       // layout's `size` with no options but the line height: the widest line (each line's trailing spaces hang) and the lines' heights
float32_t minimum_width(context, style, text);                  // the widest unbreakable piece, word pieces: a solver's shrink floor under `word`
vector2_t line_position(paragraph, line);                       // a line's top-left inside the paragraph: its alignment offset and its glyph box's top
```

**A text not laid out is `{}`, and said**. `layout` answers `{}` - its `lines` null - for an invalid context,
a style with no face or size, or a refused room: the glyphs and lines it allocates, and the scratch it classifies and
truncates in. It writes only into what it allocated, so a refusal frees that and nothing else has to be put back. A
laid-out paragraph always has a line - an empty text's is one empty line - so `.lines` is the question, and every reader
takes `{}` as a paragraph of nothing. `shape` answers `{}` the same way, `minimum_width` 0. `measure` shapes a text of up
to `MEASURE_STACK_GLYPHS` code points into an array on the stack, by the same shaper, so a label, a digit or a tick is
measured with nothing to refuse; a longer one's refused room is `{0, 0}`, which no text measures to. Each refusal also
moves the context's count of refusals, read by the ui so a frame that met one writes no solved geometry back (ui.md).

`width` is the pixels the lines fit in, 0 for unconstrained (no wrapping, no truncation).

**A width of 0 is two things, and the writer says which.** With nothing said it is "no width at
all", which is what `{}` has to mean. A caller whose width is *computed* - a solved box, a
column less its padding - means something else when its room runs out, and says so with
`constrained`: the lines are held to `width` even where it is 0. Then 0 is the limit of small
widths and nothing of its own: a wrapping paragraph breaks as it does at one pixel - a piece a
line under `word`, a grapheme a line under the two that break inside a token - and a truncating
line draws nothing (below). A negative width under it is 0. Read as "no width", a label squeezed
to exactly no room was laid out whole across its neighbours; the ui's solver, the data grid's
cells, a chart's legend, the code editor's gutter lanes and the two editors' own wrap widths - a
text area's and the code view's - all say it now, and a caller that says nothing gets what it
always got.

**Break opportunities** follow UAX #14 in the subset a tool needs: after spaces and tabs;
after hyphens and dashes, but not before a digit (`-5` stays whole while `well-known`
splits); around CJK ideographs and kana; never inside a number with its punctuation
(`3.14`, `1,000`); never before closing punctuation, never after opening; never next to a
no-break space or a word joiner; never between a base and its combining mark. `word` overflows
a token wider than the width, `character` breaks between graphemes, `word_then_character`
breaks inside a token only when it is wider than the width. A newline ends a line (`\r\n`
counts once) and a text ending in one has an empty last line. Trailing spaces hang past a
wrapped line's end: a line's `width` excludes them, its byte and glyph ranges include them.
Hanging is a **line's** rule. Text that is not being broken into lines is measured by how far
it draws, spaces and all - a ui text leaf that does not wrap is one inline box in a row, and a
box narrower than its own text puts the element beside it underneath the space between them.
**A line is as tall as the styles on it, never as the faces that supplied its glyphs**.
Each line carries the tallest ascent and the tallest descent of the styles its
glyphs were shaped under - a glyph's `style_face` at its `pixel_size` - so a span of a larger
size grows its line, and a glyph a fallback chain or the system's cascade brought onto it does
not: it is drawn at the style's size on the line's baseline, and its ink past the line is drawn,
neither clipped nor grown into (a ui container's own clip still clips it, as it clips any
child). An empty line is the base style's; the line height adds the base style's line gap. A
browser does the same under a numeric `line-height`, as VS Code's editor sets; it grows a line
to its tallest font only under `line-height: normal`. A color glyph is fitted to the line with
the color atlas.

**A line height** (`layout_options_t::line_height`) is CSS's unitless `line-height`: a
multiple of the pixel size, 1.5 a reading paragraph's. 0 is the face's own advance - each line
its glyph box with the base style's gap under it - and every paragraph laid without one is
laid as it always was, to the bit. Set, each line has a box (`line_t::box_top`, `box_height`)
that multiple of the largest size on it tall - a heading span grows its line by its own size -
and never shorter than its glyph box, so lines never overlap. The leading beyond the glyph box
is split half above and half below it, so one line stands centred in its box (`top`, the glyph
box's, is `box_top` plus that half), and the boxes meet with no gap: the face's line gap is
the leading's to replace. The hit tests answer by the box, so a press in the leading above or
below a line's letters is that line's; `range_rectangles` fills the box, so selected lines meet
with no strip between them; the caret stays the glyph box, as tall as the letters. With no
line height the box is the glyph box and the gap under it is nobody's, a point there answering
the next line, as before. `measure` takes the same number and answers the same height. A value
that is no number, negative or past `LINE_HEIGHT_MAXIMUM` (8) is 0, said once a context. The
code editor, the text field and area and the code block lay their own rows and take none: a
grid's rows are its own.

**Truncation** applies to unwrapped, constrained text that does not fit: `end` keeps the
longest head that fits beside an ellipsis (the face's U+2026, else three periods), `middle`
keeps a head and a tail. The glyph array is rewritten and the ellipsis glyphs take the
cluster of the cut, so the caret maths below still works on a truncated line. **A truncating
line never draws outside the width it was given**: what fits beside the mark is kept, and where
the mark itself does not fit, nothing of the line is drawn - no glyph and no mark. (It used to
write the mark whatever the room, so a line narrower than its ellipsis drew the ellipsis two or
three pixels out of its box.) That holds at every bound, 0 included, and for the mark
`maximum_lines` leaves on a line that fits.

**`maximum_lines`** (0 = no limit) is that rule with a number: `truncate` is "at most one
line" said for unwrapped text, and this is a tile's name in two lines or a card's summary in
three. The paragraph keeps at most that many lines, and **the line at the limit is the rest of
its own hard line, laid out unwrapped and cut by `truncate`** exactly as an unwrapped line is,
whether or not anything follows it - so a limit of 1 over a wrapping paragraph is `truncate`'s
own line, glyph for glyph. With `truncate_t::none` there is nothing to cut by: that line is
wrapped like any other and simply ends where one would. Three things follow, each of which a
reader might expect otherwise:

- A paragraph that never reaches the limit is wrapped as it always was. A token too long to
  break still overflows a line *above* the limit under `wrap_t::word` - which is why a name
  held to two lines asks for `word_then_character`.
- What follows the line at the limit is **no part of the paragraph**: its glyphs are not in
  it, `glyph_count` ends with that line, and a caret position past it clamps to the
  paragraph's end.
- **The line at the limit carries the mark whenever text follows it**, fitting or not:
  `"one\ntwo\nthree"` under a limit of two is `one` and `two…`. An ellipsis says there is
  more, and a paragraph cut at a hard break with nothing to say so reads as whole - CSS's
  clamp, UILabel and Android all mark it. *Text* is any character but a line break, so a
  trailing newline alone - an empty line dropped - leaves none. A line cut for not fitting has
  its mark already (`middle`'s stands in its middle); a line that fits takes it at its end,
  under `middle` too, and is cut back from there where the line and the mark do not fit
  together. With no `width` there is nothing to cut back to and the mark simply follows the
  line - which is how a leaf that fits its text is measured. The hard lines of an unwrapped
  paragraph are held to the limit the same way, and `truncate_t::none` never marks.

**Spans** (`span_t { byte_begin, byte_end, style, inset_before, inset_after }`) give byte ranges their own style - a
heading inside a paragraph changes the size; an editor's syntax colors change the paint at
draw time, not the style - and the base style shapes the gaps. **A span's inset** (pixels) is room before
and after it: added to the advance of its first and last glyph on a line - the first drawn that far in - so the
breaker, `measure` and the hit test see it; what a ui run's background behind inline code is padded into.

**`measure` is `layout`'s `size`**, with no options: the same shaping and the same lines,
without either kept. The widest of the lines the text's hard breaks make of it - a carriage
return and the line feed after it are one break, and a break at the very end leaves an empty
last line - each line's trailing spaces hanging, and each line as tall as the styles on it, by
the one rule the breaker asks, so a glyph a fallback face supplied does not count. `shape`'s
`run_t::width` is that width too. The
two are one number, compared to the bit by `pyco-base-tests` over a table of strings in six
faces at sizes whose advances are no binary fractions. (A text of several lines once measured
as wide as its *last* line and one line tall: the pen restarts at a break, a tab stop being a
column of its own line.)

**Monospace**: `face_metrics_t::monospace` is the font's own fixed-pitch flag, or its `i` and
its `M` agreeing, and `advance` is the **cell** - a letter's advance, dilated in an emboldened
face. It is what a column is, and the code editor does its column arithmetic from it. It is
not a promise about every glyph: a monospace face's combining marks have no advance of their
own (JetBrains Mono holds twenty-three), a glyph a fallback face supplies has that face's, and
an emboldened face's space has no ink to dilate where its cell is dilated. `measure` makes no
use of it. It had a second path for such a face once - columns times the advance, one line tall
- and that was a second definition of how wide text is: it parted from `layout` in each of
those three ways, and over the spaces a line ends in and across a line break besides.

**The grid**: `text_style_t::grid` lays text on a monospace face's cells, in
the one shaper, so `measure`, `layout`, the breaker and the hit test all read it - the code
editor turns it on for a monospace face and draws a CJK character or an emoji as two columns
with no column arithmetic of its own. The cell is `face_metrics_t::advance` (`_cell_of`, one
answer for both) plus the letter spacing, and every grapheme takes whole cells:

- **2** where its first codepoint is East Asian Wide or Fullwidth, or it is presented as an
  emoji - a VS16, an Emoji_Presentation codepoint, a regional indicator. Unicode 16's data: every
  Emoji_Presentation codepoint is Wide except the 26 regional indicators, and twenty Wide
  pictographs are text by default (the trigrams, 〰, 〽, ㊗, ㊙). A VS16 widens ☺️; **a VS15
  never narrows** - East Asian Width decides, and ⌚︎'s text glyph is an em-wide symbol;
- **1** otherwise, **Ambiguous included**;
- **0** for the codepoints after a grapheme's first, and for whatever draws nothing. A tab goes
  to the next stop of `tab_width` cells, and nothing is kerned.

Each glyph is **centred in its cells** through `glyph_t::offset`. An outline glyph is never
scaled: a CJK glyph of one em sits in JetBrains Mono's 1.2 em with room, and ink wider than its
cells (① from a Japanese face, one cell) is drawn, as ink past the line is. A **color glyph is
narrowed to its cells** and stays centred on the band, so an emoji never covers its neighbour;
☺ with no text face is one cell and its color glyph fits in it. The quad learns the width from
the glyph's own advance (`_color_fit_within`), since `glyph_t` holds 40 bytes and its
`pixel_size` is the line's height: **a color glyph is never drawn wider than its advance**. Off
the grid its advance is its fit, so that bites only where a negative letter spacing or a kern
makes the advance narrower; a glyph with no advance (a mark) keeps its whole fit.

**The grid follows what the font draws.** A sequence its face draws as one glyph takes the
grapheme's cells; one it does not is drawn as its pieces, each pictograph (and modifier, and
regional indicator) its own cells - 👨‍👩 with no glyph for it is four cells - so no ink covers
the next character. Any other codepoint after the first is a mark, drawn back over what it
follows by its own advance (none, for JetBrains Mono's accents). `grapheme_cells` below is the
same rule with no font, and says 2 for 👨‍👩 whatever a font does; it is what the minimap, which
lays nothing out, counts by.

A style asking for the grid on a face that is not monospace has no cell: it is laid out without
one, and said once (`set_error`).

## Bidirectional text (internal)

`text/bidi.cpp` is UAX #9 on one paragraph's code points, pure code on any thread with scratch memory only: P2-P3 (the
first strong character's direction, or the caller's), the explicit embeddings, overrides and isolates of X1-X10 on a
stack of 125 levels, the weak types W1-W7, the paired brackets of N0 (BD16's stack of 63, brackets compared by
canonical equivalence - U+2329/U+232A are U+3008/U+3009 there), the neutrals N1-N2 and the implicit levels I1-I2;
then, for a line of it, L1's resets and L2's visual order. What X9 removes - the embeddings, the overrides, PDF and
BN - has no level and no place in a line's order, as Unicode's own test files expect. Every code point's class comes
from the generated tables (DerivedBidiClass.txt with its `@missing` defaults, so an unassigned Arabic-block code point
is AL), answered from a table worked out at compile time below 0x80. It is checked against every case of BidiTest and
BidiCharacterTest (`text_bidi_conformance`). Mirroring (L4) is shaping's, and HarfBuzz's once it shapes. The seam is
internal (`_bidi_*`) until layout gains its visual runs, split carets and a byte range's rectangles, which
shape the public surface.

## Boundaries (shared with the editor)

```cpp
uint32_t next_grapheme(text, offset); uint32_t previous_grapheme(text, offset);
uint32_t grapheme_cells(text, offset, &next); // 2, 1 or 0: the grid's rule with no font; a tab is 0, its stop the caller's
uint32_t next_word(text, offset);     uint32_t previous_word(text, offset);
void word_at(text, offset, &begin, &end);
uint32_t line_begin(text, offset);    uint32_t line_end(text, offset);
// read in place, over the line holding `offset`
uint32_t buffer_previous_grapheme(buffer, offset); uint32_t buffer_grapheme_count(buffer, begin, end);
uint32_t buffer_next_grapheme(buffer, offset); // the end of the cluster that starts at `offset`
// bounded, for what is read every frame: false, having read no further, past the limit
bool buffer_previous_grapheme_within(buffer, offset, limit, &start);
bool buffer_word_within(buffer, offset, limit, &begin, &end);
uint32_t buffer_next_boundary(buffer, from, at); // the first boundary at or after `at`, walked forward from `from`
void buffer_word_at(buffer, offset, &begin, &end);
uint32_t buffer_previous_word(buffer, offset); uint32_t buffer_next_word(buffer, offset);
```

**One implementation over a string or a buffer**: every walk reads its bytes through a source - a
string, or a buffer between a line's start and its end read through a window of 1 KB held on the stack, which moves
with the walk - so the editing core's caret commands, the code view's words and the string functions are one
algorithm and answer alike byte for byte. A walk reads only what its answer needs and allocates nothing: on a line of
5 MB, Left, Right, a word either way, a double click's word and Home or End are microseconds and no byte allocated,
where each copied the line before (5 to 10 MB a command). The column a move up or down keeps without a layout is a
count from the line's start, by its meaning, and now made in place. **`previous_grapheme` is exact**: it walks back to
a break no context can undo - every pair of codepoints but two regional indicators, whose joining is their run's
parity - through the run it is in, however long, and forward by clusters from there. It once backed up a fixed 64
codepoints, and segmented a longer run from its middle: a cluster of 100 combining marks, or 131
regional indicators, answered wrongly.

Extended grapheme clusters per UAX #29, **every rule**: Extend and ZWJ (GB9),
spacing marks (GB9a) and prepended marks (GB9b), Indic conjuncts - a consonant, a virama, the next
consonant - by their state (GB9c), ZWJ sequences by theirs (GB11), regional indicator pairs,
Hangul syllable sequences, CR LF. The classes are Unicode's own, generated by
`tools/unicode/generate_tables.py` from GraphemeBreakProperty.txt and DerivedCoreProperties.txt
at the one version the tables state, each with a fast answer below its table's first range so a
Latin text's walk searches nothing; and every one of GraphemeBreakTest's 1,093 rows is walked
forward and back (`text_grapheme_conformance`, the file in `tests/core/data`). A walk back from
inside an Indic conjunct, whose joining depends on what came before, walks back through it as it
does a run of regional indicators. The line breaker keeps its own combining class (UAX #14's CM),
a hand-kept table until its classes are generated from LineBreak.txt - and a Control class that is UAX #29's whole (every format character
but the two joiners - a zero width space, the directional marks, a word joiner, a byte order mark -
beside C0, C1 and the separators), so nothing joins across one: a mark after U+FEFF is a cluster of
its own. Checked against the Control rows of UAX #29's GraphemeBreakTest-16.0.0.txt, every row asked
again with each format character in its sample's place (`text_grapheme_control`). Words in the editor's sense: runs of letters and digits (an underscore is a letter),
runs of punctuation, runs of whitespace - `next_word` is the end of the word after the
whitespace ahead, `previous_word` the start of the word before the whitespace behind; a code
editor's Ctrl+arrow, not the linguistic definition. `word_at` is the word *at* an offset - the
run the byte is in, the run ending at it when it stands at the end of one, else the whitespace
it stands in - which is what a double click selects, and it never reaches across whitespace: at
the first byte of a word the other two name the word before it. Offsets are bytes, every result
a cluster boundary.

## The fuzzy scorer

```cpp
int32_t score = text::fuzzy_score(text, pattern, flags, spans, span_capacity, &span_count);
// FUZZY_NO_MATCH (INT32_MIN) for none, and for a pattern past FUZZY_PATTERN_MAXIMUM (1024 bytes); 0 for an empty pattern
// FUZZY_PATH: the text is a path, and its file name is what a person means
```

**How well `pattern` names `text`**: what quick open, a command palette and the completion popup order by. It is a
case-insensitive **subsequence**, walked by grapheme, so a pattern never half-matches a cluster.

**The score** says where a person looks:
- each matched cluster earns 16;
- 12 more when it follows the match before it;
- 24 at the text's start, or 16 at a word's start (after `_ . - / :` or a space, or at a lowercase-to-uppercase step:
  `bufferLength` and `buffer_length` are one shape);
- each cluster skipped to reach a match costs one, up to 24, so a long text is not a worse match for being long.

Higher is better. The answer is the same on every machine, with no clock. The combo field's filter (`_label_matches`)
answers the same yes or no, an invariant the case holds in both modes.

**FUZZY_PATH:** the text is split where the platform splits a path ('/', and '\' on Windows).
- A pattern with no separator is matched **from the end**, so its tail lands in the file name: "main" against
  `src/main/domain/main.cpp` lights main.cpp's.
- Each cluster matched inside the name earns 8 more, so `x/main.cpp` outranks `main/x.cpp`.
- A name that does not hold the pattern's tail lets the match fall back into the folders, still a match, with no
  name's bonus.
- A pattern holding a separator is a path typed from the top, and is matched from the start: "src/main" lights
  `src/main`.

**The spans** are runs of matched clusters, bytes of the text, in its order, written into the caller's room.
`span_count` says how many were written. Past the room the rest are left out: the first ones are kept, or under
FUZZY_PATH the last ones, the name's. The score is the same either way.

It is one walk of the text, with no allocation and no recursion, on any thread. The case is `text_fuzzy_score`.

**The cheap reject**, for a list of many names: `fuzzy_letters(text)` is a 64-bit set of the bytes a text holds.

```cpp
uint64_t letters = text::fuzzy_letters(name);   // once, when the name comes
// ... per query:
if ((text::fuzzy_letters(query) & ~letters) == 0) { /* only then score it */ }
```

- **The bits** are taken after A to Z are folded to a to z, as the scorer folds them:
  - a to z are bits 0 to 25, and 0 to 9 are bits 26 to 35, each its own;
  - every other byte below 0x80 is bit 36 + byte % 28, so only punctuation, the space and the controls share a bit,
    and never with a letter or a digit. Sharing only rejects less, never wrongly;
  - a byte from 0x80 up sets none, so a cluster beyond ASCII sets only its ASCII bytes' bits.
- **Why it is sound:** the scorer matches a cluster only to one with the same bytes, folded. So every byte of a
  matched pattern is a byte of the text, and a pattern holding a bit the text lacks never matches, in either mode.
- One pass of the bytes, with no grapheme walk, on any thread. The case is `text_fuzzy_letters`: the bits, the
  implication over the scorer's table and 2,000 seeded pairs of ASCII and UTF-8 pieces, and a real reject.

A match is drawn lit by `ui::text_options_t::highlights`, which takes the spans as `fuzzy_score` writes them
(`docs/ui.md`, "Lit runs").

## What a file is

```cpp
text_encoding_t detect_encoding(bytes, length, &bom_length);   // utf8, utf16_le, utf16_be, binary; the mark's bytes apart
string_t utf16_to_utf8(bytes, length, big_endian, allocator, &replaced);
bool decode_text(bytes, length, allocator, &decoded);           // load_code's rule for any bytes: the mark off, UTF-16 converted
void decoded_text_free(&decoded);                               // { encoding, bom, replaced, converted, text }
utf16_writer_t writer = {.big_endian = false};
uint32_t utf16_write(&writer, chunk, last, out);               // out: 2 bytes a byte of the chunk, and 8
indentation_t detect_indentation(text, fallback);              // { tabs, width, found }
indentation_t detect_indentation(buffer, fallback);            // the same, over a buffer in place
```

**An encoding is told from the bytes, before any of them is text.** A byte order mark first - UTF-8's,
UTF-16's either way, and UTF-32's, which is binary here as in VS Code and Zed. **The mark is not a kind of
encoding** but whether the file had one - `bom_length`, and `code_document_t::bom` beside its `encoding` -
so a UTF-16 file without a mark is saved back without one, which an enum of `utf16`-with-mark could not
say. Else the first
`TEXT_SNIFF_BYTES` (1 024, Zed's window; VS Code reads 512): no NUL is UTF-8; NULs on every odd byte and
on no even one is UTF-16 LE without a mark, the reverse UTF-16 BE - VS Code's strict pattern, which ASCII
in UTF-16 always has; any other NUL is binary. **Invalid UTF-8 is never refused**: a Latin-1 file is
UTF-8 with U+FFFD where its bytes do not decode, kept and saved as it was, as VS Code does by default.
UTF-16 becomes UTF-8 with an unpaired surrogate - or a byte with no second - as U+FFFD, and `replaced`
says one was; UTF-8 longer than a string holds (a UTF-16 file near 4 GiB) is refused, not cut. UTF-8
becomes UTF-16 a chunk at a time, as a save streams a buffer's pieces, a sequence a chunk boundary splits
carried into the next and read across the seam through one window, so that **however the text is cut,
what is written is what the whole text decodes to**: a byte that does not decode as U+FFFD and said -
and U+FFFD in the text itself, which is the text's own, not.

**The indentation is VS Code's guess** (its indentationGuesser): the first `INDENTATION_GUESS_LINES`
(10 000), blank lines skipped; lines indented with a tab against lines indented with two or more spaces,
the more deciding; for spaces a width scored from the difference between each content line's indentation
and the one before it - alignment under a line ending in a comma skipped - chosen from 2, 4, 6, 8, 3, 5, 7,
two over four where it has two thirds of four's. What the text cannot say is the fallback's, and `found`
says whether it said tabs or spaces at all. **One algorithm over a string or a buffer**: a
line is where it starts and how long it is, and every byte is read by its offset, so an edited document's
pieces are guessed exactly as the same text in one piece - the alignment test reads the line above past its
own indentation, as VS Code does, never a capped copy. Checked against VS Code's own forty cases, converted as
they stand, through the string, a buffer in one piece and a buffer built three bytes at a time from the end
(`text_detect_indentation`).

## Two texts compared

```cpp
diff_t found = {};
bool held = diff(old_text, new_text, allocator, &found); // or diff(buffer, new_text, ...): the buffer read in place;
                                                          // false, said and `found` empty, when its room is refused
for (diff_range_t edit : found.edits) { ... }    // old [old_begin, old_end) becomes new [new_begin, new_end)
diff_free(&found);
```

**A diff is two lists in bytes of both texts.** `hunks` are whole lines, breaks included - what a gutter or a review
shows; `edits` are the finest - each old range replaced by its new one gives the new text, and an edit never begins or
ends inside a character. Both are sorted and apart, and every edit is inside a hunk.

**Three parts.** A **histogram** over interned lines, ported from git's (xdiff at `8d1b215c0151`, itself from JGit,
under the Eclipse Distribution License: its notice is in `diff.cpp` and `THIRD-PARTY-NOTICES.txt`), after the common
prefix and suffix are stripped - anchoring on the rarest lines both texts share, so braces and blank lines do not steer
it. Behind it, for a region whose common lines all occur more than 64 times, **Myers' linear-space search**
(Algorithmica 1, 1986, its section 4b), **bounded by a cost**: a split that has searched 1 024 edits from each corner
settles for the furthest point either path reached (the paper has no bound; git's xdiff settles the same way), a valid
answer and not always the shortest. A region whose shortest path is at most 2 048 edits is never cut short, and is
answered with the fewest lines changed. **Never a clock**: VS Code stops at a time and then answers with the whole text
as one change, an answer that depends on the machine; a cost answers the same everywhere and every run. Then **the
sliders** move each group of changed lines as far as it goes and put it where a person reads it: the lowest place beside
a change of the other side, where there is one - one change, not a deletion and an insertion apart - else the place
whose two edges fall just above the shallowest lines, then the fewest edges cutting a block's last line from the lines
it closes (a `}` after deeper lines), then the fewest edges with no blank line beside them, then not starting on a blank
line, the lowest of equals. So an inserted function starts on its own first line and ends on its own closing brace, in
braces or in indentation alone, and a blank line inside it is never an edge. Indentation only: no word of any language,
a tab to the next multiple of 8 columns and any other white space one. The ideas - slide both ways, take in what is met,
prefer the other side's change, judge by the indentation at the edges - are git's, and so are two of the measures, from
its indent heuristic: the depth below an edge with blank lines skipped, and an edge just above a line that ends a deeper
block. The rest of the score and its order are this one's.

**Lines are aligned by their text without the white space at either end** (VS Code's), and an aligned pair whose
bytes differ is refined there exactly. So a reindented file is white space edits only, on the lines it touched - not
one hunk the size of the file, which is what a reload needs to keep what is on those lines. A changed block of at most
`DIFF_WORD_LINES` lines and `DIFF_WORD_BYTES` bytes a side (32 and 4 KiB, four times Zed's 8 and 512, so a review's
changed words show in a hunk of a screenful) is refined to its words - runs of `is_word_character`, runs of spaces and
tabs, every other character alone - by the same histogram and Myers; a larger one is one edit, which reads as
rewritten. The token diff is bounded by its cost either way. Every edit has its common ends left out, at whole
characters.

**One side's changed bytes in a range** - a line, a hunk - are `diff_changes(diff, side, text, begin, end, out,
capacity)`, `side` a `diff_side_t { old_text, new_text }` and `text` that side's text: every edit reaching the range, on
that side, clipped to it, in order, the other side's insertions (empty here) left out - found by halving over `edits`,
so a line's marks cost its own edits. An edit stops at a code point, never inside one, but a word diff can stop inside
a **grapheme cluster** - one person of an emoji family changed - and a mark there would split it, so each range is
widened to its clusters' edges, and ranges that meet once widened are one. Written up to `capacity`, the count needed
answered (snprintf's rule). A range or an edit past `text` is cut to it.

```cpp
match_span_t changed[16];
uint32_t count = diff_changes(found, diff_side_t::new_text, new_text, line_begin, line_end, changed, 16);
for (uint32_t index = 0; index < minimum(count, 16u); index++) { ... } // a band under changed[index]
```

**The histogram's tie, git's own, and its bound**. git keeps the first of runs equal in length and
rarity, so a region of unique lines changed every other line anchors on its first line pass after pass: quadratic -
git 2.50.1 takes 12.7 s over 100 000 such lines, and this port took 31 s in debug. Here the tie goes to the run whose
centre is nearest the centre of the first region (the lower on an exact tie), so the passes halve; either keeps as
many lines by the histogram's own measure. Behind it,
**a work bound**: the lines the passes visit, against `4 (n + m) log2 (n + m)`; past it a region goes to Myers, as a
region of too common lines does. No fixture, property pair or capacity pass reaches it (the most any uses is a quarter);
an input built to defeat the tie does. **`diff_t::bounded`** says whether any bound - this one or Myers' cost - cut
the search short: the hunks may then be more than the fewest, and the edits are exact all the same. A count, never a
clock.

**Two unrelated texts are one hunk in linear time**, and memory is linear: the lines, their ids and Myers' two vectors.
**What a line holds is 9 bytes**: where it begins, its id and whether it changed, in arrays made once
at the count of lines asked before the scan. A line's key - its bytes without white space at either end - is found,
hashed (wyhash_64) and interned as the scan reaches it and kept by no line; a distinct key has a 12-byte representative
(where its bytes are, the first met) and 8-byte slots in a table grown with the distinct keys to a load of at most a
half, and the interner is let go before the comparison. The key bounds are found again where the walk needs them, by
the same function the scan uses, so an answer cannot drift, and the sliders read a line's depth from where it begins;
the buffer form reads the representative a key is compared with through a reader of its own, so the scan and the
key it hashes never move. It was 290 bytes a line pair (a table sized at 2 to 4 times every line, 20-byte line
records in doubling lists, the keys copied apart) - 2 641 MB at 9.09 million lines a side - and is 685.8 MB there,
37.7 bytes a side-line, the table and the list at their powers of two; 18.2 on 200 000 lines a side half distinct, a
case checks it (`text_diff_memory`). Every answer of `text_diff` - 3 184 diffs - is held byte for byte, and a change
to one says which.
At 100 000 lines (1.4 MB) on the machine this was written on, release: unrelated 12 ms, reindented 14 ms (100 000
edits; the buffer form 17 ms), one line changed 14 ms - debug about three and a half times that (`text_diff_capacity`
prints them). The string form is safe on any
thread; the buffer form reads the buffer in place, chunk by chunk, never assembling it, and is the buffer's thread's.
Checked against git's own cases for placing a hunk (`t4061-diff-indent`, `t4074-diff-shifted-matched-group`), which it
places as git does, and seven of its own; against git 2.50.1's own hunks for 66 generated pairs - never a line more
changed than git's, and 53 of the 60 small ones placed line for line as git places them; Myers against a longest common
subsequence, which shares nothing with it - the 18 of those pairs that go to Myers whole, 100 more of every distance and
3 000 lines a side of three repeated lines, each answered with the fewest lines changed, and 10 000 a side cut short and
said so; and by its property - the edits applied give the new text - over 3 000 seeded pairs, the buffer form agreeing with the string form over the old text
in three-byte pieces (`text_diff`). **One difference from git, on purpose**: git's histogram runs over the whole file
and trims the common ends only for Myers (`xprepare.c:460-463`); this one strips them first, as imara does. The answers can differ - on the one such pair looked at, this one's was
git's `--minimal` and `--patience` answer and git's histogram's one larger hunk - and a pair where git answers
differently over the stripped texts was left out of git's table (11 of the 77 made).

**Applying a diff**: `editor_apply_diff(&editor, diff, after, &marks_freed)` writes a diff's edits
into an editor whose buffer they were computed against - `diff(editor.buffer, after, ...)` - as **one undo step** made
for no set: every set's carets and preedit moved as decorations, nothing placed, and every mark and bridge mapped
through one batch and one settle, as for any command; a mark whose bytes all went is freed and counted. It is the
file's own text, as `editor_set_text` takes it, so `read_only`, the filter and `maximum_length` do not refuse it;
the buffer's limit does, asked before anything is written. At 100 000 lines reindented (100 000 edits), release: the
diff over the buffer 16 ms, the apply 47 ms, the undo 2.4 MB (400 KB of text, 2 MB of edit records); one line changed,
14 ms and nothing to speak of (`text_apply_diff_capacity` prints them).

## Hit testing

```cpp
uint32_t offset_at(paragraph, text, point);           // the nearest caret position, clamped into the paragraph
rectangle_t caret_rectangle(paragraph, offset);       // one pixel wide, the line's glyph box high
uint32_t line_of(paragraph, offset);                  // a soft wrap's boundary belongs to the next line
bool cluster_at(paragraph, text, point, &begin, &end); // the grapheme under the point, or false
uint32_t range_rectangles(paragraph, text, begin, end, out, capacity); // a byte range's pieces: the count needed answered
```

Positions are byte offsets at **grapheme** boundaries. The editor and every field place
carets through these and nothing else, so caret maths exists once; `offset_at` of the
centre of `caret_rectangle(o)` is `o` for every cluster of a wrapped, hard-broken paragraph
(a core test walks them all).

**The hit tests take the text** the paragraph was laid out from, since a
paragraph does not keep it and a caret stop is the text's, not the glyphs': the stops are where
`next_grapheme` says a grapheme begins, each at the pen after the glyphs before it, and the
line's end after all its glyphs - a truncated line's mark included, the cut's hidden bytes
standing before it. A
sequence drawn as one glyph - whose other codepoints are glyphs of no advance - is one stop wide,
so its right edge is the grapheme's end and never its first joiner's byte; a letter and its
combining accent are one stop; and a zero-width space between two letters keeps its own two, which
a rule about glyphs of no advance would lose. It is also the shape HarfBuzz's clusters need,
where a stop inside a ligature comes from the text's graphemes. A paragraph from the
line cache gives its text back through `cached_paragraph_text`; a text shorter than the
paragraph's last line is asserted.

`offset_at` answers the *nearest* caret position, which is what a press wants: a click past a
line's end puts the caret at the end. `cluster_at` answers what is *under* the point, which is
what a hover or a link wants: the bytes of the cluster whose glyph box holds it - the glyph's
advance across, from the pen, and its line's height down - or false. Each box is half-open, so
the edge between two glyphs is the second's, the right edge of a line's last glyph is nobody's,
a glyph with no advance is never hit, and above the first line, below the last and in the space
after a line's end there is nothing. What it answers is the grapheme the glyph's bytes are in. The two share the choice of line; only the walk along it
differs.

## The rendering hand-off

```cpp
struct glyph_quad_t { rectangle_t rectangle; uint32_t page; vector2_t uv_minimum, uv_maximum; };  // page NO_PAGE = nothing to draw
bool glyph_quad(context, glyph, pen, &quad);                      // the pen at the baseline, pixels
uint32_t glyph_quads(context, glyphs, count, pen, quads);          // a run under one lock, the pen advancing; -> how many draw
bool icon_quad(context, figure_set, index, pixel_size, position, &quad);  // an icon from a baked set, square and unturned, at its top-left
```

A glyph is rasterised on a miss through `shapes` (exact horizontal coverage, the one
anti-aliasing model icons already have) into the atlas, keyed by face, size (to a quarter
pixel), glyph index and sub-pixel phase. The pen is snapped to the pixel grid; below 32 px the
fractional x picks one of **three horizontal phases** baked on demand, so a word's letter
spacing is honoured to a third of a pixel without blur; from 32 px up, and for a pixel font,
the pen rounds to the nearest pixel and there is one phase. Inside a transform root the quads
are scaled and get soft, which a minimap accepts. **A face is drawn at any number of sizes**:
what a glyph's advance is made of - its advance in font units and whether it
has an outline - is the face's own, built when the face is loaded and read lock-free from any
thread, which is what lets the layout solver measure on the jobs workers; an advance at a size is
that scaled **at the size as asked**, at the one door every reader goes through, and the kerning
between a pair at the same size - so a measure is proportional to its size, and a zoom, which is a
scale, changes no measure in points (at a quarter pixel a line N ems long was N / 8
pixels wide of its own at a size off the grid). A bitmap is the font's at the size rounded to a
quarter pixel, so it is drawn at most an eighth of a pixel an em off its advance, under a pixel at
any em. The face used to keep a table per size, thirty-two
of them: past the last a size was laid out and never drawn, which a zoom reached in seconds, and
what any number would be reached by. A bitmap is keyed by face, quarter-pixel size, glyph and phase
in the atlas's own map, exactly - nothing of a face grows with the sizes it is drawn at.

## The atlas

```cpp
void begin_frame(context); void end_frame(context);   // a consumer holds a frame from its first quad to its draw
bool compact(context);                                // between frames: false while a frame is open
uint32_t atlas_page_size(context); uint32_t atlas_page_count(context);
const uint8_t *atlas_page(context, page, &version);   // page_size * page_size bytes, stable while a frame is open
uint32_t atlas_color_page_count(context);            // color pages: none until the first color glyph
const uint8_t *atlas_color_page(context, page, &version); // page_size * page_size * 4 bytes, premultiplied RGBA
```

Pages are R8 bitmaps packed by shelves; an entry is a stable index, so a glyph's find (by its
exact key) and a keyed find (a path mask by the path's hash, an icon by set, index and size - and its
height, turn and mirror where they are not a square's unturned, `ui::add_icon` drawing any through the one
rasteriser `icon_quad` uses) both
reach it across compactions. An entry's rectangle must stay valid until the buffer it was recorded
into is drawn, so a consumer **holds a frame** from the first quad it asks for to its draw
(`ui::begin` takes one, `upload` / `present` give it back), and `compact` runs only when
no frame is open. It works only **under pressure** - the atlas grew past its first page, or an
insert found no room - evicting the entries untouched for `ATLAS_EVICTION_FRAMES` (600) of
its calls, repacking what is left tallest-first and dropping the pages emptied; every page's
version moves then. **Age alone is not enough** where every frame draws at a size the frame
before did not - a zoom, a pinch: their bitmaps fill every page long before any is that old. So
once the last page there may be is open, or an insert found no room, the next compaction makes
room before it is wanted, each set of pages on its own, by **one number for when
and another for how much**: a set acts once its **shelf rows** take more than
half its room - what the packer has spent, since an entry taller than every shelf opens a row of
its own and the rest of that row may never be used - and then evicts **oldest first only until its
live entries' area** - what they take once repacked tallest-first - is at or under that half,
which may be nothing; **never an entry touched in the frame just ended**, which a consumer may be
drawing from. A set that acted is repacked whether or not anything left it, so rows stranded by
mixed sizes come back. (Counted by area alone, a page of emoji of rising sizes read under half
full with no room for another, and nothing was evicted until age made room; the rows rule costs
about 11% more repacks on the suite's zoom walk, where the area rule already repacked nine
compactions in ten.) A miss during a frame opens a new page, up to the maximum, then
`set_error` - once between two compactions, which is once a frame, and not once a glyph: only a
frame that by itself asks for more than every page holds meets it. Call `compact` once per frame
between frames (`ui::begin` does); a game without `ui` calls it itself. The CPU pages are the
truth a renderer mirrors.

**A page is had whole before it is the set's, and so is a repack**. A page's slot, its
pixels and its first shelf's room are asked before it is pushed, so no copy ever writes through a
page over refused pixels; a shelf and an entry are asked before the place is taken, so a refused
entry strands no shelf room. A refusal is not the atlas being full: the glyph is not drawn that
frame, said and counted, with no pressure marked, and is asked again the next. The repack has every
new page's pixels and its sort's scratch before it touches the first page; refused, it frees them,
says so, and leaves every entry's page and place and every page's bytes as they were - and the
repack is **owed**, so the next compaction does it though it evicts nothing (the holes the evicted
left would otherwise stand until the next eviction). The peak is the old pages plus the new during a
repack, as it always was, only had up front. A color glyph's pixels - COLR's layers, a CBDT or sbix
bitmap - are asked the same way; a CBDT bitmap's decode tells a refusal from a bad PNG through
`image_decode`'s `refused`, so a refused one leaves the face's reference ink not ready, asked again,
where a bad one keeps the fallback and its said-once warning.

### Color glyphs

**Two kinds of page, one packer**: R8 coverage pages for outlines, paths and icons, and
**premultiplied RGBA** pages for color glyphs, a set each, opened, packed, evicted and repacked by
the same code; a glyph quad says which (`glyph_quad_t::color`, its `page` then a color page's
index). Premultiplied, since bilinear sampling of straight alpha bleeds a dark fringe at an
emoji's edge. A color page is opened by the first color glyph, so a context that draws no emoji
holds none; `description_t::atlas_color_page_maximum` caps them (0 -> 2, 4 MB each at 1024), and
each set makes its room on its own - a page of emoji never evicts a letter.

**What a color glyph is**: one its file face's tables draw in color - a `CBDT` bitmap (the PNG
of the smallest strike at or above the drawn size that holds it, else the largest, decoded by
`image_decode` and resampled area-weighted in linear light with the alpha premultiplied), or a
`COLR` v0 base glyph whose layers are each an outline filled by `shapes` in its `CPAL` palette 0
color and composited in order. A `COLR` glyph with a layer in the text's own color (palette
index 0xFFFF) is drawn as its outline glyph in the text's paint - the font's own fallback
rendering, exact for any paint - and said once; the full answer waits for the Windows build, with
Segoe UI Emoji and COLRv1. Synthesis does not reach a color glyph: a bitmap is neither sheared nor
dilated, and the layers are drawn as the bitmap is.

**A color system face** - Apple Color Emoji on macOS, the one `sbix` font - is drawn by CoreText:
a glyph is color where the face's `sbix` table holds art for it in some
strike, so a space or an outline glyph of a color face stays an outline glyph. **The table is never
kept**: Apple Color Emoji's is 188 MB of its file, and a copy made at the first emoji cost an app
that much for good. As the face is made, under the mutex and before its handle is handed
out, CoreText lends the table (`_system_table_read`) and pyco base keeps each strike's ppem and a
bit a glyph for whether the strike has art for it - about 4 KB for 3,705 glyphs in nine strikes -
read lock-free after. CoreText draws it with `CTFontDrawGlyphs` into a premultiplied
RGBA bitmap context **at a strike's own size** - the smallest at or above the drawn size that holds
the glyph, else the largest - its ink cropped by alpha and resampled down as a `CBDT` bitmap is.
Drawn at the requested size instead, CoreText scales its own art, and not in proportion: 😀's ink
is 1.23 em at 13 px, 1.25 at 16 and 1.00 at 24, which no one fit per face can hold. Its reference
ink is its 😀 drawn at the largest strike. A file with `sbix` is still refused: the system draws
sbix, and its one font is a system face.

**The fit**: a color glyph is sized against the style it was shaped under (`glyph_t::style_face`),
never its own face's metrics. The face's **reference ink** - its U+1F600's, measured once when the
face is first fitted, as OS/2's x-height is read from 'x' - is scaled to the style's ascent plus
descent and centred on them: one scale per face, so every emoji of a face is one size and keeps
the placement its designer gave it, and 😀 fills the line. A face with no color 😀 fits its own
ascent and descent, so a COLR face that is its own style (Bungee Color) draws at exactly the size
asked. One function sizes the shaper's advance and the quad's rectangle, so the two cannot
disagree. Fitting the declared band instead drew Apple Color Emoji at three quarters of the line
(its band is 1.64 em against 1.25 em of ink; a regional indicator at 53-67%), Noto's at 88%: the
ink is what the eye compares with the text beside it.

## Editing: the buffer, carets, undo, the keymap

One engine behind every text field and behind the code editor. It is headless - it knows
nothing of a window, a frame or a view - so a test drives an edit through the same door the
ui does, and a field and a code editor differ only in the view drawn over it and in the keymap
handed to it.

### `buffer_t`, the piece table

```cpp
bool buffer_set(&buffer, text, allocator, copy);   // copy: anything that may change behind it; false borrows an immutable original; false past the limit
bool buffer_insert(&buffer, offset, text);         bool buffer_erase(&buffer, begin, end);   // false, untouched, past BUFFER_MAXIMUM_LENGTH or refused room
bool buffer_replace(&buffer, begin, end, text);    // one edit: one locate, one version, one journal record
uint32_t buffer_length(buffer);                    uint32_t buffer_line_count(buffer);
uint32_t buffer_line_offset(buffer, line);         uint32_t buffer_line_of(buffer, offset);
string_t buffer_text(buffer, begin, end, allocator);   string_t buffer_line(buffer, line, allocator);   // a refused copy: {}, said
uint32_t buffer_read(buffer, begin, end, bytes, capacity);   char buffer_at(buffer, offset);
buffer_cursor_t buffer_chunks(buffer, begin, end);  bool buffer_next_chunk(&cursor, &chunk);
bool buffer_find(buffer, needle, from, options, &at);        // ignore_case, whole_word, backwards, to (where a match may end at most: the bound on the work)
bool find(text, needle, from, options, &at);                 // the same rules over a plain string the caller holds
line_ending_t detect_line_ending(text);            bool buffer_normalise(&buffer, ending);    // false, untouched, when \r\n would carry it past the limit
```

**What a buffer holds at most: `BUFFER_MAXIMUM_LENGTH`, 2^32 - 2 bytes**. Offsets are 32 bits, and every copy
of a range is allocated `length + 1` for its terminator, so one byte short of what 32 bits count. One gate
(`_text_room` in `text/internal.h`, pure) asks two totals, each 32 bits - the text, and the **undo pool**, the bytes
both taken out and put in - and every path asks it before anything is written: typing, paste, `editor_replace`, the
line commands, a proposal, undo and redo. Past it an edit is **refused whole**, never cut or wrapped - typing included,
which caps at a field's `maximum_length` but never at this. A file past it is refused by `load_code` from its size
before anything is read (`filesystem::read`'s `maximum`), and `buffer_set`, `editor_set_text` and `set_code_text`
refuse a text past it whole.

**What an edit needs is had before it writes**. Every writer - `buffer_set`, `buffer_insert`,
`buffer_erase`, `buffer_replace`, `buffer_normalise` - reserves the pieces, the add buffer, the feeds and the journal's
record it will need, and only then changes anything; so an allocation the buffer's allocator refuses answers false,
says so through `error()`, and leaves the text, its version and its journal exactly as they were, and the buffer as
usable as before. A **reader** that copies - `buffer_text`, `buffer_line`, and the editor's `editor_text`,
`editor_selected_text` and `editor_line_text` - answers a refused copy with a **null text**, `{}`, which an empty
range never is (that is `""`). The editor holds a command to the same rule, its undo with it (below).

**The add buffer is compacted, not refused.** It keeps every byte ever inserted - by an edit, an undo or a redo - and
only grows, so a long session over a small text reaches its limit. When an insert the text has room for would carry it
past, `buffer_insert` rebuilds it **in place** from the pieces the text still uses: in the order of their starts, each
moved down to where the ones before it end, its line feeds with it. What the text uses of it is at most the text's
length, so a text with room always leaves room there after. Only the pieces' starts and the feeds' offsets change: the
text, its version and the journal (which holds text offsets only) are as they were, and so is every anchor, fold and
diagnostic mapped through it. A chunk from `buffer_chunks` held across it is as stale as one held across the reserve
that moves the add buffer on any insert - valid until the next edit, which this is part of. Once the add
buffer's reserve summed in 32 bits and wrapped, and the copy ran past the end of its array.

Two immutable sources - the original text and an append-only add buffer - with the pieces in
a **red-black tree over arrays**, keyed by byte offset and augmented with the line feeds under
each node. An edit copies only the bytes it inserts and touches O(log pieces) nodes; a line
lookup walks the same path, so offset to (line, column) and back are O(log pieces) on a file
of any size. A piece's line feeds are a slice of its source's feed table rather than an array
of its own, so splitting one is arithmetic. Typing at the end of the most recent run grows
that run instead of making a node, which is why ten thousand keystrokes are one piece.

`copy` is the rule that matters: a piece table's original must never change under it, so a
field **copies** the caller's text when it takes focus and writes the caller's array back on
every change. Borrowing is for a large immutable original - a file the code editor opened.
There is no small-string variant; twenty characters and fifty megabytes use one type.

A chunk from `buffer_chunks` is a view into the buffer's own storage and is valid until the
next edit. `buffer_find` scans forward even when asked to search backwards, remembering the
last match before the position: a piece table walks forward cheaply, and searching back from
the end of a large file is rare enough not to earn a second walk.

`find(text, needle, from, options, &at)` is the same search over a plain string - a file's text a search engine reads,
a line - with the same options and the same answer for the same bytes: the rules (ASCII folding, a whole word's
neighbors, where a match may start and end) are one copy that both call, and only the walk differs. It allocates
nothing and never reads past `text.length`; `to` = 0 is the text's end.

The buffer's `version` never goes backwards, not even through a `buffer_set`: it is what the
line cache keys on and what a journal watermark is compared against.

### The edit journal

```cpp
struct edit_record_t { offset, removed_length, inserted_length, line, removed_lines, inserted_lines, version };
bool buffer_edits_since(buffer, watermark, &records, &count);   // false: resynchronise from scratch
uint32_t map_offset(records, count, offset, map_side_t { before, after });
uint32_t map_line(records, count, line);
bool map_range(records, count, &begin, &end);                   // false: the range was removed
```

A code editor is full of positions that outlive the edit that moves them: a breakpoint on a
line, a bookmark, the navigation stack, the matches of a search a moment ago, a diagnostic the
compiler reported against the text of half a second ago, the highlighter's per-line states.
Every `buffer_insert`, `buffer_erase` and `buffer_replace` leaves one record - **a replacement is one
record**, not an erase's and an insertion's, so the journal reaches twice as far over a
formatter's edits, and a place at the far edge of what was replaced maps behind the new text, as a mark
does; every editor write and every undo and redo is one - so an undo moves a breakpoint back - and a consumer holding a **watermark**
(the version it last synchronised at) asks for what has happened since and moves its own
positions through it. `false` means the watermark has fallen off what the buffer still keeps -
more than `text::EDIT_JOURNAL_ENTRIES` edits since, or a `buffer_set` / `buffer_clear`, which
replace the text and reset the journal - and the consumer resynchronises from scratch, which is
the same code path as its first frame. Records are valid until the next edit, exactly as a chunk
from `buffer_chunks` is, so a consumer reads the tail at once. The storage is a bounded list
that drops its oldest half in one move when it fills, which costs an edit nothing and keeps the
tail a consumer is handed one contiguous run.

The mapping is a fold over the records in order: a position in front of an edit is untouched,
one behind it shifts by what the edit added and took, and one inside the text an edit removed
lands at the edit's start (`before`) or after what replaced it (`after`) - the `stickiness` of a
decoration, said as a side. `map_range` moves a range the way every editor moves a decoration: an
insertion strictly inside it grows it, an edit that cut into it shrinks it, an insertion at
either end leaves it as it was (which is why its ends map on opposite sides), and an edit that
removed every byte it named drops it - `false`, both ends left where the range was.

### `editor_t`: caret sets and commands

```cpp
void editor_init(&editor, allocator, options);   void editor_free(&editor);   // no set attached; every set freed with it
caret_set_t attach_carets(&editor);  void detach_carets(&editor, set);  bool carets_attached(editor, set);
bool editor_set_text(&editor, text, copy = true); string_t editor_text(editor, allocator);   // false, as it was, past the limit
bool apply(&editor, set, command, arguments = {});  // -> the command did something (it was consumed)
uint64_t carets_version(editor, set);
```

**The editor is what every view of a text shares; a caret set is one view of it**.
The editor holds the buffer, the undo history and the options. A set holds its carets and
selections, its IME preedit and the closers its pair rule wrote. A field is an editor with one
set; two views of one document are one editor with two. A set is a handle by the anchor's rule -
`{index, generation}`, the generation drawn from one counter for the whole process, so a stale
handle and a handle of another editor are both refused rather than naming whatever is in the slot.
`= {}` is no set. A new set has one caret at the start; `editor_set_text` puts every set back
there, its preedit and its closers cleared.

Every command is applied **for a set**, which must be attached, and there is no default: an
implicit "first set" is how a second view would silently drive the first's carets. The same goes
for every caret accessor, the composition calls, `editor_revert_to`, `editor_replace` and
`proposal_apply`.

**Every other attached set is moved by every edit, inside the command.** Every editor-level edit
writes through one door, which keeps what it wrote; when the command ends, before `apply`
returns, each other set is moved through all of it at once and then sorted and merged as the
acting set's carets are. A selection's ends map on opposite sides, so text written at either end
leaves it as it was and text written strictly inside grows it; a selection whose every byte went
collapses where it stood; a bare caret where another set's text went in stays **in front** of it
(`map_side_t::before`, the side an anchor takes by default, so one rule covers every mark); a
preedit's offset maps `before` too; and the set's pending closers are cleared, since something
else has written since its last keystroke. Nothing is left for a later frame to catch up from the
journal: the journal keeps `EDIT_JOURNAL_ENTRIES` edits, and one replace-all writes more than
that, so a set a hidden view holds would lose its carets. The cost is a sweep, not a fold: a
command's records run in one direction - ascending, as the commands write them, or descending, as
a proposal writes its hunks and an undo writes back an ascending command - and a run moves a
position by one binary search and the few records at it. A descending run is swept as itself and
never turned round into the ascending run it resembles, because two edits that touch at one byte
do not commute for a position on that byte. The file's size does not enter: ten views of a
million-line file cost each keystroke their carets' count, and a 100 000-hunk replace-all about a
million steps.

**Marks** are the other places every edit moves, at once and inside the command:

```cpp
mark_t add_mark(&editor, mark_description_t { kind, offset, side, begin, end, owner });
bool mark_where(editor, mark, &offset, &begin, &end);   // false once it is gone
void remove_mark(&editor, mark);
```

An **anchor** is a position under `map_offset` with its side - text typed at it leaves it in front
(`before`) or carries it behind (`after`) - and the bytes it watches under `map_range`: when every
one of them is deleted, so is the mark, which is what removes a breakpoint on a deleted line;
watching nothing (`begin == end`) it never dies, which is what a view's top line is. A **range** is
two ends under `map_range` - text written at either end leaves it as it was, inside it grows it -
removed when every byte it named is: a fold. A mark belongs to a caret set (`owner`), and goes when
the set is detached - a view's folds, its navigation stack and its top line go with the view - or to
the editor itself (`owner = {}`): a document's anchors. `editor_set_text` removes every mark.

**Every mark is moved by every command, the acting set's own included** - only the acting set's
carets are placed - through the same sweep the other sets' carets take, so a mark nothing has asked
about for ten thousand edits is where they put it, and no journal is read that could have run out.
The sweep takes the positions in any order, so the marks are not kept sorted; the cost is the marks'
count times a binary search per command. Measured (`text_marks_capacity`, release, the development
machine): one keystroke over ten views of a file, each with four thousand folds, and a thousand
anchors - 41 000 marks - takes about 0.22 ms on average, typed at the top where every mark moves or at
the end where none does, its slowest of two hundred under 0.9 ms (the reading's budget is 1 ms).

**Bridges** are what an answer about an *older* text is placed through - a
provider's tokens, its diagnostics, anything computed from a copy of the text while the text went on
changing:

```cpp
bridge_t begin_bridge(&editor);                                   // from the text as it is now
bool bridge_map(editor, bridge, offset, side, &out);              // an offset then, now
bool bridge_map_range(editor, bridge, &begin, &end);              // false: every byte went, or no bridge
bool bridge_unmap(editor, bridge, offset, &out, &exact);          // an offset now, then; exact = it existed
bool bridge_last_at(editor, bridge, offset, side, &out);          // the last offset then put at or before it
bool bridge_map_untouched(editor, bridge, &begin, &end);          // false: touched since, or no bridge
bool bridge_held(editor, bridge);
void end_bridge(&editor, bridge);
```

A bridge is kept at every command's end, through the same records the marks are moved by, so it
**never runs out**: a formatter's five thousand edits, or a version a slow analysis answers for two
seconds of typing later, are placed as exactly as the last keystroke. **Exact** means it is the
function itself: `bridge_map` answers what `map_offset` folded over every record since answers, on
either side, `bridge_map_range` what `map_range` does, and `bridge_unmap` what `unmap_offset` does,
`exact` included. `bridge_last_at` is the other question back: not where a byte now came from but
the **last** offset then that `bridge_map` puts at or before it - for a place a deleted run collapsed
to, the end of that run, which is what lets a reader of sorted spans search past everything deleted
since rather than walk it. That works because one record's map on one side is three pieces - identity in front
of it, one place across what it deleted, a shift behind it - and pieces that each shift or collapse,
composed, are still such pieces; a map is a sorted list of them, adjacent equal ones merged, read by
binary search. The summary an editor might reach for - "[a, b) became n bytes" - is *not* that
function and is not used: delete [10, 20), insert two bytes at 10, and 20 `before` is 10 one record
after another but 12 by the summary.

**A bridge refused room is ended**. The live map every command's records are folded into is every bridge's,
so a fold refused part way leaves no bridge that can be trusted: every bridge is ended - `bridge_held` false, its
answers false, as for one that has fallen off - and that is said once through `error()`. The edit it followed stands:
the text is right and only the copies the bridges answered for are lost, which their holders already know how to
recover from. A refused `begin_bridge` answers `{}`, said, and every other bridge is as it was.

The records are **the editor's, as the marks see them**: a replacement is one record (`_editor_write`),
so that a place at the far edge of what was replaced goes behind the new text. So a bridge answers
exactly where a mark there is - and, since the buffer journals a replacement as one record too,
where `map_offset` over the journal does.

**Whether a range was touched since**: `bridge_map_untouched` maps a range of the text
then to now only if no byte of it was deleted and nothing written in it, **its ends included** - an edit
that begins at or before its end and ends at or after its begin touches it (Zed's rule), and for an empty
range anything written at its point does. What carries an answer about an older version onto the text
without writing over what the person typed since: a reload's edits (`ui::code_reload`). Answered from the
pieces, exactly and with no journal: every offset from the one before the range to its end shifts alike on
the `after` side, and every offset from its begin to the one after its end alike on the `before` side - in
the frozen map and then in the live one. The two shifts then agree: they differ only where something was
written, which the `before` side refuses. An untouched range keeps its length and
the order of the others.

**One map is kept, whatever is held.** The editor composes one live map at each command's end while
any bridge is held, and none at all while none is; beginning a bridge folds the live map into every
bridge already held and starts it again, so a bridge is its frozen part followed by the live one, and
a read is two searches. A command's records are composed a run at a time where each acts - in a run
going up, each after the ones before it, touching the tail of what they map to; going down, each in
front of the ones after it, touching the tail of what they take - and since composition does not care
how it is bracketed, any order is answered exactly and the run decides only the cost. Measured
(`text_bridge_capacity`, release, the development machine): one command of 10 000 replacements,
last first, costs about 1.4 ms more with a bridge held (4.8 ms against 3.4; 15 001 pieces), and a
keystroke at 500 carets about 0.035 ms more (0.16 ms against 0.12; 501 pieces after 20 keys).
`editor_set_text` ends every bridge: the text it was from is gone.
The code editor's **sources** (`docs/ui.md`) are what holds bridges: a source takes
a snapshot of a document - its version and a copy of its text - and the version's bridge is held until
the source publishes for it or a later one; the language provider's sends are one source among them.

**The versions**: `buffer.version` is the text's. `carets_version(editor, set)` is a set's: it
moves for a command applied for the set that did something, and for an edit made for another set
that moved one of its carets or its preedit - never for options, so a field applying the caller's
options every frame moves nothing. `carets_placed_version(editor, set)` moves only when the set's
carets were **put** somewhere - a command of its own, or the app placing them (`editor_set_carets`,
`editor_set_selection`, `editor_set_text`) - and never for another set's edit that carried them. A
view redraws its carets on the first, reveals its caret on the second (a pane is never scrolled by
typing in another), and caches what depends on the carets and the text (the bracket pair around
the caret) on the set's version and the buffer's.

`copy` is the piece table's original: a field copies, because the caller's array may change
behind the buffer and a piece table's original never may; a large immutable original - a file a
code editor opened - is borrowed instead, which is the whole point of a piece table over one, and
the caller keeps those bytes alive until the next `editor_set_text` or `editor_free`.

A caret is `{anchor, head, desired_x}`; `anchor != head` is a selection and caret 0 of a set is
its primary. **A caret is placed only at the start of a grapheme cluster**: `editor_set_carets` and
`editor_set_selection` clamp each end to the text and move it back to the start of the cluster it is
in, so one asked for inside a UTF-8 sequence, between a letter and its combining mark or between a
`\r` and its `\n` lands before it - text typed there would split it, and inside a sequence would be
invalid UTF-8. The header promised this of `editor_set_selection` while both clamped only to the
length, until restored views began to place carets saved over a text that may have
changed since. Every command goes through `apply`, so the keymap, a test and a scripting caller take
the same door, and every motion has a `select_` twin that moves the head and leaves the anchor.
Commands that need what the view knows take it in `edit_arguments_t`: the text for
`insert_text`, the page height in lines, a `line_layout_t` callback giving the paragraph of a
line and the text it was laid out from (for its hit test), and the time for undo coalescing.

Vertical motion keeps a **sticky column** in `desired_x` so a run down a ragged column comes
back out at the same place. With a `line_layout_t` that column is the caret's x in the view's
own layout and the motion walks **visual** lines, so a wrapped paragraph is stepped through
rather than over, and Home and End go to the ends of the visual line the caret is on; without
a layout the column is counted in **columns** from the line's start - each grapheme its cells
(`grapheme_cells`: a CJK character or an emoji two, a letter one, a control none), a tab to the
next stop of the indentation's tab width - and the motion walks logical lines, which is right
for a field and for a test. So a run down a column of a monospace text keeps to the column the
grid draws it in, and a column inside a wide character lands on its nearer
edge, its middle on the left. (Vertical motion by x through the code view's own paragraphs is
later work.)

The code editor's own commands are `move_lines_up` / `move_lines_down` (every line a
caret touches moves by one and the carets go with it; two carets on one line move it once, a
block against the end of the buffer stays where it is, and the ending moves with the lines when
the last line of the buffer is one of them), `duplicate` (a selection after itself with the copy
selected; a caret without one duplicates its line below and lands on the copy) and `join_lines` (the break and the leading whitespace of the line
below become one space - and nothing at all when either side has no content; a selection joins
every line it spans, and the caret sits where the lines met).

`delete_to_line_begin` / `delete_to_line_end` delete from the caret to that end of its line, never
over the line's break; a selection is deleted instead. **They are every editor's, a single-line
field's too**: Command+Backspace and Command+Delete on macOS, where every text field of the system
has them - in a search field with the caret at its end, Command+Backspace is "clear it" - and
Control+Shift with the same keys elsewhere.

Several carets apply every command in document order with the offsets adjusted as the earlier
ones edit, and overlapping selections merge afterwards. `add_caret_above` / `_below` stack
them by column, `add_caret_at_next_match` takes the primary selection's next occurrence
(the word under the caret when nothing is selected yet, as VS Code does), and a multi-caret
copy joins the selections with the line ending so a paste puts one line back at each caret.

`filter_t` runs on every insertion - typing, a paste, a composition commit - and may decline it
or rewrite it: the digits-and-sign rule of a number field, the upper-casing of a color field.
A declined insertion leaves that caret exactly as it was, **selection and all**: a key the
filter does not want must not be able to empty a field that had its text selected. Its answer
is a `filter_answer_t`: `accepted`, `declined`, or **`refused`** - the filter's own room, had
from the scratch it is handed, was refused - and then the command is refused whole, every caret
as it was, as one the editor's own room refused is. A paste comes in through
`string_from`: the clipboard's text past what a `string_t` holds is refused whole and said,
never its length cut to 32 bits.
`single_line` strips the line breaks out of a paste and makes `insert_newline` a no-op that
returns false, so Enter routes on to the field that decides commit; `maximum_length` trims a
typed or pasted insertion at a cluster boundary, never storing half a character - what a person
sees a capped field do - and **refuses every other edit whole** past it: a replacement, a
proposal, an indent, a comment toggle, a duplicated or moved line, a find's replace-all, which is
asked once for all its matches (one at a time, each was cut mid-word). `read_only` leaves motion
and selection working and refuses every edit without an error.

**Indentation is by columns**. `editor_options_t::indentation` is an `indentation_t
{tabs, width, tab_width}`: a level is `width` spaces or one tab, a tab spans `tab_width` columns (0 is 4),
and every other grapheme one - as the indent guides count them. `= {}` is no indentation, and indent,
outdent and the jump below do nothing. **A shift moves each line by exactly one level of columns**: Tab
over a selection and Shift+Tab rewrite each line's leading whitespace whole, in the indentation's kind -
spaces as that many, tabs as whole tabs and the remainder as spaces - at its columns plus or minus a level
(minus what there is, at most). So the lines of a block keep where they stand against each other - a head
at 4 and its aligned continuation at 6 go to 8 and 10, not both to 8 as VS Code's snap to the next stop
would put them - a minority line takes the file's kind, and alignment under tabs survives (`\t  x`
indents to `\t\t  x`). An empty line inside a block is not indented, a line with no indentation not
outdented, and a selection ending at the start of a later line leaves that line out. **Tab at an empty
caret jumps to the next stop there**, each caret on its own: spaces to the next multiple of a level, or
one tab; a caret with any selection shifts its lines, and Tab never deletes selected text. **Backspace
with nothing but spaces before the caret on its line goes back to the previous stop** of a level, in
either kind of document - one space at least, never past one that is not a space; a tab before the
caret, or no indentation, is one character. Each command is one transaction; a selection's start in its
line's indentation stays where it was. VS Code (`shiftCommand.ts`, `TabOperation`, `deleteLeft` under
`useTabStops`) and Zed (`indent_selection`, `outdent`, `backspace`) were read for it
(`text_indent_columns`).

Two options change what typing does, and both are the editor's rather than a component's
because they change what `insert_text` and `insert_newline` *do* (a field leaves both unset and
is unchanged). `auto_indent` carries the caret's line's leading whitespace onto the line below,
adds one level of `indentation` more when the caret has just opened a bracket `pairs` names, and pushes that
bracket's closer onto a third line at the old indentation when it sits behind the caret - the
shape every editor makes. `pairs` is openers and closers alternating, read as codepoints
(`"()[]{}\"\""` is four pairs, the last with one character on both sides): an opener typed
inserts its closer behind the caret, an opener typed over a selection wraps it and the selection
survives, Backspace between the two takes both, and the closer typed over one **the rule wrote**
steps past it rather than inserting. That last is state the set keeps per caret and every
other command clears - another set's edit included - not a scan of the text, so a `)` the person typed themselves after one of
their own is inserted. The rule is a rule about a keystroke: a paste closes nothing, and it runs
*after* the filter, so a filter that refuses the opener leaves the text alone.

### The records as one change

`edit_span(records, count, old_length, new_length, &span)` folds a run of journal records into the one change they
make: the span of the old text they touched, `[old_begin, old_end)`, and the bytes of the new text that replace it,
`[new_begin, new_end)`. The old text with that span replaced is the new text, byte for byte. This is what an LSP
client sends as its one `didChange` for a version step: the records carry no edit's own bytes, only the final text is
there, and LSP's changes apply in order, each in the text the one before left. The client converts the old span with
`position_at_utf16` over the previous text it keeps.

- O(records), no allocation, 64-bit arithmetic over the 32-bit offsets, any thread.
- **No records** answer an empty span at 0: nothing to send.
- **Records that do not chain are refused, never guessed**: a version that is not one past the one before, a record
  reaching past the text the ones before it left, or records that do not lead from `old_length` to `new_length`.

### Undo

**The history is the editor's**, one for every set, and a transaction is one command's inverse
edits plus the carets either side **of the set it was made for**, which it records (`{}` for an
edit made for no set - an agent's proposal applied with no view). Undone or redone for that set,
its carets come back exactly as they were. Undone or redone for any other set - or for a step
made for no set, or for a set detached since, whose handle is compared and never followed - the
acting set collapses to one caret at the end of the first text the step wrote back in document
order, which is the change. Every other set is moved through the step, the maker included.
Consecutive typing at one caret joins one transaction until a pause longer than
`undo_coalesce_interval`, a motion or a caret change of that set (which end the run whatever the
clock says), another command, or **another set's edit**: two views typing into one document are
two runs however close together, and one step back never takes another view's typing with this
one's. Another set's caret moving does not end this set's run. Deletions join the same way in
their own direction. An edit made after an undo drops the redo history. The pool
is bounded by `undo_limit` bytes with the oldest transactions dropped and the rest rebased.

`editor_group_begin(&editor)` / `editor_group_end(&editor)` make several applies one step back:
every edit between them joins one transaction carrying the carets from before the first and
after the last, however far apart in time and whatever the commands were. Nested groups fold into
the outer one, a group that edited nothing records nothing, and the callers are the components
that assemble one thing a person did out of several commands - a replace-all, the edits a
completion answers with.

**A command is whole with its undo, or not made**. Every command `apply` runs, `editor_replace`,
`editor_apply_diff`, `proposal_apply` and every undo and redo step reserve all they need before they write: the
buffer's room, the history's (its transaction, the carets either side, its records and the pool's bytes), the settle's
workspace, which every other set, mark and bridge is moved through after the write and which therefore allocates
nothing, and the batch's records. A command's own gathering - the text it will type, a moved block, a shifted line, the
single-line strip from the temporary arena - is asked as it is made. So a refused allocation answers false, says so once
through `error()`, and leaves the text, its version, the history (its mark, its steps, its redo), every set's carets
and every mark as they were - a refused keystroke's pending closer still pending. A step is never half replayed. A cut
deletes before it writes the clipboard, so a refused cut leaves the clipboard as it was: it is never a copy that kept
the text. The acting set's own carets need no room - a command leaves it at most as many as it began with, which the
put-backs assert - and an undo step, the one thing that grows it, reserves the carets it puts back.

`editor_undo_mark(editor)` is where the history stands and `editor_revert_to(&editor, set, mark)`
undoes back to it for `set` and drops what was above - a field records a mark when it takes focus and
reverts on Escape. A mark counts transactions, dropped ones included, so it stays meaningful
after the limit has trimmed the history.

### Composition (IME)

The preedit is the set's: one view's IME is not another's. `set_composition(&editor, set, text,
caret_in_text)` shows a preedit at the set's primary caret, `commit_composition` runs it through
the filter and inserts it as one undoable edit, `clear_composition` drops it, and
`editor_composition(editor, set)` reads it. Both answer a bool: a refused `set_composition` keeps the
preedit it had, and a refused `commit_composition` keeps the preedit, the text and the history, so the next commit
inserts it. The preedit is **not in the buffer**, so a field
writing its value back never writes a half-composed word; `editor_line_text(editor, set, line,
allocator, &begin, &end)` is the line as that set's view must draw it, with the preedit spliced in and the byte
range to underline reported. `application`'s `text_editing` and `text_input`
events are delivered here.

### The keymap

```cpp
keymap_t default_keymap(bool multi_line = false);
edit_command_t lookup(keymap, key, modifiers);
```

One constant table: the command modifier is Command on macOS and Control elsewhere, the word
modifier is Option on macOS and Control elsewhere, and macOS also keeps the text system's own
Control chords (A, E, H, D, T) and binds the ends of a line and of the document to the command
key. A field's keymap is the table's prefix and a code editor's is the whole of it, so Tab
moves focus out of a field and indents in an editor; what deletes - a character, a word, to an
end of the line - is in the prefix, a field's as much as an editor's. **A chord with no binding is not consumed
and routes onward**, which is how Escape and Enter reach the field that decides cancel and
commit; the core looks the chord up in the focused editor's keymap and calls `apply` at
`begin`, on the main thread, because declaration never writes state.

### The view's line cache

```cpp
void line_cache_init(&cache, allocator, limit = 0);   void line_cache_begin(&cache);
const paragraph_t *cached_line(&cache, context, editor, set, line, style, options, spans, tokens = {});
const token_t *cached_line_tokens(cache, line, &count);
string_t cached_paragraph_text(cache, paragraph); // what a cached paragraph was laid out from, for the hit tests
// a row of a long line
const paragraph_t *cached_row(&cache, context, editor, set, line, begin, end, last, style, options, tokens = {});
const token_t *cached_row_tokens(cache, line, begin, &count);
const token_t *cached_long_line_tokens(cache, line, version, &count);
bool buffer_long_lines(buffer, length, &lines, &pushed); // every line whose text is longer than `length`, from the feeds;
                                                         // false, said, at a refused push: what it pushed kept, `pushed` counting it
```

Only the lines a view shows are ever laid out. An entry is keyed by the line, the buffer's
version, the wrap width and the style, so an edit invalidates exactly the lines it touched;
`span_provider_t` gives a line its own styles per byte range (a face, a size), called per line
when its entry is built, and a field passes none; `token_provider_t` beside it is the
**highlighter's** seam - syntax tokens are derived data of a line exactly as its paragraph is, so
they are built with it, keyed by the same version, read back with `cached_line_tokens` and never
rebuilt on a scroll. Color is a paint at draw time and not a style, which is why the two seams
are separate. The key is the *buffer's* version, not the set's: a caret moving does not change
a line's layout, and keying on the carets would lay every visible line out again on every arrow
key. A cache is one view's, and that view's set's preedit counter joins the key for the one line
the preedit sits on. Entries are reserved to the limit and never move, so a view may hold one
pass's paragraphs at once - asking for more lines in a pass than the limit evicts what the
pass already holds.

**A row of a long line** is an entry of its own beside the lines (`line_cache_kind_t::row`),
found by the line and the row's first byte: `[begin, end)` laid out alone, the set's preedit spliced in where it
begins inside the row - at a row's first byte that row's, at the line's end the `last` row's. Its tokens are cut
from one more entry per line and version (`line_cache_kind_t::tokens`, read by `cached_long_line_tokens`): the
provider's tokens over the line's own bytes, made once a version for all its rows, and moved to the row's drawn
bytes. A row is keyed on whether it was colored as well, since the highlighter's frontier passing a row laid out
plain is no edit. So the cache holds what is seen: at most `LINE_CACHE_ENTRIES` entries, a row's its kilobyte and
its glyphs - 46.5 KB for a row of ASCII, 11.8 MB for a full cache of rows, measured scrolling a 5 MB line end to end,
and not a byte more by its last row. **`buffer_long_lines`** finds the lines longer than a bound from the pieces'
own line-feed tables in one pass, never reading the text but the byte before a feed where a carriage return decides.

**A refused room is a line not drawn this frame, never a wrong one**. An entry whose room is refused - its
text, its spans or its tokens - is let go whole and the line answered null, as one past the end is; it is built again
when it is next asked. A cache whose own room was refused at `line_cache_init` lays nothing out. `highlighter_ensure`
stops its walk at a refused room with the frontier where it was, so the lines beyond it are drawn plain and asked again,
rather than tokenised from a state a line read as empty would have handed them. (`layout()` itself does not yet answer
a refusal.)

### Capacity (measured by `pyco-base-tests`, reported, not asserted)

On the development machine: a generated one-million-line file of 44 MB loads in about 25 ms;
10 000 random insertions and erasures with a line lookup after each take about 9 ms in total,
the slowest single operation about 0.035 ms; 10 000 keystrokes take about 12 ms and coalesce
into one undo step per typing burst; twenty rounds of typing at 100 carets take about a
millisecond.

## Proposals: an edit written against a version that has moved

An agent reads the file, thinks for three seconds and answers "replace this with that". By the
time it answers the person has typed, and the bytes it named are somewhere else or are no longer
what it read. This is the same problem the editor already solves for a diagnostic, with one more
requirement - a squiggle placed wrongly is wrong for a moment, and an edit placed wrongly damages
the file:

> **A mapped position says where the text went. It does not say the text is still what it was.**
> A decoration needs only the first; anything that writes needs both.

So a diagnostic maps and hopes, and a proposal maps and **verifies**. Nothing in this seam knows
what an agent is: a formatter's output, a refactoring, a patch from version control and a language
server's `WorkspaceEdit` are the same shape and get the same machinery.

A `proposed_edit_t` is one replacement and arrives in one of two forms, because the two kinds of
producer address an edit differently. A **positioned** hunk names `begin` and `end` in the
version's coordinates, which is what an LSP edit, a formatter and a find-and-replace produce. An
**anchored** hunk names no offsets at all and is located by `expected`, which must occur exactly
once - which is what every agent tool produces, because a model that has read a file can quote it
and cannot count bytes in it. `expected` on a positioned hunk is the verification; on an anchored
one it is the address.

`proposal_rebase(buffer, &proposal)` carries the hunks to the present and rewrites the proposal in
place - sorted, resolved, offsets in the buffer's coordinates, version the buffer's. A positioned
hunk goes through the edit journal with `map_range`, the same pass an anchor and a fold take, and
is then checked against `expected`. An anchored hunk is located in the buffer as it stands, which
needs no journal at all. When the journal no longer reaches the proposal's version, a positioned
hunk carrying `expected` falls back to being located the same way: re-asking an agent costs a
model call rather than a lookup, and a replace-all between its read and its write rolls the
journal in a single command. Only a hunk that gave nothing to find it by is `unreachable`, which
is then exactly what the word means.

The verdicts are `applicable` (nothing moved), `moved` (the offsets changed and everything still
verifies), `refused` (the rebase's room was refused, said, and every hunk is as the caller wrote it - never
the status an earlier rebase left, which answered for a buffer that has moved since) and `conflicted`, whose `conflict` says why so that an agent's retry can be written from
it: `edited` (the range maps and the bytes are not what it read), `removed` (an edit took the
whole range out), `missing` (the quoted text occurs nowhere), `ambiguous` (it occurs more than
once, which every agent tool answers by asking for more context) and `overlapping` (two hunks of
one proposal name the same byte). A conflict is reported rather than asserted, because the input
is a model's and an abort is not an answer an app can act on.

`proposal_apply(&editor, set, proposal)` applies a rebased proposal as **one** command - one undo
step, recorded as made for `set` (`{}` for no view), and one move of every set through all of it -
last hunk first so no offset has to be adjusted on the way. It refuses anything not `applicable` or `moved`,
refuses a proposal whose version is not the buffer's, and refuses one that was never rebased - and
that last check cannot be folded into the version: a proposal written against the version the
buffer is *already* at carries a matching version by construction, and that is precisely the case
where verifying `expected` is the only thing standing between a hunk that quoted text it never read
and the file. It is all or nothing; an app that wants per-hunk accept splits the proposal into
one-hunk proposals, which rebase and apply independently and are what a review pane is made of
anyway.

The carets do not move. `editor_replace(&editor, set, begin, end, text)` is the same command for
one replacement, and both *map* every set's carets through what they wrote - the maker's as every
other set's - rather than placing them at what was written - every other command places a caret at what it did, because a person who typed wants to
be where they typed, and an edit arriving from elsewhere under the caret has to leave it alone. A
selection spanning the edit is moved the way a decoration is rather than collapsed.

Several agents need no queue, no lock and no CRDT. Each rebases independently against the present;
the second rebases against a present that already includes the first, so its hunks are moved by
the first's and one that overlapped comes back conflicted. First to apply wins and the second is
told to look again, which is what every version control system and every editor with a language
server in it does. What a CRDT is for is concurrent edits with **no single authority** - two
people on two machines over a network, where neither edit can be refused. An editor has an
authority: the person at the keyboard, and one thread applying to one buffer.

## Conflict regions (git's conflict buttons)

A merge, a rebase, a cherry-pick or a stash that cannot be applied cleanly leaves the file with the conflict written
into it, as whole lines between marker lines:

```
<<<<<<< HEAD                      ours' label
ours' lines
||||||| merged common ancestors   diff3 and zdiff3 only: the base's label
the base's lines
=======
theirs' lines
>>>>>>> feature                   theirs' label
```

`conflicts(text, options, out, capacity, &scan)` finds them. It is one pass over the caller's bytes, with no
allocation, on any thread. Each `conflict_region_t` is in bytes of that text:

- the region from its `<<<<<<<` line to the end of its `>>>>>>>` line;
- each side's lines, breaks included (a side may be empty);
- the four marker lines;
- the three labels, with no `\r`. A label is at most `CONFLICT_LABEL_BYTES` and is cut at its first byte that is not
  UTF-8: a branch name or a commit's subject is a stranger's.

The regions are written up to `capacity` and every one is counted (snprintf's rule), so `count > capacity` says
there are more.

**A marker line** is `git diff --check`'s: at a line's start, exactly `marker_size` copies of its character
(`CONFLICT_MARKER_SIZE`, 7, unless the path's `conflict-marker-size` attribute names another), then white space or the
line's end.

- Nine `<` are not a size-7 marker, so a recursive merge's longer inner markers, inside a diff3 base, read as text.
- **Outside a region only a `<` line counts.** A `=======` setext underline or a `>>>>>>>` quote is text there.
- **Inside one, a marker out of order is damage**: a `<` before the `=`, a `|` or `=` among theirs' lines, a `>` before
  the `=`. So is a region the text never closes. The scan stops there, answering the regions before it with `damaged`
  and the line's byte in `damaged_at`, as git's own reader (rerere) gives such a file up. Nothing is guessed.

`conflict_resolution(text, region, choice, out)` writes the proposal hunks that resolve one region: ours, theirs, or
both in either order. They are written for a `proposal_t` at the version the text was read at (`buffer_text`), and
`proposal_rebase` and `proposal_apply` make them **one undo step**. They are deletions and at most one move:

| choice             | hunks                                                                                          |
| ------------------ | ---------------------------------------------------------------------------------------------- |
| `ours`             | the `<<<<<<<` line; from the base's marker (or `=======`) line through the `>>>>>>>` line |
| `theirs`           | from the `<<<<<<<` line through the `=======` line; the `>>>>>>>` line                        |
| `ours_then_theirs` | the `<<<<<<<` line; the base's lines with their markers, through `=======`; the `>>>>>>>` line   |
| `theirs_then_ours` | from the `<<<<<<<` line through `=======`; the `>>>>>>>` line replaced by ours' lines           |

Every byte removed is a hunk's `expected`, so a removed part typed into since is `conflicted` and nothing is written.
The side kept is in no hunk, so what was typed there stays. The hunks' text and `expected` are views into the text
scanned: the caller keeps it until the apply returns. What git answers around them is `pyco_git.h`'s: the unmerged
files (`status`), each stage's bytes (`blob`), and a file marked resolved (`stage`).

## Languages: the descriptor, the scanner and the highlighter

The static half of a language - how a line tokenises, how it comments, what brackets it has - as
data an app fills in for its own format. pyco base ships descriptors for the two
languages it owns and a declarative scanner for everything else; a language with a real lexer
points `tokenize` at that instead. It lives in `text` rather than in `ui` because a token cache
over a buffer is a text concern with a headless test, and because a minimap, a log view and a
diff view want the same cache with no `ui` in sight.

```cpp
enum class token_kind_t { plain, keyword, type, function, variable, parameter, field, constant, number,
                          string, escape, comment, documentation, operator_token, punctuation, bracket,
                          preprocessor, attribute, label, error,
                          heading, emphasis, strong, link, link_target, code, quote, // markup's
                          count };
struct token_t { uint32_t byte_begin, byte_end; token_kind_t kind; };
typedef uint32_t (*tokenize_t)(const void *user_data, string_t line, uint32_t entry_state, token_t *tokens, uint32_t capacity, uint32_t *count, state_table_t *states);
// a pure function of its arguments: any thread, each caller with its own states table; writes nothing but its outputs
struct state_table_t { allocator; strings; };              // the highlighter's: what a state names that does not fit in it
uint32_t state_intern(state_table_t *table, string_t bytes); // the same bytes, the same id, never 0
string_t state_bytes(const state_table_t *table, uint32_t id);
void state_table_clear(state_table_t *table);                // every id let go
void state_table_free(state_table_t *table);                 // and its memory; = {} is usable, the default allocator taken

struct language_string_t { open; close; escape; counted; flags; };  // STRING_MULTI_LINE | STRING_DOUBLED | STRING_SHORT
struct language_spec_t { keywords, types, functions, constants (sorted tables); line_comment;
                         block_comment_open / _close; string_delimiters; string_escape;
                         multi_line_strings; preprocessor; attribute_prefix; case_insensitive;
                         string_forms, string_form_count; line_comment_alternate;
                         line_comment_after_blank; block_comment_nests; block_comment_counted;
                         variable_prefix; };
uint32_t spec_tokenize(spec, line, entry_state, tokens, capacity, &count, states = nullptr);

struct language_t { name; extensions; tokenize; tokenize_user_data; line_comment;
                    block_comment_open / _close; pairs; brackets; indent; completion_triggers;
                    signature_triggers; auto_indent; fold_by_indentation; aliases; };
const language_t *language_plain();  language_psl();  language_pdoc();
const language_t *language_for_path(path, languages, count);
const language_t *language_named(string_t name, languages, count); // by name or alias: a fence's info string, a byte range
```

**A lexer is a pure function of its arguments**: it may run on any thread, each caller with its own
`state_table_t`, and it writes nothing but its outputs - the tokens, their count and the table it is handed. A markdown
view lexes its fences on a worker; pyco base's own lexers (`spec_tokenize`, pdoc's) read their arguments and `const`
tables alone, and a language an app adds must too. The case `text_lexers_threads` runs psl, pdoc and plain on two
threads at once against one run on one, and the TSan gate runs it.

**A state is a value, compared with `==`**: the highlighter's walk stops where a
recomputed exit state equals the stored one, so two equal states must mean the same for every line
below. What does not fit in four bytes - C++'s raw string delimiter, which `)x"` must match and `)y"`
must not - is interned in the highlighter's `state_table_t` and its id kept in the state: exact,
where a hash would make two states equal that mean different things. The table is cleared wherever
the states are (a resynchronisation, another language, another bound) and kept through a splice,
whose states name what it holds. A lexer that keeps nothing there never touches it.

**What a lexer is built from** is public, so an app's real lexer - pointed at by `tokenize`
- is made of what pyco base's own are:

```cpp
constexpr bool is_digit(char);  is_identifier_start(char);  is_identifier_byte(char);  is_line_space(char);
bool word_table_contains(table, count, word, case_insensitive = false); // by bisection: sorted tables
bool word_table_sorted(table, count, case_insensitive = false);         // what an app asserts of its own once
struct token_writer_t { token_t *tokens; uint32_t capacity; uint32_t *count; bool full; }; // = {} is a full writer
void token_write(token_writer_t *writer, uint32_t begin, uint32_t end, token_kind_t kind);
```

`is_identifier_start` takes any byte past ASCII, so a UTF-8 name is one word; a language that wants `$`
or `-` in one adds it itself. A lexer opens a writer on what `tokenize_t` handed it -
`{tokens, capacity, count}` - and appends in order; past the capacity the rest of the line is plain.

**A byte no token covers is `plain`.** That is the whole convention: a scanner emits tokens for
what it recognises and leaves the gaps alone, which is what the renderer's paint runs want (an
unset paint is the base paint) and what keeps an ordinary line down to a handful of tokens.
Tokens are sorted and never overlap, which is exactly what `ui::add_text`'s runs require.

A descriptor is **shared and immutable**: an app builds one in static storage and points a
document at it. Nothing is copied and nothing is registered. `token_kind_t` is the union of what
a syntax theme names - a language uses what it has, and a provider's token layers speak the
same enum, so an identifier a lexer could only call `plain` is upgraded to `type` or `function`
later without a second vocabulary.

The **spec scanner** does identifiers against the four word tables (searched by bisection, so
they must be sorted - checked with an assert where a language is bound), numbers in the C forms
with their suffixes, strings whose escapes are `escape` tokens inside them, both comment forms
with the block one threaded through the state, a preprocessor directive (the sigil and its word;
what follows is ordinary code, so the path in an `#include` is still a string), an
`attribute_prefix` word (`@vertex`, and only the word - `@uniform(0)`'s parentheses are code),
and the operators, brackets and punctuation. A string that does not close on its line is `error`
unless `multi_line_strings` says it may run on. The state threaded line to line is: 0 outside
everything, 1 inside a block comment, 2 + n inside the string the nth delimiter opened.

**What a language needs beyond one delimiter**, each a field a language sets, zero
as before:
- **String forms** (`string_forms`, at most `SPEC_STRING_FORMS`): an opener and a close of any bytes, the form's own
  escape (0 for a raw string) and flags. They cover triple quotes, a template's backtick, a prefixed string (`r"`, `@"`,
  `b"`), and SQL's and C#'s doubled close (`STRING_DOUBLED`). `STRING_MULTI_LINE` lets one run on, else an unclosed one
  is `error`. A `counted` byte stands for a run of it, none to `SPEC_RUN_MAXIMUM`, matched in the close: Lua's `[==[ ]==]`,
  Rust's `r##"…"##`. `STRING_SHORT` holds one character, its close right after it, or one escape closed within
  `SPEC_SHORT_BYTES`; else its opener is read on as code: Rust's `'a'` and `'\n'` beside a lifetime `'a`, and never the
  `'a>(x: &'` between two lifetimes. The longest opener that matches is taken, before the delimiters and before a word, so
  `r"` is a string and never the word `r`.
- **Comments:** the block opener is tried before the line comment, so Lua's `--[[` and CMake's `#[[` open a block.
  `block_comment_counted` counts it as a form does, `block_comment_nests` closes `/* /* */ */` at the second close
  (Rust, Swift, Kotlin) to `SPEC_COMMENT_DEPTH`, `line_comment_alternate` is a second line comment (INI's `#` beside
  `;`), and `line_comment_after_blank` takes one only at a line's start or after a blank (a shell's `#`, never `$#`).
- **`variable_prefix`:** `$name`, `${…}` to its `}` on the line, and `$` before a digit or one of `@#?*!$-` - one
  `variable` token each.
- **The state** is still four bytes: its low byte where the line ended (64 + n inside the nth form), the next a counted
  run's length, the third a nested comment's depth. A spec that sets none of these makes only the values it made
  before. A state naming a form the spec does not have reads the line as code (`text_spec_forms`).
- **Not done**, said rather than half done: a heredoc (its tag needs more than four bytes), interpolation inside a
  string (`${}`, `{x}`) and a regex literal.

**The built-in descriptors.** `psl` is a spec whose words are the shader compiler's own - the
tables it rejects a declaration against and looks a call up in - written into
`pyco_base/src/text/psl_keywords.h` by `pyco-shaderc --keywords` and committed, because
libpyco-base cannot link libpyco-shaders; a `pyco-shaders-tests` case checks the committed
header against those tables, so an editor and the compiler cannot disagree about what a word is.
`pdoc` is a hand tokeniser, because the document format's lines are classified by their first
character rather than by their words: a record header's type is `type` and its name `label`, a
key is `field`, a block row is `string` (or `constant` when it is base64), a comment is
`comment`, and a `|` row that follows anything but an attribute with an empty value or another
row is `error` - which is what a person editing one wants to see before they save. `plain` has
no tokeniser at all.

### The highlighter

```cpp
bool highlighter_init(&highlighter, allocator, language);   void highlighter_free(&highlighter);  // false: its table refused, nothing held
void highlighter_set_language(&highlighter, language);      // drops every state
bool highlighter_ensure(&highlighter, buffer, line, budget = 0);   // false: `line` is not chained yet
void highlighter_tokens(highlighter, line, line_text, tokens, capacity, &count);
```

Monaco's watermark scheme with **four bytes per line**: the lines below a frontier are chained
from line 0, each tokenised from the state the one above it ended in, an edit pulls the frontier
back to the line it touched, and the ensure walk advances it again - stopping the moment a
recomputed exit state equals the one already stored, because the chain below it is then provably
unchanged. An edit on a stateless line is one line of work; an edit that opens a block comment is
as much work as the comment is long. PycoEditor's scheme without its per-line token lists: the
tokens themselves are produced on demand for the lines a view shows, into its line cache beside
their paragraph.

The states are **spliced, not dropped**: an edit that nets n lines moves the array's tail by n,
read straight from the edit journal's `removed_lines` / `inserted_lines` (`map_line` answers for
one position, which is not the same question). A watermark that has fallen off the journal, and a
change of language, both resynchronise from 0 - the same code path as the first frame.

The walk is **budgeted**: `highlighter_ensure` takes a number of lines and returns whether it
reached the one asked for, so a jump to the end of a million-line file costs a bounded amount per
frame and the view draws what is beyond the frontier plain until it catches up. The default is
`text::HIGHLIGHT_BUDGET_LINES`. At a million lines the states are four megabytes and the tokens
are whatever the viewport holds.

## Providers: what a language brings

A `language_t` says what a word *looks* like. A **provider** says what it means. It is the seam
an app writes for its compiler, its checker or its language server, and it lives here rather
than in `ui` because it is about a text and not about a view of one: a validator with no window
open uses the same struct.

```cpp
struct language_provider_t
{
    void *user_data;
    bool (*analyse)(void *, const analysis_request_t &); // true: taken; false: could not be, freed and said
    uint32_t (*diagnostics)(void *, uint64_t document, const diagnostic_t **, uint64_t *version);
    bool (*hover)(void *, uint64_t, uint32_t at, hover_t *, uint64_t *version, allocator_t *scratch);
    bool (*definition)(void *, uint64_t, uint32_t at, location_t *, uint64_t *version, allocator_t *scratch);
    uint32_t (*completions)(void *, uint64_t, uint32_t at, string_t prefix, completion_t *, uint32_t capacity, uint64_t *version, allocator_t *scratch);
    bool (*resolve)(void *, uint64_t, uint64_t resolve_key, completion_t *, uint64_t *version, allocator_t *scratch); // the highlighted row, late
    bool (*format)(void *, uint64_t, uint32_t begin, uint32_t end, proposed_edits_t *, uint64_t *version, allocator_t *scratch);
    bool (*rename_range)(void *, uint64_t, uint32_t at, uint32_t *begin, uint32_t *end, uint64_t *version, allocator_t *scratch);
    bool (*rename)(void *, uint64_t, uint32_t at, string_t name, proposed_edits_t *, uint64_t *version, allocator_t *scratch);
    bool (*code_actions)(void *, uint64_t, uint32_t begin, uint32_t end, code_action_t *, uint32_t capacity, uint32_t *count, uint64_t *version, allocator_t *scratch);
    void (*run_action)(void *, uint64_t, uint64_t key);
    bool (*signature)(void *, uint64_t, uint32_t at, signature_t *, uint64_t *version, allocator_t *scratch);
    uint32_t (*tokens)(void *, uint64_t, token_layer_t layer, const token_span_t **, uint64_t *version);
    uint32_t (*fold_ranges)(void *, uint64_t, const fold_range_t **, uint64_t *version);
    void (*close)(void *, uint64_t document);
};
```

**Any entry may be null**, and a provider with `diagnostics` alone - a checker - is a whole
provider: the editor offers only what is answered, so no completion popup opens for one without
`completions`. `ui::set_code_provider(document, &provider)` attaches one to a `code_document_t`.

**Token layers**: `tokens` publishes a layer - `token_layer_t { syntax, semantic }`,
each at its own version - as `token_span_t { begin, end, kind, modifiers }`, sorted and not
overlapping, in **bytes** of the version it was computed for, the array read where it lies until
that layer's next publish. `modifiers` are `TOKEN_MODIFIER_*`, LSP's standard set. Unlike the other
answers a layer is placed through a **bridge** (above), not the journal, so it is never dropped for
the edits since: the view draws the lexer's tokens with the syntax layer and then the semantic one
over them per character (`docs/ui.md`).

### The two rules

**Bytes of the version.** Every place a provider names in the document - a diagnostic's `begin`
and `end`, a fold range, a hover's word, a definition here (`location_t::offset`) - is a byte of
the text it analysed, and every live question is asked at one. The conversion
from a line and a column is the provider's, because the text is: it was handed a copy, it keeps it
to answer questions about it, and an LSP client keeps every version's text anyway. The arithmetic
is three calls over that text:

```cpp
bool line_starts(string_t text, list_t<uint32_t> *out);                          // 0, then one past each line feed; false, said, refused
uint32_t offset_at(string_t text, const list_t<uint32_t> &starts, position_t at); // a column past its line clamped before the break
position_t position_at(string_t text, const list_t<uint32_t> &starts, uint32_t offset);
// ... the column in UTF-16 code units, a language server's unless it agreed to bytes
uint32_t offset_at_utf16(string_t text, const list_t<uint32_t> &starts, position_t at);
position_t position_at_utf16(string_t text, const list_t<uint32_t> &starts, uint32_t offset);
```

**UTF-16 columns** are counted as a peer counts the text it was sent:
- a codepoint past U+FFFF is two units, and every other codepoint one;
- a byte that is not UTF-8 is one unit, since `decode` reads such a byte alone as U+FFFD and that is what json's
  writer sends in its place;
- a column between a surrogate pair's two units lands at the codepoint's start, never inside its bytes;
- a column past the line's end clamps before its break, as `offset_at`'s does, "\r\n" included;
- an offset inside a sequence counts the units before the codepoint holding it.

Each call walks its line from the start to the column, with no allocation. The case is `text_line_positions_utf16`.

**A language server's semantic tokens** turn into a provider's semantic layer through three calls:

```cpp
void semantic_legend(const string_t *types, uint32_t type_count, const string_t *modifiers, uint32_t modifier_count, bool utf16, semantic_legend_t *out);
bool semantic_decode(const semantic_legend_t &legend, string_t text, const list_t<uint32_t> &starts, const uint32_t *data, uint32_t count, list_t<token_span_t> *out);
bool semantic_apply(const uint32_t *previous, uint32_t previous_count, const semantic_edit_t *edits, uint32_t edit_count, list_t<uint32_t> *out);
```

- **`semantic_legend`** resolves the server's legend once, at `initialize`.
  - LSP's standard types map to the lexer's kinds: the type names to `type`, `method` to `function`, `property` to
    `field`, `enumMember` to `constant`, `macro` to `preprocessor`, `decorator` to `attribute`, and so on.
  - Its ten standard modifiers map to `TOKEN_MODIFIER_*`.
  - A name pyco base does not know is `plain`, so its tokens are dropped and the lexer's color shows. The same goes
    for a type past `SEMANTIC_LEGEND_TYPES`.
  - `utf16` is false only when the server agreed to the "utf-8" `positionEncoding`.
- **`semantic_decode`** reads the server's numbers against the text **of the version the request was sent at**, never
  the buffer as it is now. The client keeps that text to send its changes: it is the `analysis_request_t::text` it was
  handed. `starts` is `line_starts` of it. The spans are published at that version, and the editor places them
  through what was typed since.
- **The numbers are a stranger's,** and the editor reads a layer every frame without checking it. So what comes out
  is sorted, apart and inside the text, never splits a UTF-8 sequence, and has a kind that is an enumerator other
  than `plain`:
  - a count that is not a multiple of five, or is past `SEMANTIC_TOKENS_NUMBERS`, is refused whole, said, with `out`
    empty;
  - the running line and start are summed in 64 bits, and a line past the last ends the walk;
  - a start past its line, an empty token, and a type past the legend are dropped;
  - a length past its line stops before the line break, so a token over several lines keeps its first;
  - a token that begins inside the last one begins at its end;
  - a UTF-16 column between a surrogate pair's halves begins at the codepoint and ends past it;
  - a line table that is not the text's own puts spans in the wrong places, but never outside the text or out of
    order.
- **The cost:** two cursors walk each line forward, so the decode is linear in the text and the numbers, whatever they
  say.
- **`semantic_apply`** applies a `full/delta` answer's edits to the previous numbers (the last answer's, kept with its
  `resultId`), and the result is then decoded whole.
  - The edits are taken in their order: sorted, apart, and inside the previous numbers.
  - Anything else, or a result past the cap, is refused, and the provider asks `full`.
- The cases are `text_semantic_decode`, `text_semantic_bounds` and `text_semantic_delta`.

## Regular expressions

A pattern is compiled once (`regex_compile(pattern, flags, allocator, &regex, &error)`, freed by `regex_free`) and then
searched with. The engine is a Pike VM over a Thompson program: there is no backtracking, so a search's time is linear in
the text whatever the pattern, and its memory is the program's.

- **The pattern is a stranger's** - a person types it into find in files - so every bound it can reach is checked at
  the compile, and refused in words: `regex_error_t` holds the byte where it went wrong and a sentence for a person. A
  refused pattern is not a failure of the program, so nothing is logged; a refused room is.
  - Its bytes: `REGEX_PATTERN_BYTES` (4096).
  - The program once every counted repeat is written out: `REGEX_PROGRAM_INSTRUCTIONS` (10 000). Counted in 64 bits
    before anything is emitted, so `(a{1000}){1000}` is refused without reaching memory.
  - A counted repeat: at most `REGEX_REPEAT_MAXIMUM` (1000), RE2's.
  - Groups nested: at most `REGEX_NESTING` (100). The parser recurses with the depth counted, and refuses the group past
    it before entering it.
  - Groups reported: the first `REGEX_CAPTURES - 1` (31). The rest still group and match.
  - The compile's own work: at most `REGEX_COMPILE_VISITS` (2^22) node visits, writing the program out. What emits
    nothing - `(?:)`, a repeat of it - is no part of the program and is never visited, so each visit emits or leads
    through a group to what does. The visits are `regex_t::compile_visits`.
  - The words echo the pattern with its control characters, and its bytes that are not UTF-8, made '?'.
- **The syntax is RE2's**, the one VS Code's users type:
  - literals, `.`, classes `[a-z]`, `[^...]`;
  - `\d \w \s` and their negations, and `\p{L}` / `\P{...}` over Unicode's general categories by short name (`Lu`,
    `Nd`) or group (`L`, `N`), and `Any`;
  - the escapes `\t \n \r \f \v \a \0 \xHH \x{H...}`, and any escaped punctuation character;
  - the anchors `^ $ \A \z \b \B`;
  - groups `( )`, `(?: )`, `(?<name> )`, `(?P<name> )`;
  - `|`;
  - `* + ? {n} {n,} {n,m}` and their lazy forms;
  - the flags `(?i) (?s) (?m)`, turned off with `-`, for the rest of the group or scoped as `(?i: )`.
- **Refused, by name**:
  - what needs backtracking: backreferences `\1` and `\k<name>`, lookahead and lookbehind, atomic groups, possessive
    quantifiers, recursion and conditionals;
  - `\K`, `\Z`, `\Q...\E`, octal, `(?#...)`, POSIX `[:alpha:]`, and scripts in `\p{...}`;
  - an unknown escape, an unclosed group or class, a `)` with none open, a range running backwards, a quantifier on
    nothing or on a quantifier, two groups of one name.
  - A `{` that counts nothing (`x{`, `x{a}`) is a literal, RE2's rule.
- **Lines**:
  - `^` and `$` are a line's start and end (`$` before a "\r\n" too), and `.` takes anything but a line feed.
  - `REGEX_DOT_ALL` (`(?s)`) lets `.` take it, and `REGEX_TEXT_ANCHORS` (`(?-m)`) makes `^` and `$` the text's.
- **Case**: `REGEX_IGNORE_CASE` (`(?i)`) compares by the simple fold, a code point whose full fold is one code point. So
  `É` is `é`, and `ß` is not `ss` (RE2's rule).
- **Words**: `\w` and `\b` are `is_word_character`'s, the editor's word. `REGEX_WHOLE_WORD` is plain find's whole-word
  rule, so the toggle means the same with a pattern and without.
- **A byte that is not UTF-8**, in the pattern or the text, is read as `decode` reads it: alone, as U+FFFD.
- **Checked once:** every index the program holds is checked at the compile, once: a split's or a jump's target inside
  the program, a save's slot inside the captures', a class and its ranges inside theirs. So the VM indexes without a
  check. A program that fails it is refused, never run.
- **Searching** (`regex_find` over a string, `buffer_regex_find` over a piece table):
  - **What runs:** a compiled pattern runs in a `regex_scratch_t`, made once for it (`regex_scratch_make`) and reused.
    It holds the VM's two thread lists, their capture slots and the closure's stack, sized by the program: a few
    megabytes at most for the largest program (a `static_assert` holds the bound under 8 MB).
  - **Sharing:** a search allocates nothing. A pattern is read-only, so threads may share it, each with its own scratch.
  - **The answer:** the leftmost match, first by the pattern's preferences: `a|ab` over "ab" is "a", and `a+?` takes one
    (Perl's answer, and VS Code's). Its groups are reported, a group that took no part as `REGEX_NONE`.
  - **The window:** `text::find`'s, through `find_options_t`. A match begins at or after `from` and ends by `to`.
    `backwards` is the last of the matches a forward walk from the start finds that begins before `from`.
  - **Empty matches:** an empty match is a match. A walk over every match goes on from one's end, or a code point on
    from an empty one.
  - **Case and whole word** are the compile's flags. Given to a search, they are refused.
  - **Time:** the VM steps a code point at a time and keeps each place of the program at most once a step, so a search
    visits at most (code points + 1) x the program x a small constant. `scratch.steps` says how many it took, which is
    what a walk in budgets counts.
  - **A thread** begun more than `REGEX_MATCH_BYTES` (1 MB) back dies, so `.*` over a minified file never holds a match
    open for ever. It is also the most a walk's budget reaches past its end.
    - A Pike VM keeps one thread a place of the program, the earliest begun, standing for every later start that reached
      the same place. So the thread that dies takes those starts with it, and the search begins again past where it
      died.
    - A match longer than the bound is not found whole, and what is found is within it.
  - **The prefix:** where every match begins with a literal (case kept, at most `REGEX_PREFIX_BYTES`), the search skips
    to its occurrences with `find` or `buffer_find`, and the VM runs only from there.
  - **A piece table** is read where it lies, chunk by chunk. A code point across two pieces is read whole, and nothing
    is copied.
- **A search in steps**, for a walk that must spend a frame's allowance and no more:
  - `regex_search_begin(regex, &scratch, from, options)` begins it, as `regex_find` begins one (forward only);
  - `regex_search_step` / `buffer_regex_search_step(..., allowance, &match)` takes it up again with an allowance of the
    VM's steps, answering `found`, `none` or `paused`;
  - paused, its threads stay in the scratch beside the lists it already holds (the reader's place, the code point
    before it, which list is current and how many it holds, whether a match is held), and the next step goes on from
    there. A walk over a file therefore reads it once, whatever the pattern;
  - a step takes at least one code point, so even an allowance of 0 makes progress, and passes its allowance by at most
    one code point's work, about three times the program;
  - a step refuses a scratch that was not made for the pattern it is handed (a freed pattern compiled anew can have the
    old one's address), and the search ends;
  - it answers what one `regex_find` would at any allowance (`text_regex_paused`, down to one step);
  - one search a scratch: begun again, the paused one is dropped, as it must be when the text changes;
  - `regex_scratch_t::settled` says how far a paused search has settled: no match begins before it but one under way.
  - `regex_find` is a begin and one step with no allowance.
- **A replacement** (`regex_expand(regex, replacement, subject, match, &out, &error)`):
  - `$1` to `$99`, with two digits where they name a group and else one (JavaScript's rule, VS Code's);
  - `${2}`, `${name}`, `$&`, `$0`, `$$`, and `\n`, `\t`, `\\`;
  - a `$` that names no group is written as it stands, and a group that took no part writes nothing;
  - **case**, of what the groups and the text write after it:
    - `\u` and `\l` change the next code point to upper or lower;
    - `\U` and `\L` change every one until `\E` or the end, and a `\u` or `\l` over them changes its one;
    - `\E` with none open, and an escape at the end, write nothing;
    - upper is `simple_uppercase`, and lower is the simple case fold where that is one code point and not an uppercase
      letter. Each is one code point to one, so `ß` (whose uppercase is "SS") stays itself, and Cherokee (which folds
      to its capitals) is left as it is by `\L`;
    - a byte that is not UTF-8 is written as it was, and a backslash before anything else is written as it stands;
  - past `REGEX_REPLACEMENT_BYTES` (64 KB), counted after casing, or with ends outside the subject, it is refused whole,
    with nothing written.
- **The cases:**
  - `text_regex_compile`;
  - `text_regex_find`;
  - `text_regex_buffer`: the piece table against the string, at every place, with code points, "\r\n" and words cut
    across pieces;
  - `text_regex_bounds`: the classic blow-ups over 100 KB, in steps counted, never timed; the match bound; the prefix;
  - `text_regex_expand`;
  - `text_regex_differential`: the VM against a backtracker over random patterns, four fixed seeds.

The id a provider is handed for a document - `analysis_request_t::document`, every query's `document` - is public as
`ui::code_document_identity(document)`: 0 with no provider, the same while the provider stays. It is what an app
names a document's file by to its provider, the frame after `set_code_provider`.

A place in **another** file stays a line and a column (`location_t::position`): that text is the
app's, not the editor's.

**Versions are the contract.** Every query answers from the provider's *last published* analysis
and reports the version it was computed at. The editor places the answer through a **bridge** from
that version to the present, exactly as it moves a mark: a diagnostic reported against
version 40 while the buffer is at 47 is moved by whatever was edited between them, however much,
and dropped when the text it named is gone. **A provider is never asked to be current.** The editor
keeps a bridge for each of the last `ui::ANALYSIS_VERSIONS_HELD` versions sent and nothing of their
text but its length, so an answer about a version it never sent, or one past that window, is left
out rather than placed somewhere plausible.

**Nothing blocks.** `analyse` is handed a *copy* of the text, which the provider may give to a
worker and return at once; `free_analysis_request` releases the copy and the records when the
provider is done with them. The editor debounces a change (`code_editor_options_t::analysis_delay`, 0.3 s
by default) - never the first look: a provider set and a text replaced whole (a load, a reload) are
asked at once, so a file whose colors are its provider's opens colored - and does not
call `analyse` again until the version of the previous call has been
published - so a provider that takes two seconds is asked every two seconds, not every 300 ms.
**`analyse` answers whether it took the request**: `true`, and its analysis is published at that
version, inside the call or later; `false` when it could not hold it - a refused room, a service ending - having said
why and freed the request all the same. The editor marks nothing sent for a `false` and sends that version again at its
next look, as it does for a send whose own room it was refused; a provider that drops a request and answers `true` is
waited on until it publishes. The request is the provider's to free either way.
The published version is read from whichever of `diagnostics` and `fold_ranges` the provider has;
one with neither publishes nothing the editor could wait for, so its calls are paced by the delay
alone. A provider publishing from a worker publishes a whole result set at once - a pointer swap
under its own lock, or `jobs::run_on_main` - never a half-written list.

`edits` in the request is what happened since the previous call, so an incremental analysis can
be incremental; null means "everything changed" (the journal ran out, or the text was replaced).

### The two shapes of answer

`diagnostics` and `fold_ranges` are **published**: the provider hands over a list in bytes of its
version and the editor places it through that version's bridge. `hover`, `definition`, `completions` and `signature` are the
other shape - a question about a *place*, asked now - so they need the mapping the other way
round, because the place is in the text as it is and the analysis is about the text that was sent.
They are asked in the **version acknowledged** - the text of the last `analyse` call, once the
provider has published a list at that version, or at once for a provider with neither list - and
in nothing before the first acknowledgement. So a provider with fold ranges alone, or with neither
list, is asked them as one with diagnostics is; and **a provider that analyses elsewhere publishes a
list, an empty one included**, or it is asked about the text it was last sent whether its analysis
of it has finished or not.
`bridge_unmap` through the acknowledged version's bridge is that direction - the caret's byte now,
as a byte of the text the provider holds, is what it is asked at - and its `exact` flag is what
tells the two kinds of question apart: "what is this word?" (hover, definition) needs an exact preimage, because a provider knows
nothing about text that did not exist when it looked and answering about the word next door is
worse than answering nothing; "where in the structure am I?" (completion, signature help) does
not, because the caret is inside what was just typed by definition.

A live answer lives in the **`scratch`** the query was handed and no longer. A provider that
writes one into storage of its own has to keep it alive past the next analysis, and the editor
has no way to say when it is done with it.

### A completion item (B7)

```cpp
struct replacement_t { uint32_t begin, end; string_t text; }; // bytes of the version an answer reports
struct completion_t
{
    string_t label, detail, insert;        // insert unset = label
    completion_kind_t kind;
    int32_t sort_bias;                     // higher first among equal scores
    string_t filter;                       // what the typed word is scored against; unset = label
    string_t sort;                         // among equal scores and biases, by bytes; unset = label
    bool has_edit;
    replacement_t edit;                    // replaces a range of its own instead of the word typed
    const replacement_t *additional;       // elsewhere in the document, one undo step with the item
    uint32_t additional_count;
    string_t commit;                       // characters that accept the chosen row, then are typed
    uint64_t resolve_key;                  // not 0: `resolve` is asked for it while it is highlighted
    string_t documentation;                // plain text, carried; no pane shows it yet
};
```

An item of a label alone is what it always was: inserted over the word being typed. The text is plain, with no
snippet field: a client tells its server it takes no snippets.

- **filter and sort.** The typed word is scored against `filter` where it is set, which decides whether the row shows
  and where; its label's letters are then lit only if the label matches too. Equal scores go by `sort_bias`, then by
  `sort` (the label where it is unset) by bytes, then by the label.
- **edit.** It is placed through the bridge of the version the answer reports: its start before what was typed at it,
  its end after, so letters typed since at the word's end are taken with it (`->fi` with `e` typed since becomes
  `.field`, never `.fielde`). It is taken where it then holds the caret on the caret's line. Where it does not - the
  caret outside it, or its version no longer held - `edit.text` replaces the word typed, as `insert` would. Placed
  across a line break, the item is left out.
- **additional.** Edits elsewhere, an `#include`, in bytes of the same version (or of `resolve`'s). Each is taken
  only where nothing touched its range since (`bridge_map_untouched`). One that was touched drops **the whole item**:
  nothing is written, the list stays, and the view's event says `edit_status_t::conflicted`. Half an import is worse
  than none.
- **One undo step.** The item's text and its additional edits are one proposal, rebased at the present and applied all
  or nothing (`proposal_apply`). No pair rule watches it, so an insertion ending in `(` gets no `)`. The caret goes after
  the item's text. `code_editor_event_t::outcome` says what happened: `applied`, `conflicted`, or `refused` (the
  editor's filter, its maximum length, a refused room).
- **commit.** Typing one of these while a row is chosen accepts it, then types the character: `(` after `printf`
  gives `printf(`. A character the chosen row does not list is typed as it would be.
- **resolve.** A poll, as the live questions are: asked for the highlighted row's `resolve_key` each frame it stays
  highlighted, false while not yet answered. Its `detail`, `documentation` and `additional` replace the row's own
  where set. A row accepted before its answer is what it had.

**Bounded, never cut.** A string past `ui::COMPLETION_TEXT_BYTES` (4096; the documentation's is
`COMPLETION_DOCUMENTATION_BYTES`, 16384), more than `COMPLETION_ADDITIONAL_EDITS` (16) additional edits, a commit
character that is not printable ASCII or more than `COMPLETION_COMMIT_BYTES` (8) of them, a range that ends before it
begins, or edits overlapping one another: the item is **left out** and counted, and one
`diagnostic_kind_t::invalid_completion` a frame says how many. A late answer past one is left out the same way, the
row as it was. `MAXIMUM_COMPLETIONS` (256) holds as before. The case is `ui_code_completion_items`.

### The questions that answer with edits (B4)

```cpp
struct file_edit_t { const char *path; range_t range; string_t text; };            // another file's: the app's
struct proposed_edits_t { const proposed_edit_t *edits; uint32_t count; const file_edit_t *elsewhere; uint32_t elsewhere_count; };
enum class action_kind_t : uint32_t { other = 0, quick_fix, refactor, organize };
struct code_action_t { string_t title; action_kind_t kind; bool preferred; proposed_edits_t edits; uint64_t key; };
```

A formatter, a rename and a code action answer with a change to the text: proposal hunks (`proposed_edit_t`) in bytes
of the version the answer reports, `expected` filled from that version's text, which the provider holds.
- **Each is a poll**, as `resolve` is: false while not yet answered. It is asked again every frame with the arguments
  it was first asked with (bytes of the version acknowledged then), until it answers or `ui::CODE_QUESTION_SECONDS`
  (5) pass.
- **`format`** formats `[begin, end)`: the whole text, the selection, or the caret's line.
- **`rename_range`** answers the symbol at `at`; an empty range is "nothing to rename there". **`rename`** answers
  the edits for `name`: at most `ui::RENAME_NAME_BYTES`, with no line break.
- **`code_actions`** writes at most `capacity` (`ui::CODE_ACTIONS`, 64) actions and their number. An action with a
  `key` is run by the provider (`run_action`), and what it changes is the app's.
- **Applied as one undo step, all or nothing**: rebased by `proposal_rebase` (through the journal, or found by
  `expected` past it) and written by `proposal_apply`. Text typed into a hunk's range since is a conflict, and nothing
  is written; the person asks again.
- **Another file's edits are never written here.** They go to the app with the outcome
  (`ui::edit_outcome_t::elsewhere`), and only with `applied`: never half a rename. The app writes an open document
  through its own proposal, and a closed file by its atomic save.
- **Bounds:** more than `ui::PROPOSED_EDITS` (10 000) hunks here, or in other files, refuses the whole answer, said.
  A title past `ui::CODE_ACTION_TITLE_BYTES` (256) is cut at a codepoint. A symbol longer than
  `RENAME_NAME_BYTES` is not renamed.

The view's side - the commands, the field, the menu, the outcome - is in `docs/ui.md`. The case is
`ui_code_questions`.

### The language server correspondence

| this seam | LSP |
| --- | --- |
| `analyse` | `textDocument/didChange` (with `edits` as the incremental content changes) |
| `diagnostics` | `textDocument/publishDiagnostics` |
| `hover` | `textDocument/hover` |
| `definition` | `textDocument/definition` |
| `completions` | `textDocument/completion` (`filterText`, `sortText`, `textEdit`, `additionalTextEdits`, `commitCharacters`) |
| `resolve` | `completionItem/resolve` |
| `format` | `textDocument/formatting`, `textDocument/rangeFormatting` |
| `rename_range`, `rename` | `textDocument/prepareRename`, `textDocument/rename` (`documentChanges` in other files to `elsewhere`) |
| `code_actions`, `run_action` | `textDocument/codeAction`; `workspace/executeCommand` for one with a command |
| `signature` | `textDocument/signatureHelp` |
| `tokens` | `textDocument/semanticTokens/full` (the `semantic` layer; a client applies `/delta` itself and publishes the whole) |
| `fold_ranges` | `textDocument/foldingRange` |
| `close` | `textDocument/didClose` |

Places are **bytes of the version**, not lines and UTF-16 code units: **the client converts
UTF-16 with the version's text**, which it keeps to send its incremental changes and which is the
only thing that can say how many bytes a UTF-16 column is - Zed's client does the same, with a
snapshot of each version it sent. pyco base has no client of its own: the client is an app's, which
runs its server through `pyco::process` (`docs/process.md`) - running a program is a platform
service of pyco base's, like `filesystem`; the protocol on top is the app's.

### The two built-in providers

`document::editor_provider(&provider, schema)` is the `.pdoc` half: it parses the text, validates
it against the schema when one is given, and publishes the format's own parse errors and
`document::validate`'s problems as diagnostics, plus one fold range per record. `hover` says what
the schema says a field is - its kind, whether it is a list or repeats, and the default a missing
key would read as, which is the one thing about a `.pdoc` a person cannot see by looking at it -
and `completions` offers the record type's fields on an attribute line and the schema's record
types on a line that opens one, which are the format's only two places a name can go. It is synchronous,
because a `.pdoc` a person edits by hand parses in microseconds - which is the seam's cheapest
case, since every answer is then placed against the buffer itself with nothing to map.

`shaders::editor_provider(&provider, target, jobs)` is the `.psl` half, in `libpyco-shaders`:
it compiles the text with `compile_program` and publishes the diagnostics parsed out of
`messages`, with the compiler's point widened to the word it sits in and turned into bytes -
*there*, because that is the only side that has the text the column was measured in - and the
source's brace fold ranges. Both built-ins keep the text they analysed and its `line_starts`, and
convert with `offset_at` and `position_at` both ways. Given a `jobs` context it compiles on a worker and hands the result back under a lock of its own, published on the
main thread at the editor's next query - never from the worker.

## Threads

Faces, metrics, shaping, measurement, layout and the boundary functions run on any thread
once a face is warm (the first use of a codepoint block or a size fills a table under the
mutex); rasterising a glyph, the quads, the kerning cache, the atlas and compaction take the
context's mutex. The core tests run eight threads measuring while the main thread rasterises
misses and compacts, under ThreadSanitizer.

## Capacity (measured by `pyco-base-tests`, reported, not asserted)

On the development machine: a 40-character label measures in about a microsecond once warm;
a 10 000-character paragraph wraps to 139 lines in about 0.6 ms; 200 monospace lines of 120
columns lay out and produce their quads in about 3 ms through a tracking allocator - the code
editor keeps its lines laid out between frames, so that is a cache fill, not a
frame.

## Config

`text::MAXIMUM_CONTEXTS` (4), `MAXIMUM_FACES` (128 per context; a glyph's atlas key holds the index in seven bits), `ATLAS_EVICTION_FRAMES` (600),
and for the editing core `MAXIMUM_CARETS` (1024),
`UNDO_COALESCE_INTERVAL` (0.7 s), `UNDO_LIMIT` (8 MB), `LINE_CACHE_ENTRIES` (256),
`MAXIMUM_SPANS_PER_LINE` (256), `BUFFER_FEED_SCAN_LIMIT` (64), `EDIT_JOURNAL_ENTRIES` (4096),
`HIGHLIGHT_BUDGET_LINES` (20 000), `TOKENIZE_LINE_BYTES` (20 000: the token bound; it took the place of
`MAXIMUM_LINE_TOKENS`).

**The token bound** (`highlighter_set_bound(&highlighter, bytes)`, `highlighter_bound`,
`highlighter_text`; `token_provider_t::bound`): a line no longer than it is tokenised whole; a longer one over its
first `bound` bytes, the rest plain, and **its exit state is its entry state** - the line is read for nothing else, as
VS Code does (`nullTokenizeEncoded` passes the state through): wrong only where the long line itself opens or closes
a block comment or a multi-line string, which then does not reach the lines after it. Every token array is sized a
token a byte of what is read, so the bound is the one rule: a line of 3 000 tokens is colored whole, where the old
cap of 1 024 tokens left it plain past them. A keystroke on a line of 50 MB tokenises the bound's bytes once, for the
rows, and nothing for the chain. `buffer_grapheme_count` and `buffer_next_boundary` cross a run of ASCII at the
bytes' speed, exactly: inside a run every byte begins a cluster but an LF after a CR, and the run's last byte is
handed back to the walk, which sees the mark that may join it.
