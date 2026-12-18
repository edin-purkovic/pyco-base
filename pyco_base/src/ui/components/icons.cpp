// pyco_base/src/ui/components/icons.cpp - icons.
//
// An icon set is the baked figure set and nothing more. On the imgui engine a set had to be
// registered with the panel, because an icon could only be drawn as the glyph of a font imgui
// knew about; the core rasterises a path into the text atlas keyed by set, index and pixel
// size, so registration, the handle and the per-context table all go - along with ui_icons.cpp
// and its custom ImFontLoader. What is left is a lookup by name and one element that draws.

#include "internal.h"
#include "../../builtin_icons.h" // generated; regenerate with the pyco-builtin-icons target
#include <string.h>

namespace pyco
{
    namespace ui
    {
        const shapes::figure_set_t &builtin_icons()
        {
            // A constant of the library: the generated arrays have static storage, so the set
            // outlives every context and needs no registration.
            static const shapes::figure_set_t set = pyco::_builtin_icons::set();
            return set;
        }

        uint32_t _builtin_icon(const char *name)
        {
            uint32_t index = 0;
            icon_index(builtin_icons(), name, &index);
            return index;
        }

        bool icon_index(const shapes::figure_set_t &set, const char *name, uint32_t *index)
        {
            if (index)
            {
                *index = 0;
            }
            if (!set.names || !name || !set.count)
            {
                return false;
            }
            uint32_t low = 0;
            uint32_t high = set.count;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                int32_t order = strcmp(set.names[middle], name);
                if (order == 0)
                {
                    if (index)
                    {
                        *index = middle;
                    }
                    return true;
                }
                if (order < 0)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return false;
        }

        uint32_t icon_count(const shapes::figure_set_t &set) { return set.count; }

        const char *icon_name(const shapes::figure_set_t &set, uint32_t index) { return set.names && index < set.count ? set.names[index] : nullptr; }

        // A box the size of the icon - square, or the figure's own box turned with it
        // - with the icon drawn into its own buffer at the origin. The paint falls
        // through to the scope's text color, so an icon in a disabled row or a primary button's
        // label takes that row's color without being told.
        element_t icon(builder_t builder, const shapes::figure_set_t &set, uint32_t index, const icon_options_t &options, source_t source)
        {
            if (index >= set.count)
            {
                return {};
            }
            float32_t size = options.size > 0.0f ? options.size : icon_size(builder);
            float32_t width = options.width > 0.0f ? options.width : size;
            float32_t height = options.height > 0.0f ? options.height : size;
            bool sideways = ((uint32_t)options.turn & 1u) != 0; // a quarter or three quarters: the box as drawn is the unturned one's height by its width
            float32_t drawn_width = sideways ? height : width;
            float32_t drawn_height = sideways ? width : height;
            box_t glyph = {};
            glyph.id = options.id;
            glyph.key = options.key;
            glyph.width = fixed(drawn_width);
            glyph.height = fixed(drawn_height);
            glyph.source = options.source; // unset: box() falls back to `source`
            element_t element = box(builder, glyph, source);
            paint_t paint = options.paint.kind != paint_kind_t::unset ? options.paint : scope(builder).text;
            if (paint.kind == paint_kind_t::unset)
            {
                paint = solid(theme(builder).text);
            }
            add_icon(element_render(builder, element), set, index, {0.0f, 0.0f, drawn_width, drawn_height}, options.turn, options.mirror, paint);
            return element;
        }

        element_t icon(builder_t builder, const shapes::figure_set_t &set, const char *name, const icon_options_t &options, source_t source)
        {
            uint32_t index = 0;
            if (!icon_index(set, name, &index))
            {
                return {};
            }
            return icon(builder, set, index, options, source);
        }
    } // namespace ui
} // namespace pyco
