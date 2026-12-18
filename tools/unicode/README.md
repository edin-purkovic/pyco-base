# The text module's generated Unicode tables

`generate_tables.py` writes `pyco_base/src/text/unicode_tables.h`:
Extended_Pictographic and Emoji_Presentation from `emoji-data.txt`, East Asian Width's W and F from
`EastAsianWidth.txt`, the grapheme break classes Prepend, SpacingMark and Extend from `GraphemeBreakProperty.txt`, and
Indic_Conjunct_Break's Linker, Consonant and Extend from `DerivedCoreProperties.txt`, every code point's Bidi_Class from
`extracted/DerivedBidiClass.txt` (its `@missing` defaults applied first, in the file's order) and the paired brackets from
`BidiBrackets.txt`, and from `UnicodeData.txt` every code point's General_Category (its field 2, all
29 the file lists; Cn is the table's absence; the letters, their case and the decimal digits are
derived from it) and each code point's simple uppercase (its field 12), and from
`CaseFolding.txt` each code point's full case fold, its C and F rows, as the sorted, merged lists
`boundaries.cpp` and `bidi.cpp` search. Python's standard library alone; run by hand, never by the
build, and its output committed.
The version is read from the files - every one must say the same - and said once, as `text::UNICODE_VERSION`.
`UnicodeData.txt` alone has no header and says no version: the generator checks its SHA-256 against the one it holds for
the version the others say (`UNICODE_DATA_SHA256`), and refuses any other bytes. A move to another version adds that
version's line there beside its row here.

```
python3 -I tools/unicode/generate_tables.py <emoji-data.txt> <EastAsianWidth.txt> <GraphemeBreakProperty.txt> \
    <DerivedCoreProperties.txt> <DerivedBidiClass.txt> <BidiBrackets.txt> <UnicodeData.txt> <CaseFolding.txt> \
    pyco_base/src/text/unicode_tables.h
```

Run twice from the same files, the two outputs are the same byte for byte (compare them with `cmp`).

The tables are data derived from Unicode's files and ship in `libpyco-base.a`, so their notice (the Unicode License v3)
ships in `THIRD-PARTY-NOTICES.txt`, under "Unicode Character Database".

The files are not vendored. Unicode 16.0.0, the version the boundaries' test data is already at
(`GraphemeBreakTest-16.0.0.txt`):

| file | URL | SHA-256 |
| --- | --- | --- |
| `emoji-data.txt` | https://www.unicode.org/Public/16.0.0/ucd/emoji/emoji-data.txt | `f1365a5173eee18e1f98b240cdc492e84a25f1ce7e0c9d1094eb29c41a22696a` |
| `EastAsianWidth.txt` | https://www.unicode.org/Public/16.0.0/ucd/EastAsianWidth.txt | `43adc76c0686a42cb370764eb8cfe2b2a45b10b855e5572a2db4a0eecce15d5b` |
| `GraphemeBreakProperty.txt` | https://www.unicode.org/Public/16.0.0/ucd/auxiliary/GraphemeBreakProperty.txt | `c29360bd6f7132811d701d29069541e827eb44bfc4c8fbde8c370d6982689dc1` |
| `DerivedCoreProperties.txt` | https://www.unicode.org/Public/16.0.0/ucd/DerivedCoreProperties.txt | `39d35161f2954497f69e08bdb9e701493f476a3d30222de20028feda36c1dabd` |
| `DerivedBidiClass.txt` | https://www.unicode.org/Public/16.0.0/ucd/extracted/DerivedBidiClass.txt | `71ed943a49c58568d8d92e80ecc2ba2f06e62aee9c8ebb0e6e8bd2c3ed8b180e` |
| `BidiBrackets.txt` | https://www.unicode.org/Public/16.0.0/ucd/BidiBrackets.txt | `b8f32554c6f658821fb0ee742d21c5b1f2086b9bf13071fed04894b022f93d67` |
| `UnicodeData.txt` | https://www.unicode.org/Public/16.0.0/ucd/UnicodeData.txt | `ff58e5823bd095166564a006e47d111130813dcf8bf234ef79fa51a870edb48f` |
| `CaseFolding.txt` | https://www.unicode.org/Public/16.0.0/ucd/CaseFolding.txt | `6f1f9c588eb4a5c718d9e8f93b782685e5c7fec872cf05e8e6878053599e09bb` |

UAX #29's own test data, https://www.unicode.org/Public/16.0.0/ucd/auxiliary/GraphemeBreakTest.txt
(`ee2b9354d270ac061b29f09662cafea06341d77e704b8cc6bd72aaeeda363cb5`), is in `tests/core/data` whole,
every row run by `text_grapheme_conformance`; its Control and emoji rows stay typed into their own cases.
