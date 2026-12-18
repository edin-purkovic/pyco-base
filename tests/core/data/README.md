# Test data

Unicode's own conformance data, read by the core suite's cases and never compiled into a library or shipped, so its
licence (Unicode License v3) sits beside it here and not in `THIRD-PARTY-NOTICES.txt`. The version is the one
`tools/unicode/generate_tables.py` generates the text module's tables at (`text::UNICODE_VERSION`), and a case reads the
file named by it, its SHA-256 checked.

| file | URL | SHA-256 |
| --- | --- | --- |
| `GraphemeBreakTest-16.0.0.txt` | https://www.unicode.org/Public/16.0.0/ucd/auxiliary/GraphemeBreakTest.txt | `ee2b9354d270ac061b29f09662cafea06341d77e704b8cc6bd72aaeeda363cb5` |
| `BidiTest-16.0.0.txt` | https://www.unicode.org/Public/16.0.0/ucd/BidiTest.txt | `93e5eb9d88ca89dcf895f5576486a3363762ad2aa8f2db2fa56fe60cb82b9520` |
| `BidiCharacterTest-16.0.0.txt` | https://www.unicode.org/Public/16.0.0/ucd/BidiCharacterTest.txt | `d04a51a90052dcd71c4e91ee5b3a9d973ee35c12406b5a99875ac8163c8f2804` |
| `CaseFolding-16.0.0.txt` | https://www.unicode.org/Public/16.0.0/ucd/CaseFolding.txt | `6f1f9c588eb4a5c718d9e8f93b782685e5c7fec872cf05e8e6878053599e09bb` |
| `UnicodeData-16.0.0.txt` | https://www.unicode.org/Public/16.0.0/ucd/UnicodeData.txt | `ff58e5823bd095166564a006e47d111130813dcf8bf234ef79fa51a870edb48f` |
| `LICENSE-Unicode.txt` | https://www.unicode.org/license.txt | `e7a93b009565cfce55919a381437ac4db883e9da2126fa28b91d12732bc53d96` |

`GraphemeBreakTest`: every one of its 1,093 rows, UAX #29's rules all built - read forward by
`next_grapheme` and backward by `previous_grapheme`.

`BidiTest` and `BidiCharacterTest`: every class sequence of the first under each paragraph direction
its bitset names, and every row of the second, resolved by `text/bidi.cpp`'s UAX #9 - levels after L1 and the visual
order - by `text_bidi_conformance`, which prints the time each file takes.

`CaseFolding`: every one of its rows by `text_case_fold` - each C and F row answered by `case_fold`, each S and
T row's mapping never, and every other code point folding to itself. The same file the generator reads, so the case
checks the tables it made and the bisection over them, at both ends.

`UnicodeData`: read whole by `text_general_category_conformance` - every row answered by `general_category`
as its field 2, every `First>`/`Last>` pair over each code point between them, and every code point the file does not
list, through U+10FFFF, answered `unassigned`. It has no header and says no version, so the case checks its SHA-256,
as the generator does. The same file the generator reads.
