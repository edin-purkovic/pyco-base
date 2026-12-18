# Kenney UI art

Vendored on purpose, like SDL3, stb and the fonts: the game UI family needs art in the
tree, because a skin regression is invisible to a headless case and every golden page that draws
one has to draw the same pixels on every machine.

All three packs are **CC0** (public domain) - see each `License.txt`. `THIRD-PARTY-NOTICES.txt` at the
root carries the entry that ships with a binary.

## What is here

| | |
|---|---|
| `ui-pack-adventure/Spritesheet/` | UI Pack - Adventure 1.1: `spritesheet-default.png` (592 x 600) and `spritesheet-double.png` (1184 x 1200) with their TexturePacker XML manifests - 128 sprites at two scales |
| `fantasy-ui-borders/PNG/Default/Panel/` | Fantasy UI Borders 1.0: 32 panel tiles, 48 x 48 each |
| `fantasy-ui-borders/PNG/Default/Border/` | the same 32 as borders |
| `desert-shooter/PNG/<Players, Enemies, Weapons, Tiles, Interface>/` | Desert Shooter Pack 1.0: the five `tilemap_packed.png` grids (24 x 24 cells for the players, enemies and weapons, 16 x 16 for the tiles and the interface, one pixel between cells) with the `Tilesheet.txt` that states each grid |
| `desert-shooter/Sounds/` | six of the pack's forty sounds: `shoot-a`, `hurt-a`, `coin-a`, `explosion-a`, `lose-a`, `select-a` |

## What was left out, and why

- **The `Vector/` folders** of both packs. The PNG route was measured against the SVG one and the
  PNG kept: at a whole display scale the PNG is exact and crisper, the pack's own SVGs are refused by pyco base's SVG
  subset - every one carries an empty `<defs/>` - and rasterising them needs a run-time packer the
  library deliberately does not have.
- **The desert pack's 500 loose `tile_*.png`** (the packed sheet is the same art), its other 34
  sounds, and its samples, previews and `.url` files.
- **The `Double/` half of the borders pack**, the adventure pack's loose `PNG/` folder (the
  spritesheet is the same art), and both packs' `Preview.png`, `Sample.png` and `.url` files.

## What reads it

`examples/survivors/assets/*.pdoc` name the desert pack's cells the game draws (produced by
`pyco-sheetc --import grid`, then the used cells renamed by hand). `examples/game_ui/assets/adventure.pdoc` names the adventure sheet's regions and insets, and
`tests/ui/assets/game.pdoc` names the handful of them the golden pages draw. Both were produced by
`pyco-sheetc --import kenney` and then had their insets authored off the art; the documents are
**ours**, since Kenney ships no slice data.
