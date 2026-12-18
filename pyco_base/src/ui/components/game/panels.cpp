// pyco_base/src/ui/components/game/panels.cpp - the family's containers and its
// label.
//
// A panel is one call and not two. The core would have a caller open a box for the layout and
// set a style on it, which is exactly what this does - but the *name* is the point: a panel asks
// `game.panel` (or `game.panel.inset` for a recessed area inside one) and draws what the skin
// hands back, so a screen written once takes a different skin without a line changing.
//
// `game::label` is the same idea for a string: `game.text` is how a skin says "this font, this
// color" once, and `game.text.title` is its large one. A control's own label already folds that
// in from its face, so this is for the text a screen writes *between* its controls.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace ui
    {
        namespace game
        {
            void begin_panel(builder_t builder, const panel_options_t &options, source_t source)
            {
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                box_t panel = {};
                panel.id = options.id ? options.id : "panel";
                panel.width = options.width;
                panel.height = options.height;
                panel.direction = options.direction;
                panel.gap = options.gap.set ? options.gap : points(metrics.spacing_y);
                panel.padding = _edges_set(options.padding) ? options.padding : edges(GAME_PANEL_PADDING);
                panel.align_x = options.align_x;
                panel.align_y = options.align_y;
                panel.position = options.position;
                panel.offset = options.offset;
                panel.overflow = options.scroll ? overflow_t::scroll_y : overflow_t::visible;
                panel.scrollbars = options.scroll;
                panel.style = _game_style(builder, options.style ? options.style : GAME_PANEL, _flat_panel(tokens, metrics));
                panel.source = source;
                begin_box(builder, panel, source);
            }

            void end_panel(builder_t builder)
            {
                end_box(builder);
            }

            // A banner is **taller than a control**, and both halves of that matter. It carries a
            // heading rather than a label - `game.text.title`, 1.4 ems by default - so a plate cut
            // to a button's height clips the ascenders of the one string a person reads first; and
            // the art is a ribbon whose ends are tall corners, so a plate shorter than those two
            // insets runs the emission's proportional shrink and squashes the whole ribbon onto its
            // own text. **One definition**, the plate's and the caller's: a banner hangs out of the
            // panel it heads by this much less the panel's top padding, and the caller is the only
            // one that knows that padding - so the room it has to leave is arithmetic it can do
            // only if this number is said. It was the family's own secret, and a caller guessed.
            float32_t banner_height(builder_t builder, const banner_options_t &options)
            {
                _metrics_t metrics = _metrics(builder);
                return options.height > 0.0f ? options.height : maximum(_game_height(builder) * GAME_BANNER_HEIGHT_FACTOR, metrics.heading_size + metrics.spacing_y * 2.0f);
            }

            void banner(builder_t builder, const char *text, const banner_options_t &options, source_t source)
            {
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                float32_t height = banner_height(builder, options);
                // **Measured from the panel's content origin, and its own height by default.** A
                // component cannot read its parent's padding - the solve has not run - so the one
                // number it can be sure of is its own: rising by exactly its height puts the plate
                // in the panel's top padding, overlapping no child, and overhanging the panel's
                // top *edge* by however much that padding falls short. A caller with a different
                // shape in mind says so, and the arithmetic is the caller's where the padding is.
                float32_t overhang = options.overhang > 0.0f ? options.overhang : height;
                // with an id, the label is text, shown whole
                const char *visible = _label(builder, text ? text : "", options.id).visible;

                // **Absolute, and the width is the panel's content box.** A banner is a decoration
                // *of* the panel it heads: out of the flow so the panel's own children are laid
                // out as though it were not there, and spanning the content box so a title is
                // centred on the panel rather than on whatever happens to follow it. A caller that
                // wants a narrower plate says so and it is centred in the same box.
                box_t row = {};
                row.id = options.id ? options.id : (text ? text : "banner");
                row.width = percent(1.0f);
                row.height = fixed(height);
                row.position = position_t::absolute;
                row.offset = {0.0f, -overhang};
                row.align_x = alignment_t::center;
                row.align_y = alignment_t::center;
                row.source = source;
                begin_box(builder, row, source);

                box_t plate = {};
                plate.id = "plate";
                plate.width = _extent_unset(options.width) ? percent(1.0f) : options.width;
                plate.height = grow();
                plate.direction = direction_t::row;
                plate.align_x = alignment_t::center;
                plate.align_y = alignment_t::center;
                plate.padding = edges(metrics.padding_x * GAME_PADDING_FACTOR, 0.0f);
                plate.overflow = overflow_t::clip;
                plate.style = _game_style(builder, options.style ? options.style : GAME_BANNER, _flat_banner(tokens, metrics));
                plate.source = source;
                begin_box(builder, plate, source);
                if (*visible)
                {
                    // **The more specific name wins.** A plate and the words on it are one
                    // decision, so a skin that gave `game.banner` a text color has said what its
                    // titles look like and `game.text.title`'s color must not overrule it - the
                    // title keeps that name's *size* and inherits the plate's color through the
                    // scope. A caller that names a `text_style` outright has said otherwise and is
                    // obeyed, which is the one way to get the general title look back.
                    style_t title = _game_style(builder, options.text_style ? options.text_style : GAME_TEXT_TITLE, _flat_text(tokens, metrics, true));
                    if (!options.text_style && plate.style.text.kind != paint_kind_t::unset)
                    {
                        title.text = paint_t{};
                    }
                    ui::text(builder, visible, {.truncate = pyco::text::truncate_t::end, .style = title, .id = "title"}, source);
                }
                end_box(builder);
                end_box(builder);
            }

            void label(builder_t builder, const char *value, const label_options_t &options, source_t source)
            {
                const theme_t &tokens = theme(builder);
                _metrics_t metrics = _metrics(builder);
                const char *name = options.style ? options.style : GAME_TEXT;
                bool title = name && strcmp(name, GAME_TEXT_TITLE) == 0;
                ui::text_options_t leaf = {};
                leaf.wrap = options.wrap;
                leaf.align = options.align;
                leaf.width = options.width;
                leaf.style = _game_style(builder, name, _flat_text(tokens, metrics, title));
                leaf.id = options.id;
                leaf.source = source;
                ui::text(builder, value ? value : "", leaf, source);
            }
        } // namespace game
    } // namespace ui
} // namespace pyco
