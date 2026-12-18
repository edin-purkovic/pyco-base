#!/usr/bin/env python3
# tools/unicode/generate_tables.py - the text module's generated Unicode tables:
# Extended_Pictographic and Emoji_Presentation from emoji-data.txt, East Asian Width's wide and fullwidth from
# EastAsianWidth.txt, the grapheme break classes Prepend, SpacingMark and Extend from GraphemeBreakProperty.txt, and
# Indic_Conjunct_Break's Linker, Consonant and Extend from DerivedCoreProperties.txt, every code point's Bidi_Class from
# DerivedBidiClass.txt and the paired brackets from BidiBrackets.txt, every code point's
# General_Category (the letters, their case and the decimal digits derived from it) and each code
# point's simple uppercase from UnicodeData.txt, and each code point's full case fold - CaseFolding.txt's C
# and F, never S or T -, as the sorted, merged lists boundaries.cpp and bidi.cpp search by bisection. Run by hand, never by the build; its output is committed. Python's
# standard library alone, and the same bytes out for the same files in.
#
#     python3 -I tools/unicode/generate_tables.py <emoji-data.txt> <EastAsianWidth.txt> <GraphemeBreakProperty.txt> \
#         <DerivedCoreProperties.txt> <DerivedBidiClass.txt> <BidiBrackets.txt> <UnicodeData.txt> <CaseFolding.txt> \
#         pyco_base/src/text/unicode_tables.h
#
# The files' version is read from their own first lines and must agree. UnicodeData.txt has no header and says no
# version, so its bytes are checked against the SHA-256 of that version's (UNICODE_DATA_SHA256, below). README.md beside
# this records where every file comes from and its SHA-256.

import hashlib
import re
import sys


def version_of(path):
    """The version a file's header says: EastAsianWidth-16.0.0.txt names it in full, emoji-data.txt as "Emoji Version
    16.0"; both are read as their major and minor, which must agree, and the full one is what the header records."""
    with open(path, encoding="utf-8") as source:
        for line in source:
            found = re.search(r"-(\d+\.\d+)(\.\d+)\.txt", line) or re.search(r"Emoji Version (\d+\.\d+)()", line)
            if found:
                return found.group(1), found.group(1) + found.group(2)
    sys.exit(f"{path}: no version in its header")


def ranges_of(path, wanted):
    """The code point ranges of the lines whose property field is one of `wanted`, merged."""
    ranges = []
    with open(path, encoding="utf-8") as source:
        for line in source:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            points, value = (field.strip() for field in line.split(";", 1))
            value = ";".join(part.strip() for part in value.split(";")) # "InCB; Consonant" is read as "InCB;Consonant"
            if value not in wanted:
                continue
            first, _, last = points.partition("..")
            ranges.append((int(first, 16), int(last or first, 16)))
    ranges.sort()
    merged = []
    for first, last in ranges:
        if merged and first <= merged[-1][1] + 1:
            merged[-1] = (merged[-1][0], max(merged[-1][1], last))
        else:
            merged.append((first, last))
    return merged


# Bidi_Class's long names, as DerivedBidiClass.txt's @missing lines write them, to the short ones its data lines use.
BIDI_LONG_NAMES = {
    "Left_To_Right": "L", "Right_To_Left": "R", "Arabic_Letter": "AL", "European_Number": "EN", "European_Separator": "ES",
    "European_Terminator": "ET", "Arabic_Number": "AN", "Common_Separator": "CS", "Nonspacing_Mark": "NSM",
    "Boundary_Neutral": "BN", "Paragraph_Separator": "B", "Segment_Separator": "S", "White_Space": "WS",
    "Other_Neutral": "ON", "Left_To_Right_Embedding": "LRE", "Left_To_Right_Override": "LRO",
    "Right_To_Left_Embedding": "RLE", "Right_To_Left_Override": "RLO", "Pop_Directional_Format": "PDF",
    "Left_To_Right_Isolate": "LRI", "Right_To_Left_Isolate": "RLI", "First_Strong_Isolate": "FSI",
    "Pop_Directional_Isolate": "PDI",
}


# Bidi_Class's short names to the words _bidi_class_t spells them in (text/internal.h).
BIDI_WORDS = {
    "L": "left_to_right", "R": "right_to_left", "AL": "arabic_letter", "EN": "european_number", "ES": "european_separator",
    "ET": "european_terminator", "AN": "arabic_number", "CS": "common_separator", "NSM": "nonspacing_mark",
    "BN": "boundary_neutral", "B": "paragraph_separator", "S": "segment_separator", "WS": "whitespace",
    "ON": "other_neutral", "LRE": "left_to_right_embedding", "LRO": "left_to_right_override",
    "RLE": "right_to_left_embedding", "RLO": "right_to_left_override", "PDF": "pop_directional_format",
    "LRI": "left_to_right_isolate", "RLI": "right_to_left_isolate", "FSI": "first_strong_isolate",
    "PDI": "pop_directional_isolate",
}


def bidi_runs_of(path):
    """Every code point's Bidi_Class, as runs of one class: the @missing lines first, in the file's order - the first
    covers everything, the later ones the right-to-left and currency blocks - then the listed lines over them."""
    classes = ["L"] * 0x110000
    listed = []
    with open(path, encoding="utf-8") as source:
        for line in source:
            missing = re.match(r"#\s*@missing:\s*([0-9A-F]+)\.\.([0-9A-F]+)\s*;\s*(\w+)", line)
            if missing:
                first, last, name = int(missing.group(1), 16), int(missing.group(2), 16), BIDI_LONG_NAMES[missing.group(3)]
                classes[first:last + 1] = [name] * (last - first + 1)
                continue
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            points, value = (field.strip() for field in line.split(";", 1))
            first, _, last = points.partition("..")
            listed.append((int(first, 16), int(last or first, 16), value))
    for first, last, value in listed:
        classes[first:last + 1] = [value] * (last - first + 1)
    runs = []
    for codepoint, value in enumerate(classes):
        if runs and runs[-1][2] == value:
            runs[-1][1] = codepoint
        else:
            runs.append([codepoint, codepoint, value])
    return runs


def brackets_of(path):
    """BidiBrackets.txt's paired brackets: each code point, its pair, and whether it opens."""
    found = []
    with open(path, encoding="utf-8") as source:
        for line in source:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            codepoint, pair, kind = (field.strip() for field in line.split(";"))
            found.append((int(codepoint, 16), int(pair, 16), kind == "o"))
    found.sort()
    return found


# UnicodeData.txt says no version, so its SHA-256 is checked against the version the other files say; a move
# to another version adds its line here beside its row in README.md.
UNICODE_DATA_SHA256 = {
    "16.0.0": "ff58e5823bd095166564a006e47d111130813dcf8bf234ef79fa51a870edb48f",
}


# General_Category's short names, as UnicodeData.txt's field 2 writes them, to the words text::general_category_t spells
# them in (pyco_base.h): Unicode's long names (PropertyValueAliases.txt) lowercased. Cn, unassigned, is the
# table's absence - the file lists no code point as Cn, and one that did is refused.
CATEGORY_WORDS = {
    "Lu": "uppercase_letter", "Ll": "lowercase_letter", "Lt": "titlecase_letter", "Lm": "modifier_letter",
    "Lo": "other_letter", "Mn": "nonspacing_mark", "Mc": "spacing_mark", "Me": "enclosing_mark", "Nd": "decimal_number",
    "Nl": "letter_number", "No": "other_number", "Pc": "connector_punctuation", "Pd": "dash_punctuation",
    "Ps": "open_punctuation", "Pe": "close_punctuation", "Pi": "initial_punctuation", "Pf": "final_punctuation",
    "Po": "other_punctuation", "Sm": "math_symbol", "Sc": "currency_symbol", "Sk": "modifier_symbol", "So": "other_symbol",
    "Zs": "space_separator", "Zl": "line_separator", "Zp": "paragraph_separator", "Cc": "control", "Cf": "format",
    "Cs": "surrogate", "Co": "private_use",
}


def unicode_data_of(path, version):
    """UnicodeData.txt's General_Category, as runs of one category over the listed code points, and its simple uppercase
    mappings as sorted pairs. A range is written as two lines, "<..., First>" and "<..., Last>", both of one category:
    every code point between them takes it, and none of them has a mapping. Every category must be one CATEGORY_WORDS
    names, and the rows strictly in code point order."""
    with open(path, "rb") as source:
        digest = hashlib.sha256(source.read()).hexdigest()
    if version not in UNICODE_DATA_SHA256:
        sys.exit(f"{path}: no SHA-256 is known for UnicodeData.txt at Unicode {version}: add it to UNICODE_DATA_SHA256")
    if digest != UNICODE_DATA_SHA256[version]:
        sys.exit(f"{path}: SHA-256 {digest} is not Unicode {version}'s UnicodeData.txt")
    categories = []
    uppercase = []
    first_of_range = None
    with open(path, encoding="utf-8") as source:
        for line in source:
            fields = line.rstrip("\n").split(";")
            if len(fields) != 15:
                sys.exit(f"{path}: a line of {len(fields)} fields: {line.strip()}")
            codepoint, name, category, upper = int(fields[0], 16), fields[1], fields[2], fields[12]
            if name.endswith(", First>"):
                first_of_range = (codepoint, category)
                continue
            first = codepoint
            if name.endswith(", Last>"):
                if not first_of_range or first_of_range[1] != category:
                    sys.exit(f"{path}: {name} has no First> line of its category")
                first = first_of_range[0]
                first_of_range = None
            if category not in CATEGORY_WORDS:
                sys.exit(f"{path}: an unknown General_Category {category}: {line.strip()}")
            if categories and first <= categories[-1][1]:
                sys.exit(f"{path}: a row out of code point order: {line.strip()}")
            categories.append((first, codepoint, CATEGORY_WORDS[category]))
            if upper:
                uppercase.append((codepoint, int(upper, 16)))
    runs = []
    for first, last, value in categories: # in code point order, checked above
        if runs and runs[-1][2] == value and runs[-1][1] + 1 == first:
            runs[-1][1] = last
        else:
            runs.append([first, last, value])
    listed = sum(1 for line in open(path, encoding="utf-8") if line.split(";")[12].strip())
    if len(uppercase) != listed or any(after[0] <= before[0] for before, after in zip(uppercase, uppercase[1:])):
        sys.exit(f"{path}: the uppercase pairs are not the file's {listed} mappings in code point order")
    if any(codepoint == upper for codepoint, upper in uppercase):
        sys.exit(f"{path}: a code point maps to itself")
    return runs, uppercase


# The most code points one code point folds to: CaseFolding.txt's F rows make two or three. The library says it as
# text::MAXIMUM_CASE_FOLD_CODEPOINTS, and a file that needs more is refused here rather than cut.
MAXIMUM_CASE_FOLD_CODEPOINTS = 3


def case_folding_of(path):
    """CaseFolding.txt's full folding: its C rows, one code point to one, as sorted pairs, and its F rows, one
    to two or three, as sorted expansions. S (simple, where F differs) and T (Turkic, a locale's) are not taken. The
    fold is checked whole: one row a code point and status, every C one code point, every F two or three, and no folded
    code point folding again - so a comparison folds once."""
    common = []
    full = []
    with open(path, encoding="utf-8") as source:
        for line in source:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            fields = [field.strip() for field in line.split(";")]
            if len(fields) != 4 or fields[3] != "":
                sys.exit(f"{path}: a row of an unknown shape: {line}")
            codepoint, status, folded = int(fields[0], 16), fields[1], [int(part, 16) for part in fields[2].split()]
            if status == "C":
                if len(folded) != 1:
                    sys.exit(f"{path}: a C row of {len(folded)} code points: {line}")
                common.append((codepoint, folded[0]))
            elif status == "F":
                if not 2 <= len(folded) <= MAXIMUM_CASE_FOLD_CODEPOINTS:
                    sys.exit(f"{path}: an F row of {len(folded)} code points: {line}")
                full.append((codepoint, folded))
            elif status not in ("S", "T"):
                sys.exit(f"{path}: an unknown status {status}: {line}")
    for name, rows in (("C", common), ("F", full)):
        if any(after[0] <= before[0] for before, after in zip(rows, rows[1:])):
            sys.exit(f"{path}: its {name} rows are not in code point order, one a code point")
    common_points = set(codepoint for codepoint, _ in common)
    full_points = set(codepoint for codepoint, _ in full)
    if common_points & full_points:
        sys.exit(f"{path}: a code point with both a C and an F row")
    folding = common_points | full_points
    if any(folded in folding for _, folded in common) or any(part in folding for _, folded in full for part in folded):
        sys.exit(f"{path}: a folded code point folds again")
    return common, full


def table(name, comment, ranges):
    lines = [f"        // {comment}: {len(ranges)} ranges", f"        static constexpr _range_t {name}[] = {{"]
    for first, last in ranges:
        lines.append(f"            {{0x{first:04x}, 0x{last:04x}}},")
    lines.append("        };")
    return "\n".join(lines)


def main():
    if len(sys.argv) != 10:
        sys.exit("usage: generate_tables.py <emoji-data.txt> <EastAsianWidth.txt> <GraphemeBreakProperty.txt> <DerivedCoreProperties.txt> <DerivedBidiClass.txt> <BidiBrackets.txt> <UnicodeData.txt> <CaseFolding.txt> <unicode_tables.h>")
    emoji_path, width_path, grapheme_path, derived_path, bidi_path, brackets_path, data_path, folding_path, out_path = sys.argv[1:]
    emoji_version, _ = version_of(emoji_path)
    width_version, version = version_of(width_path)
    for path in (grapheme_path, derived_path, bidi_path, brackets_path, folding_path):
        _, full = version_of(path)
        if full != version:
            sys.exit(f"{path} is Unicode {full}, the others {version}")
    if emoji_version != width_version:
        sys.exit(f"the two files are of different Unicode versions: {emoji_version} and {width_version}")
    pictographic = ranges_of(emoji_path, {"Extended_Pictographic"})
    presentation = ranges_of(emoji_path, {"Emoji_Presentation"})
    wide = ranges_of(width_path, {"W", "F"})
    prepend = ranges_of(grapheme_path, {"Prepend"})
    spacing_mark = ranges_of(grapheme_path, {"SpacingMark"})
    extend = ranges_of(grapheme_path, {"Extend"})
    linker = ranges_of(derived_path, {"InCB;Linker"})
    consonant = ranges_of(derived_path, {"InCB;Consonant"})
    conjunct_extend = ranges_of(derived_path, {"InCB;Extend"})
    bidi_runs = bidi_runs_of(bidi_path)
    brackets = brackets_of(brackets_path)
    category_runs, uppercase = unicode_data_of(data_path, version)
    bidi_lines = [f"        // Bidi_Class, every code point (the @missing defaults applied): {len(bidi_runs)} runs", "        static constexpr _bidi_run_t BIDI_CLASSES[] = {"]
    for first, last, value in bidi_runs:
        bidi_lines.append(f"            {{0x{first:04x}, 0x{last:04x}, _bidi_class_t::{BIDI_WORDS[value]}}},")
    bidi_lines.append("        };")
    bracket_lines = [f"        // Bidi_Paired_Bracket and its type: {len(brackets)} brackets", "        static constexpr _bidi_bracket_t BIDI_BRACKETS[] = {"]
    for codepoint, pair, opening in brackets:
        bracket_lines.append(f"            {{0x{codepoint:04x}, 0x{pair:04x}, {'true' if opening else 'false'}}},")
    bracket_lines.append("        };")
    bidi_table = "\n".join(bidi_lines)
    bracket_table = "\n".join(bracket_lines)
    category_lines = [f"        // General_Category, every code point UnicodeData.txt lists, unassigned (Cn) absent: {len(category_runs)} runs", "        static constexpr _category_run_t GENERAL_CATEGORIES[] = {"]
    for first, last, value in category_runs:
        category_lines.append(f"            {{0x{first:04x}, 0x{last:04x}, general_category_t::{value}}},")
    category_lines.append("        };")
    uppercase_lines = [f"        // Simple_Uppercase_Mapping (UnicodeData.txt's field 12), the code points that have one: {len(uppercase)} pairs", "        static constexpr _uppercase_pair_t SIMPLE_UPPERCASE[] = {"]
    for codepoint, upper in uppercase:
        uppercase_lines.append(f"            {{0x{codepoint:04x}, 0x{upper:04x}}},")
    uppercase_lines.append("        };")
    category_table = "\n".join(category_lines)
    uppercase_table = "\n".join(uppercase_lines)
    common, full = case_folding_of(folding_path)
    fold_lines = [f"        // CaseFolding.txt's C rows, one code point to one: {len(common)} pairs", "        static constexpr _case_fold_pair_t CASE_FOLD_PAIRS[] = {"]
    for codepoint, folded in common:
        fold_lines.append(f"            {{0x{codepoint:04x}, 0x{folded:04x}}},")
    fold_lines.append("        };")
    expansion_lines = [f"        // CaseFolding.txt's F rows, one code point to two or three: {len(full)} expansions", "        static constexpr _case_fold_expansion_t CASE_FOLD_EXPANSIONS[] = {"]
    for codepoint, folded in full:
        parts = ", ".join(f"0x{part:04x}" for part in folded + [0] * (MAXIMUM_CASE_FOLD_CODEPOINTS - len(folded)))
        expansion_lines.append(f"            {{0x{codepoint:04x}, {{{parts}}}, {len(folded)}}},")
    expansion_lines.append("        };")
    fold_table = "\n".join(fold_lines)
    expansion_table = "\n".join(expansion_lines)
    header = f"""// generated by tools/unicode/generate_tables.py from Unicode {version}'s emoji-data.txt, EastAsianWidth.txt,
// GraphemeBreakProperty.txt, DerivedCoreProperties.txt, DerivedBidiClass.txt, BidiBrackets.txt, UnicodeData.txt and
// CaseFolding.txt. Do not edit.
//
// The text module's generated Unicode tables, searched by boundaries.cpp's bisection: what is pictographic (GB11 and
// an emoji's default presentation), what presents as an emoji by default, what takes two cells, the grapheme break
// classes and Indic conjunct classes UAX #29's rules ask, every code point's bidi class and the paired brackets UAX
// #9's ask, every code point's General_Category and simple uppercase, and each code point's full case fold.
// Regenerated by hand with the files named in tools/unicode/README.md, and committed.
#pragma once

#include "internal.h"

namespace pyco
{{
    namespace text
    {{
        constexpr const char *UNICODE_VERSION = "{version}"; // the one place the tables' version is said

{table("EXTENDED_PICTOGRAPHIC", "Extended_Pictographic=Yes", pictographic)}

{table("EMOJI_PRESENTATION", "Emoji_Presentation=Yes", presentation)}

{table("EAST_ASIAN_WIDE", "East_Asian_Width W and F", wide)}

{table("GRAPHEME_PREPEND", "Grapheme_Cluster_Break=Prepend (GB9b)", prepend)}

{table("GRAPHEME_SPACING_MARK", "Grapheme_Cluster_Break=SpacingMark (GB9a)", spacing_mark)}

{table("GRAPHEME_EXTEND", "Grapheme_Cluster_Break=Extend (GB9, GB11)", extend)}

{table("CONJUNCT_LINKER", "Indic_Conjunct_Break=Linker (GB9c)", linker)}

{table("CONJUNCT_CONSONANT", "Indic_Conjunct_Break=Consonant (GB9c)", consonant)}

{table("CONJUNCT_EXTEND", "Indic_Conjunct_Break=Extend (GB9c)", conjunct_extend)}

{bidi_table}

{bracket_table}

{category_table}

{uppercase_table}

{fold_table}

{expansion_table}
    }} // namespace text
}} // namespace pyco
"""
    with open(out_path, "w", encoding="utf-8", newline="\n") as out:
        out.write(header)


if __name__ == "__main__":
    main()
