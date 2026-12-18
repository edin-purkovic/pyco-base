#!/bin/sh
# The test fonts, made again from their sources (README.md names each, its version and its SHA-256).
#   make_fonts.sh <python with fontTools 4.66.1> <directory of the downloaded sources> <output directory>
# The python is a venv's, never the system's, and is run with -I, so nothing beside the downloads is imported.
set -e
PY="$1 -I"
D=$2
O=$3
HERE=$(cd "$(dirname "$0")" && pwd)
B=$HERE/../../thirdparty/fonts
SUBSET="$PY -m fontTools.subset"

# CJK: JP and SC forms that differ (直 骨 今 写 化 角 字 文 言 語 漢), two that are alike (永 体), kana, CJK punctuation,
# a full-width A and two East Asian Ambiguous characters (○ ①). 龍 (U+9F8D), in both sources, is left out on purpose.
CJK="U+0020,U+76F4,U+9AA8,U+4ECA,U+5199,U+5316,U+89D2,U+5B57,U+6587,U+8A00,U+8A9E,U+6F22,U+6C38,U+4F53,U+3042-304A,U+30A2-30AA,U+3001,U+3002,U+300C,U+300D,U+FF21,U+25CB,U+2460"
for region in JP SC; do
    $SUBSET "$D/NotoSans$region-Regular.otf" --unicodes="$CJK" --layout-features='' --name-IDs='*' --name-languages='*' --notdef-outline --output-file="$O/NotoSans$region-Subset.otf"
done

# Emoji (CBDT): grinning face; a family's members and ZWJ; a wave with a skin tone; the regional indicators J and P;
# keycap 1 (1 and U+20E3 - the font maps no U+FE0F); England's tag flag (black flag, tags g b e n, cancel tag); U+263A,
# for itself and with VS16; U+2764, text by default. U+1F603 is left out on purpose. ccmp is kept: the ligatures
# among these, and the contextual lookups.
EMOJI="U+1F600,U+1F468,U+1F469,U+1F467,U+1F466,U+200D,U+1F44B,U+1F3FD,U+1F1EF,U+1F1F5,U+0031,U+20E3,U+1F3F4,U+E0067,U+E0062,U+E0065,U+E006E,U+E007F,U+263A,U+2764"
$SUBSET "$D/NotoColorEmoji.ttf" --unicodes="$EMOJI" --layout-features='ccmp' --name-IDs='*' --name-languages='*' --output-file="$O/NotoColorEmoji-Subset.ttf"

# COLRv0: Bungee Color, six letters and its palette (the layers' glyphs come with them).
$SUBSET "$D/BungeeColor-Regular.ttf" --text="PYCOAB" --layout-features='' --name-IDs='*' --name-languages='*' --notdef-outline --output-file="$O/BungeeColor-Subset.ttf"

# A collection: two built-in faces back out of their headers, each cut to printable ASCII and U+2192 with its kerning,
# as one TTC sharing what tables it can. Not Karla: its copyright reserves the names "Karla" and "Karla Tamil", and a
# subset is a modified version, which the OFL forbids to carry a reserved name.
for name in inter_regular jetbrains_mono_regular; do
    $PY "$HERE/unpack_builtin.py" "$B/font_$name.hpp" "$O/$name.full.ttf"
    $SUBSET "$O/$name.full.ttf" --unicodes="U+0020-007E,U+2192" --layout-features='kern' --name-IDs='*' --name-languages='*' --notdef-outline --output-file="$O/$name.ttf"
    rm "$O/$name.full.ttf"
done
$PY -c "
import sys
from fontTools.ttLib import TTFont, TTCollection
collection = TTCollection()
collection.fonts = [TTFont(path, recalcTimestamp=False) for path in sys.argv[2:]]  # the sources' head.modified kept
collection.save(sys.argv[1], shareTables=True)
" "$O/Builtin-Collection.ttc" "$O/inter_regular.ttf" "$O/jetbrains_mono_regular.ttf"
rm "$O/inter_regular.ttf" "$O/jetbrains_mono_regular.ttf"
