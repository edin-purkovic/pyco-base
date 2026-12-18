// pyco_base/src/ui/styles.cpp - the named-style table's `.pdoc` serialisation.
//
// A designer writes the skin in a text file rather than in C++. This is the *whole* of what that
// means: `styles_load` reads `style` records and calls `set_style` per name, `styles_save` writes
// the table back out, and neither adds anything code cannot say - exactly as `sheet.cpp` is the
// serialisation of `sheet_t` and nothing more. It lives beside `style.cpp` rather than inside it
// for the same reason: a table and its document are two subjects, and the table's own file is
// already the paints, the scope fold and the images.
//
// Three things about the grammar are the document format's rather than anyone's preference:
//
//  - a record header is `type name` and **nothing more** (a name is one identifier or one quoted
//    string), so `style game.button hovered` cannot be a header at all: the state rides inside
//    the quoted name, `style "game.button hovered"`. The quotes are not optional either - a style
//    name has a dot in it and an unquoted name must be an identifier.
//  - an attribute key is a **strict identifier**, so `fill.tint` is impossible and a sub-field is
//    `fill_tint`.
//  - `#` opens a comment outside a string, so a bare `#rrggbbaa` is a comment: a hex color is
//    quoted, and four numbers - what every color in a `.pdoc` already is, and what a `theme`
//    record in the same file uses - are accepted too. Written back as hex, which is what a person
//    pastes.
//
// And one thing is the loader's rather than the file's: a name is applied in **one** `set_style`
// with its variants, gathered after the whole document has parsed. Per-*record* application could
// not give what is asked for - "never a base without its variants" - because the base is
// one record and the variant another.

#include "internal.h"
#include "../internal.h"
#include <string.h>
#include <stdio.h>
#include <stdarg.h> // _style_error composes its message before set_error puts the line in front of it
#include <math.h>   // isfinite: a length a sheet sets

namespace pyco
{
    namespace ui
    {
        static const char *const STATE_WORDS[CONTROL_STATE_COUNT] = {"normal", "hovered", "active", "focused", "disabled"};
        static const char *const FIT_WORDS[2] = {"stretch", "tile"};
        static const char *const SAMPLING_WORDS[2] = {"linear", "nearest"}; // `automatic` is written as nothing

        // ---- reading -------------------------------------------------------------------------

        static void _style_error(const document::record_t &record, const document::entry_t *entry, const char *name, const char *format, ...)
        {
            char detail[LOG_BUFFER_SIZE]; // the words, bounded as error() is: a key of any length is in them
            va_list arguments;
            va_start(arguments, format);
            vsnprintf(detail, sizeof(detail), format, arguments);
            va_end(arguments);
            uint32_t line = entry && entry->line ? entry->line : record.line;
            set_error("%s:%u: style \"%s\": %s", record.path ? record.path : "styles", line, name, detail);
        }

        // A color: a quoted hex string, or four numbers. One value, two spellings, because a
        // designer pastes hex and a `theme` record in the same file writes numbers.
        static bool _read_color(document::reader_t *reader, color_t *value)
        {
            if (document::peek(reader) == document::token_t::string)
            {
                string_t text = {};
                char hex[16];
                if (!document::read_text(reader, allocator_temporary(), &text))
                {
                    return false;
                }
                if (text.length + 1 > sizeof(hex))
                {
                    return false;
                }
                memcpy(hex, text.data, text.length);
                hex[text.length] = 0;
                return color_from_hex(hex, value);
            }
            return document::read_color(reader, value);
        }

        static const char *const KIND_WORDS[3] = {"linear", "radial", "angular"};
        static const char *const SPACE_WORDS[3] = {"srgb", "linear", "oklab"};
        static const char *const SPREAD_WORDS[3] = {"pad", "repeat", "reflect"};

        static void _write_color(document::writer_t *writer, color_t color); // below, with the writing

        static bool _read_kind(document::reader_t *reader, gradient_kind_t *kind)
        {
            uint32_t value = 0;
            if (!document::read_enum(reader, KIND_WORDS, PYCO_COUNT_OF(KIND_WORDS), &value))
            {
                return false;
            }
            *kind = (gradient_kind_t)value;
            return true;
        }

        // A laying's two points, the four numbers a paint's kind may be followed by.
        static bool _read_points(document::reader_t *reader, gradient_geometry_t *geometry)
        {
            return document::read_float32(reader, &geometry->start.x) && document::read_float32(reader, &geometry->start.y) && document::read_float32(reader, &geometry->end.x) &&
                   document::read_float32(reader, &geometry->end.y);
        }

        // Zero points are the kind's default placement, which a file says by leaving them out.
        static bool _points_zero(const gradient_geometry_t &geometry)
        {
            return geometry.start.x == 0.0f && geometry.start.y == 0.0f && geometry.end.x == 0.0f && geometry.end.y == 0.0f;
        }

        bool gradient_read(const document::record_t &record, gradient_t *gradient)
        {
            if (!gradient)
            {
                return false;
            }
            gradient_t result = {};
            uint32_t value = 0;
            if (document::has(record, string("space")))
            {
                document::reader_t reader = document::read(record, string("space"));
                if (!document::read_enum(&reader, SPACE_WORDS, PYCO_COUNT_OF(SPACE_WORDS), &value) || !document::read_end(&reader))
                {
                    return false;
                }
                result.space = (color_space_t)value;
            }
            if (document::has(record, string("spread")))
            {
                document::reader_t reader = document::read(record, string("spread"));
                if (!document::read_enum(&reader, SPREAD_WORDS, PYCO_COUNT_OF(SPREAD_WORDS), &value) || !document::read_end(&reader))
                {
                    return false;
                }
                result.spread = (gradient_spread_t)value;
            }
            const document::entry_t *stops = document::find(record, string("stops"));
            const char *path = record.path ? record.path : "gradient";
            if (stops)
            {
                uint32_t rows = document::line_count(*stops);
                if (rows == 0)
                {
                    document::reader_t inline_value = document::read(*stops);
                    if (!document::at_end(&inline_value))
                    {
                        set_error("%s:%u: gradient \"%.*s\": `stops` is a block - one row per stop, `position, \"#rrggbbaa\"[, midpoint]`", path, stops->line, (int)record.name.length,
                                  record.name.data);
                        return false;
                    }
                }
                if (rows > GRADIENT_MAXIMUM_STOPS)
                {
                    set_error("%s:%u: gradient \"%.*s\": %u stops, and a gradient holds %u", path, stops->line, (int)record.name.length, record.name.data, rows, GRADIENT_MAXIMUM_STOPS);
                    return false;
                }
                for (uint32_t row = 0; row < rows; row++)
                {
                    document::reader_t reader = document::read_line(*stops, row);
                    gradient_stop_t stop = {};
                    if (!document::read_float32(&reader, &stop.position) || !_read_color(&reader, &stop.color))
                    {
                        return false;
                    }
                    if (!document::at_end(&reader) && !document::read_float32(&reader, &stop.midpoint))
                    {
                        return false;
                    }
                    if (!document::read_end(&reader))
                    {
                        return false;
                    }
                    // A run is kept sorted, and a file whose stops are out of order is a typo in a
                    // position rather than an order a reader should quietly repair.
                    bool in_run = stop.position >= 0.0f && stop.position <= 1.0f && stop.midpoint >= 0.0f && stop.midpoint <= 1.0f;
                    bool in_order = result.stop_count == 0 || stop.position >= result.stops[result.stop_count - 1].position;
                    if (!in_run || !in_order)
                    {
                        set_error("%s:%u: gradient \"%.*s\": stop %u %s", path, stops->line + 1 + row, (int)record.name.length, record.name.data, row + 1,
                                  in_run ? "is before the stop above it" : "is outside 0..1");
                        return false;
                    }
                    result.stops[result.stop_count++] = stop;
                }
            }
            *gradient = result;
            return true;
        }

        void gradient_write(document::record_t *record, const gradient_t &gradient)
        {
            if (!record)
            {
                return;
            }
            document::write_enum(record, string("space"), SPACE_WORDS, PYCO_COUNT_OF(SPACE_WORDS), minimum((uint32_t)gradient.space, 2u));
            document::write_enum(record, string("spread"), SPREAD_WORDS, PYCO_COUNT_OF(SPREAD_WORDS), minimum((uint32_t)gradient.spread, 2u));
            document::writer_t writer = document::write(record, string("stops"));
            uint32_t count = minimum(gradient.stop_count, GRADIENT_MAXIMUM_STOPS);
            for (uint32_t stop = 0; stop < count; stop++)
            {
                document::write_float32(&writer, gradient.stops[stop].position);
                _write_color(&writer, gradient.stops[stop].color);
                float32_t midpoint = gradient.stops[stop].midpoint;
                if (stop + 1 < count && midpoint > 0.0f && midpoint != 0.5f) // {} and 0.5 are the plain lerp, and say nothing
                {
                    document::write_float32(&writer, midpoint);
                }
                document::write_line(&writer);
            }
            document::write_end(&writer);
        }

        // A bound paint as the tokens make it: the color, its alpha times the binding's opacity.
        static paint_t _token_paint(const theme_t &theme, const _token_binding_t &binding)
        {
            color_t color = _theme_color(theme, binding.key);
            color.a *= binding.opacity;
            return solid(color);
        }

        // The paint grammar. `source` comes back naming the sprite or image the paint was built
        // from, which is what `styles_save` writes back and what a paint cannot carry itself, and
        // `sprite` says which of the two it is - a sprite is derived and resolved again, an image
        // is not, and the two are written back in different forms. `binding` comes back naming the
        // theme color a `token` is bound to, which is resolved again on every theme change.
        // `reason` comes back with a message when the value *parsed* and the name in it is not one
        // this context knows - "no sprite 'x' in a sheet registered as 'y'" says what to fix, where
        // "that is not a paint" sends a designer looking at the syntax, which was right all along.
        static bool _read_paint(_context_t *state, context_t owner, document::reader_t *reader, paint_t *value, const char **source, bool *sprite, _token_binding_t *binding,
                                char *source_text, size_t source_capacity, char *reason, size_t reason_capacity)
        {
            *source = nullptr;
            *sprite = false;
            *binding = {};
            document::token_t next = document::peek(reader);
            if (next == document::token_t::identifier)
            {
                string_t word = {};
                if (!document::read_identifier(reader, &word))
                {
                    return false;
                }
                if (string_equals(word, string("none")))
                {
                    *value = none(); // solid transparent: *set*, and a different thing from saying nothing
                    return true;
                }
                if (string_equals(word, string("token")))
                {
                    // `token <name> [<opacity>]`: a color of the base `theme` record by its key,
                    // its alpha times the opacity - bound to the name, so the paint follows the
                    // theme. Made from the group's newest tokens, which a set_theme since the last
                    // begin has already said.
                    string_t key = {};
                    if (!document::read_identifier(reader, &key))
                    {
                        return false;
                    }
                    float32_t opacity = 1.0f;
                    if (!document::at_end(reader) && !document::read_float32(reader, &opacity))
                    {
                        return false;
                    }
                    uint32_t found = _theme_color_key(key);
                    if (!found)
                    {
                        snprintf(reason, reason_capacity, "no color '%.*s' in the `theme` record - a token names one of its color keys, as a theme file writes them", (int)key.length,
                                 key.data);
                        return false;
                    }
                    if (!(opacity >= 0.0f && opacity <= 1.0f))
                    {
                        snprintf(reason, reason_capacity, "a token's opacity is from 0 to 1, and %g is not", (float64_t)opacity);
                        return false;
                    }
                    *binding = {found, opacity};
                    *value = _token_paint(theme(owner), *binding);
                    return true;
                }
                if (string_equals(word, string("gradient")))
                {
                    // Two forms after the word: the inline pair - two colors, then an optional
                    // kind and four optional numbers - and a named gradient, its name followed by
                    // an optional kind and, after a kind, four optional numbers. Numbers left out
                    // are the kind's default placement. A color may be a quoted hex whose '#' is
                    // optional, so "fade" on its own is a color as well as a name; the token after
                    // it is what decides, being a color in the one form and never in the other.
                    bool named = false;
                    if (document::peek(reader) == document::token_t::string)
                    {
                        document::reader_t after = *reader; // a copy is a checkpoint
                        string_t skipped = {};
                        if (document::read_text(&after, allocator_temporary(), &skipped))
                        {
                            document::token_t second = document::peek(&after);
                            named = second == document::token_t::identifier || second == document::token_t::end;
                        }
                    }
                    gradient_geometry_t geometry = {};
                    if (named)
                    {
                        string_t name = {};
                        if (!document::read_text(reader, allocator_temporary(), &name) || name.length + 1 > source_capacity)
                        {
                            return false;
                        }
                        memcpy(source_text, name.data, name.length);
                        source_text[name.length] = 0;
                        if (!document::at_end(reader) && !_read_kind(reader, &geometry.kind))
                        {
                            return false;
                        }
                        if (!document::at_end(reader) && !_read_points(reader, &geometry))
                        {
                            return false;
                        }
                        const gradient_t *run = theme_gradient(owner, source_text);
                        if (!run)
                        {
                            snprintf(reason, reason_capacity, "no gradient '%s' - no `gradient` record declares it and nothing registered it", source_text);
                            return false;
                        }
                        *value = gradient(run, geometry);
                        return true;
                    }
                    color_t from = {};
                    color_t to = {};
                    if (!_read_color(reader, &from) || !_read_color(reader, &to))
                    {
                        return false;
                    }
                    if (document::peek(reader) == document::token_t::identifier && !_read_kind(reader, &geometry.kind))
                    {
                        return false;
                    }
                    if (!document::at_end(reader) && !_read_points(reader, &geometry))
                    {
                        return false;
                    }
                    *value = gradient(from, to, geometry.start, geometry.end);
                    value->geometry.kind = geometry.kind;
                    return true;
                }
                if (string_equals(word, string("sprite")))
                {
                    string_t qualified = {};
                    if (!document::read_text(reader, allocator_temporary(), &qualified))
                    {
                        return false;
                    }
                    if (qualified.length + 1 > source_capacity)
                    {
                        return false;
                    }
                    memcpy(source_text, qualified.data, qualified.length);
                    source_text[qualified.length] = 0;
                    paint_t paint = sprite_paint(owner, source_text);
                    if (paint.kind == paint_kind_t::unset)
                    {
                        snprintf(reason, reason_capacity, "no sprite '%s' - either no sheet is registered under that name, or the sheet has no such sprite", source_text);
                        return false;
                    }
                    *value = paint;
                    *source = source_text;
                    *sprite = true;
                    return true;
                }
                if (string_equals(word, string("image")))
                {
                    string_t name = {};
                    rectangle_t region = {};
                    if (!document::read_text(reader, allocator_temporary(), &name) || !document::read_float32(reader, &region.x) || !document::read_float32(reader, &region.y) ||
                        !document::read_float32(reader, &region.width) || !document::read_float32(reader, &region.height))
                    {
                        return false;
                    }
                    if (name.length + 1 > source_capacity)
                    {
                        return false;
                    }
                    memcpy(source_text, name.data, name.length);
                    source_text[name.length] = 0;
                    const _image_entry_t *entry = _image_by_name(state, source_text);
                    if (!entry)
                    {
                        snprintf(reason, reason_capacity, "no image is registered as '%s' (register_image names one)", source_text);
                        return false;
                    }
                    paint_t paint = {};
                    paint.kind = paint_kind_t::image;
                    paint.color = {1.0f, 1.0f, 1.0f, 1.0f};
#if !defined(PYCO_NO_GRAPHICS)
                    paint.texture = entry->image.texture;
#endif
                    paint.surface = entry->image.surface;
                    paint.source = region;
                    paint.density = _registered_density(*entry); // a fact of the picture, as its texture is
                    if (!document::at_end(reader))
                    {
                        string_t slices = {};
                        if (!document::read_identifier(reader, &slices) || !string_equals(slices, string("slices")))
                        {
                            return false;
                        }
                        float32_t left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
                        if (!document::read_float32(reader, &left) || !document::read_float32(reader, &top) || !document::read_float32(reader, &right) ||
                            !document::read_float32(reader, &bottom))
                        {
                            return false;
                        }
                        paint.slices = {points(left), points(top), points(right), points(bottom)};
                    }
                    *value = paint;
                    *source = source_text;
                    return true;
                }
                return false; // an identifier that names no paint form
            }
            color_t color = {};
            if (!_read_color(reader, &color))
            {
                return false;
            }
            *value = solid(color);
            return true;
        }

        // A length a sheet sets. **A length is finite**: the format reads `nan` and `inf` as numbers, and a
        // size, an opacity or a border width that is neither is no measure - refused at this door, `*finite` false, so
        // the record is said with what it held; the style is left without the field.
        static bool _read_length(document::reader_t *reader, length_t *value, bool *finite)
        {
            *finite = true;
            float32_t number = 0.0f;
            if (!document::read_float32(reader, &number))
            {
                return false;
            }
            if (!isfinite(number))
            {
                *finite = false;
                return false;
            }
            *value = points(number);
            return true;
        }

        // A state's fill as the records read so far say it: the name it came from, whether that is
        // a sprite, and which of its sub-fields were said in so many words.
        struct _gathered_fill_t
        {
            char source[160]; // "" = the paint came from no name
            bool sprite;
            uint32_t said; // _FILL_SAID_*
        };

        // One attribute into one field of a style. The `paint` the sub-field keys reach has to be
        // the one the base set in *this* record, which is why they are applied in file order - and
        // why a `fill` line forgets the sub-fields said before it: it replaced the paint they were
        // said about, so a `fill_scale` above a sprite is the sprite's to overwrite, as it always was.
        static bool _read_field(_context_t *state, context_t owner, style_t *style, const document::record_t &record, const document::entry_t &entry, const char *name,
                                _gathered_fill_t *fill, _token_binding_t *tokens, const char **face_source, char *source_text, size_t source_capacity)
        {
            document::reader_t reader = document::read(entry);
            string_t key = entry.key;
            paint_t *paint = nullptr;
            uint32_t slot = 0; // its row in `tokens`
            bool tint = false;
            if (string_equals(key, string("fill")) || string_equals(key, string("fill_tint")))
            {
                paint = &style->fill;
                slot = _TOKEN_FILL;
                tint = key.length > 4;
            }
            else if (string_equals(key, string("border")) || string_equals(key, string("border_tint")))
            {
                paint = &style->border;
                slot = _TOKEN_BORDER;
                tint = key.length > 6;
            }
            else if (string_equals(key, string("text")) || string_equals(key, string("text_tint")))
            {
                paint = &style->text;
                slot = _TOKEN_TEXT;
                tint = key.length > 4;
            }
            if (paint && !tint)
            {
                const char *source = nullptr;
                bool sprite = false;
                char reason[192] = {};
                // a paint line replaces the paint, and with it whatever token the one before was bound to
                if (!_read_paint(state, owner, &reader, paint, &source, &sprite, &tokens[slot], source_text, source_capacity, reason, sizeof(reason)) || !document::read_end(&reader))
                {
                    if (reason[0])
                    {
                        _style_error(record, &entry, name, "%s", reason);
                    }
                    else
                    {
                        _style_error(record, &entry, name, "'%.*s' is not a color, a token, a gradient, a sprite, an image or none", (int)key.length, key.data);
                    }
                    return false;
                }
                if (paint == &style->fill)
                {
                    snprintf(fill->source, sizeof(fill->source), "%s", source ? source : "");
                    fill->sprite = source && sprite;
                    fill->said = 0;
                }
                return true;
            }
            if (paint && tint)
            {
                // A tint is a sub-field of an **image** paint: the per-field merge is what a state
                // variant that changes only the tint is written with, and asking it of a color is
                // a mistake worth naming rather than silently overwriting the color.
                color_t color = {};
                if (!_read_color(&reader, &color) || !document::read_end(&reader))
                {
                    _style_error(record, &entry, name, "'%.*s' is not a color", (int)key.length, key.data);
                    return false;
                }
                if (paint->kind == paint_kind_t::unset)
                {
                    paint->kind = paint_kind_t::image; // a variant that says only a tint: the merge fills the rest in from the base
                }
                else if (paint->kind != paint_kind_t::image)
                {
                    _style_error(record, &entry, name, "'%.*s' is a sub-field of an image paint, and this one is a color", (int)key.length, key.data);
                    return false;
                }
                paint->color = color;
                if (paint == &style->fill)
                {
                    fill->said |= _FILL_SAID_TINT;
                }
                return true;
            }
            if (string_equals(key, string("fill_center")) || string_equals(key, string("fill_edges")))
            {
                uint32_t fit = 0;
                if (!document::read_enum(&reader, FIT_WORDS, (uint32_t)PYCO_COUNT_OF(FIT_WORDS), &fit) || !document::read_end(&reader))
                {
                    _style_error(record, &entry, name, "'%.*s' is stretch or tile", (int)key.length, key.data);
                    return false;
                }
                if (style->fill.kind == paint_kind_t::unset)
                {
                    style->fill.kind = paint_kind_t::image;
                }
                else if (style->fill.kind != paint_kind_t::image)
                {
                    _style_error(record, &entry, name, "'%.*s' is a sub-field of an image paint, and the fill is a color", (int)key.length, key.data);
                    return false;
                }
                image_fit_t value = fit == 0 ? image_fit_t::stretch : image_fit_t::tile;
                if (string_equals(key, string("fill_center")))
                {
                    style->fill.center_fit = value;
                    fill->said |= _FILL_SAID_CENTER;
                }
                else
                {
                    style->fill.edge_fit = value;
                    fill->said |= _FILL_SAID_EDGES;
                }
                return true;
            }
            if (string_equals(key, string("fill_rotate")))
            {
                // Degrees, because that is what a person writing a skin means by a turn - the
                // enum's names are the library's convenience and not a designer's.
                uint32_t degrees = 0;
                if (!document::read_uint32(&reader, &degrees) || !document::read_end(&reader) || (degrees != 90 && degrees != 180 && degrees != 270))
                {
                    _style_error(record, &entry, name, "'fill_rotate' is 90, 180 or 270");
                    return false;
                }
                if (style->fill.kind == paint_kind_t::unset)
                {
                    style->fill.kind = paint_kind_t::image;
                }
                else if (style->fill.kind != paint_kind_t::image)
                {
                    _style_error(record, &entry, name, "'fill_rotate' is a sub-field of an image paint, and the fill is a color");
                    return false;
                }
                style->fill.rotation = degrees == 90 ? rotation_t::quarter : (degrees == 180 ? rotation_t::half : rotation_t::three_quarters);
                fill->said |= _FILL_SAID_ROTATE;
                return true;
            }
            if (string_equals(key, string("fill_sampling")))
            {
                uint32_t sampling = 0;
                if (!document::read_enum(&reader, SAMPLING_WORDS, (uint32_t)PYCO_COUNT_OF(SAMPLING_WORDS), &sampling) || !document::read_end(&reader))
                {
                    _style_error(record, &entry, name, "'fill_sampling' is linear or nearest");
                    return false;
                }
                if (style->fill.kind == paint_kind_t::unset)
                {
                    style->fill.kind = paint_kind_t::image;
                }
                else if (style->fill.kind != paint_kind_t::image)
                {
                    _style_error(record, &entry, name, "'fill_sampling' is a sub-field of an image paint, and the fill is a color");
                    return false;
                }
                style->fill.sampling = sampling == 1 ? image_sampling_t::nearest : image_sampling_t::linear;
                fill->said |= _FILL_SAID_SAMPLING;
                return true;
            }
            if (string_equals(key, string("fill_scale")))
            {
                float32_t scale = 0.0f;
                if (!document::read_float32(&reader, &scale) || !document::read_end(&reader))
                {
                    _style_error(record, &entry, name, "'fill_scale' is a number");
                    return false;
                }
                if (style->fill.kind == paint_kind_t::unset)
                {
                    style->fill.kind = paint_kind_t::image;
                }
                style->fill.pixel_scale = scale;
                fill->said |= _FILL_SAID_SCALE;
                return true;
            }
            if (string_equals(key, string("fill_density")))
            {
                // The source's pixels per point, where the picture's registration does not say it
                // - written only where a paint's density differs from its registration's.
                float32_t density = 0.0f;
                if (!document::read_float32(&reader, &density) || !document::read_end(&reader) || !(density > 0.0f))
                {
                    _style_error(record, &entry, name, "'fill_density' is a positive number");
                    return false;
                }
                if (style->fill.kind == paint_kind_t::unset)
                {
                    style->fill.kind = paint_kind_t::image;
                }
                style->fill.density = density;
                fill->said |= _FILL_SAID_DENSITY;
                return true;
            }
            if (string_equals(key, string("fill_texel")))
            {
                // A pattern's texel in points, drawn exactly at the scale it is drawn at: the one
                // scale-free way a skin says a tiled fill, `fill_scale` being device pixels.
                float32_t texel = 0.0f;
                if (!document::read_float32(&reader, &texel) || !document::read_end(&reader) || !(texel > 0.0f))
                {
                    _style_error(record, &entry, name, "'fill_texel' is a positive number");
                    return false;
                }
                if (style->fill.kind == paint_kind_t::unset)
                {
                    style->fill.kind = paint_kind_t::image;
                }
                style->fill.texel_points = texel;
                fill->said |= _FILL_SAID_TEXEL;
                return true;
            }
            if (string_equals(key, string("face")))
            {
                string_t face_name = {};
                if (!document::read_text(&reader, allocator_temporary(), &face_name) || !document::read_end(&reader))
                {
                    _style_error(record, &entry, name, "'face' is the quoted name a face was registered under");
                    return false;
                }
                if (face_name.length + 1 > source_capacity)
                {
                    _style_error(record, &entry, name, "the face name is too long");
                    return false;
                }
                char text[128];
                memcpy(text, face_name.data, minimum((size_t)face_name.length, sizeof(text) - 1));
                text[minimum((size_t)face_name.length, sizeof(text) - 1)] = 0;
                pyco::text::face_t face = _face_by_name(state, text);
                if (!handle_is_valid(face.handle))
                {
                    _style_error(record, &entry, name, "no face is registered as '%s' (register_face names one)", text);
                    return false;
                }
                style->face = face;
                *face_source = _face_name(state, face);
                return true;
            }
            if (string_equals(key, string("font_size")) || string_equals(key, string("icon_size")) || string_equals(key, string("opacity")) ||
                string_equals(key, string("border_width")))
            {
                length_t *target = string_equals(key, string("font_size"))   ? &style->font_size
                                   : string_equals(key, string("icon_size")) ? &style->icon_size
                                   : string_equals(key, string("opacity"))   ? &style->opacity
                                                                             : &style->border_width;
                bool finite = true;
                if (!_read_length(&reader, target, &finite) || !document::read_end(&reader))
                {
                    if (!finite)
                    {
                        _style_error(record, &entry, name, "'%.*s' is a finite number: not a nan or an inf", (int)key.length, key.data);
                    }
                    else
                    {
                        _style_error(record, &entry, name, "'%.*s' is a number", (int)key.length, key.data);
                    }
                    return false;
                }
                return true;
            }
            if (string_equals(key, string("corner_radius")))
            {
                float32_t first = 0.0f;
                if (!document::read_float32(&reader, &first))
                {
                    _style_error(record, &entry, name, "'corner_radius' is one number or four");
                    return false;
                }
                if (document::at_end(&reader))
                {
                    style->corner_radius = corners(first);
                    return true;
                }
                float32_t rest[3] = {};
                if (!document::read_float32(&reader, &rest[0]) || !document::read_float32(&reader, &rest[1]) || !document::read_float32(&reader, &rest[2]) ||
                    !document::read_end(&reader))
                {
                    _style_error(record, &entry, name, "'corner_radius' is one number or four");
                    return false;
                }
                style->corner_radius = {points(first), points(rest[0]), points(rest[1]), points(rest[2])};
                return true;
            }
            if (string_equals(key, string("shadow")))
            {
                float32_t blur = 0.0f, offset_x = 0.0f, offset_y = 0.0f, spread = 0.0f;
                color_t color = {};
                if (!document::read_float32(&reader, &blur) || !document::read_float32(&reader, &offset_x) || !document::read_float32(&reader, &offset_y) ||
                    !document::read_float32(&reader, &spread) || !_read_color(&reader, &color) || !document::read_end(&reader))
                {
                    _style_error(record, &entry, name, "'shadow' is blur, offset x, offset y, spread and a color");
                    return false;
                }
                style->shadow = {.blur = points(blur), .offset = {offset_x, offset_y}, .spread = points(spread), .color = color};
                return true;
            }
            _style_error(record, &entry, name, "unknown key '%.*s'", (int)key.length, key.data);
            return false;
        }

        // One `style` record's header: the name, and the state word after it inside the quoted
        // name. `style "game.button"` is the base and `style "game.button hovered"` a variant.
        struct _style_header_t
        {
            char name[128];
            uint32_t state; // 0 = the base, else (uint32_t)control_state_t - 1
            bool valid;
        };

        static _style_header_t _read_header(const document::record_t &record)
        {
            _style_header_t header = {};
            if (!record.name.length || record.name.length + 1 > sizeof(header.name))
            {
                set_error("%s:%u: a `style` record needs a quoted name", record.path ? record.path : "styles", record.line);
                return header;
            }
            memcpy(header.name, record.name.data, record.name.length);
            header.name[record.name.length] = 0;
            char *space = strchr(header.name, ' ');
            if (!space)
            {
                header.valid = true;
                return header;
            }
            *space = 0;
            const char *word = space + 1;
            for (uint32_t index = 1; index < CONTROL_STATE_COUNT; index++)
            {
                if (strcmp(word, STATE_WORDS[index]) == 0)
                {
                    header.state = index;
                    header.valid = true;
                    return header;
                }
            }
            set_error("%s:%u: style \"%s\": '%s' is not a state (hovered, active, focused, disabled)", record.path ? record.path : "styles", record.line, header.name, word);
            return header;
        }

        static const style_t *_state_slot(const named_style_t *style, uint32_t state)
        {
            switch (state)
            {
            case 1:
                return &style->hovered;
            case 2:
                return &style->active;
            case 3:
                return &style->focused;
            case 4:
                return &style->disabled;
            case 0:
            default:
                return &style->normal;
            }
        }

        static style_t *_state_slot(named_style_t *style, uint32_t state)
        {
            return (style_t *)_state_slot((const named_style_t *)style, state);
        }

        // What one style name gathered out of the file becomes, applied in one `set_style`.
        struct _gathered_t
        {
            char name[128];
            named_style_t style;
            _gathered_fill_t fill[CONTROL_STATE_COUNT];
            const char *face_source[CONTROL_STATE_COUNT];
            _token_binding_t tokens[CONTROL_STATE_COUNT][_TOKEN_PAINTS];
            bool has_base;
            bool failed; // a record of this name was wrong, so nothing of it is applied
        };

        bool styles_load(context_t context, const char *path)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: styles_load: invalid context");
                return false;
            }
            allocator_t *temporary = allocator_temporary();
            document::document_t file = {};
            if (!document::load(temporary, path, &file))
            {
                return false; // error() names the line
            }
            // One gathered entry per style name, on the frame's scratch: a list rather than a
            // fixed array, since a file has however many names it has and a cap would be a
            // number nobody could defend.
            list_t<_gathered_t> gathered;
            list_init(&gathered, temporary);
            bool complete = true;

            // Every `gradient` record before any style: a style may name one declared further down
            // the file, and a paint holds the pool's pointer, so the pool has to have it first. A
            // record is its own unit here as a style is - a bad one is skipped and the rest register
            // - except that **a name two records give registers neither**: which of the two the file
            // meant is not a question a loader should answer, the rule a style's second base record
            // and a sheet's second sprite follow, and the second record's line is what is named.
            for (document::record_t *record = document::find_next(&file, string("gradient"), nullptr); record; record = document::find_next(&file, string("gradient"), record))
            {
                gradient_t value = {};
                char name[128] = {};
                const char *where = record->path ? record->path : "styles";
                if (record->name.length == 0 || record->name.length + 1 > sizeof(name))
                {
                    set_error("%s:%u: a gradient record needs a name of at most %u bytes", where, record->line, (uint32_t)sizeof(name) - 1);
                    complete = false;
                    continue;
                }
                memcpy(name, record->name.data, record->name.length);
                const document::record_t *first = nullptr;
                bool repeated = false;
                for (document::record_t *other = document::find_next(&file, string("gradient"), nullptr); other; other = document::find_next(&file, string("gradient"), other))
                {
                    if (other != record && string_equals(other->name, record->name))
                    {
                        repeated = true;
                        first = !first && other->line < record->line ? other : first;
                    }
                }
                if (repeated)
                {
                    if (first)
                    {
                        set_error("%s:%u: gradient \"%s\": a second `gradient` record for one name (the first is at line %u), so neither is registered", where, record->line, name, first->line);
                    }
                    complete = false;
                    continue;
                }
                // At its length: the path is in front of every word the registration says.
                const char *context_text = string_format(allocator_temporary(), "%s:%u: gradient \"%s\"", where, record->line, name);
                const _named_gradient_t one = {name, &value};
                if (!gradient_read(*record, &value) || !_register_gradients(state, &one, 1, _gradient_origin_t::styles, context_text))
                {
                    complete = false;
                }
            }

            // The whole file is read before anything is applied, and a name's base and its
            // variants go in together - "a frame sees the old style or the new one, never a base
            // without its variants" is a property of the loader rather than of the record layout.
            for (document::record_t *record = document::find_next(&file, string("style"), nullptr); record; record = document::find_next(&file, string("style"), record))
            {
                _style_header_t header = _read_header(*record);
                if (!header.valid)
                {
                    complete = false;
                    continue;
                }
                _gathered_t *entry = nullptr;
                for (uint32_t index = 0; index < gathered.length; index++)
                {
                    if (strcmp(gathered.data[index].name, header.name) == 0)
                    {
                        entry = &gathered.data[index];
                        break;
                    }
                }
                if (!entry)
                {
                    if (header.state != 0)
                    {
                        // A variant of nothing. The base must come first in the file, so this is a
                        // typo in the name rather than an ordering a loader should be clever about.
                        set_error("%s:%u: style \"%s %s\": there is no `style \"%s\"` record before it", record->path ? record->path : "styles", record->line, header.name,
                                  STATE_WORDS[header.state], header.name);
                        complete = false;
                        continue;
                    }
                    entry = list_push_zeroed(&gathered);
                    snprintf(entry->name, sizeof(entry->name), "%s", header.name);
                }
                if (header.state == 0)
                {
                    if (entry->has_base)
                    {
                        set_error("%s:%u: style \"%s\": a second base record for one name", record->path ? record->path : "styles", record->line, header.name);
                        complete = false;
                        entry->failed = true;
                        continue;
                    }
                    entry->has_base = true;
                }
                style_t *slot = _state_slot(&entry->style, header.state);
                const char *face_source = nullptr;
                char source_text[160] = {}; // a paint's name as it is read; the fill's is copied into the gathered entry
                bool ok = true;
                for (uint32_t index = 0; index < record->entries.length; index++)
                {
                    const document::entry_t *attribute = record->entries.data[index];
                    if (attribute->kind != document::entry_kind_t::attribute)
                    {
                        continue;
                    }
                    if (!_read_field(state, context, slot, *record, *attribute, header.name, &entry->fill[header.state], entry->tokens[header.state], &face_source, source_text,
                                     sizeof(source_text)))
                    {
                        ok = false;
                        break;
                    }
                }
                if (!ok)
                {
                    // Skipped **whole**: a half-applied record is a skin nobody can reason about,
                    // and the message already names the line that was wrong.
                    complete = false;
                    entry->failed = true;
                    continue;
                }
                if (face_source)
                {
                    entry->face_source[header.state] = face_source; // the table's own string, which outlives this
                }
            }

            for (uint32_t index = 0; index < gathered.length; index++)
            {
                _gathered_t &one = gathered.data[index];
                if (one.failed || !one.has_base)
                {
                    continue;
                }
                _set_style(state, one.name, one.style); // which clears whatever sources were there - and resolves nothing: the table is resolved once, below
                _named_style_t *entry = _style_entry(state, one.name);
                for (uint32_t which = 0; which < CONTROL_STATE_COUNT; which++)
                {
                    const _gathered_fill_t &fill = one.fill[which];
                    _style_set_source(state, entry, which, {fill.source[0] ? fill.source : nullptr, fill.sprite, fill.said}, one.face_source[which]);
                    for (uint32_t paint = 0; paint < _TOKEN_PAINTS; paint++)
                    {
                        entry->tokens[which][paint] = one.tokens[which][paint];
                    }
                }
            }
            // The sprite fills through the one function every later change of theirs goes through,
            // so what a load makes of a sprite and what a registration makes of it cannot differ.
            // The whole table: a fill an earlier file left is derived from the same sheets as the
            // ones this file brought.
            _styles_resolve_sprites(state, nullptr);
            document::destroy(&file);
            return complete;
        }

        // ---- a sprite fill stays derived --------------------------------------------------------
        // **A paint that came from a sprite keeps referring to the sheet, not to the texture it
        // happened to hold.** It is derived from three things: the sheet registered under the
        // name, the sprite in it, and the words its record said - and not from a scale, which the
        // paint says as the sheet's density and the emission applies at whatever scale it draws at.
        // A derived value is sound only while it is derived again from
        // everything it depends on, so whenever one of the first two changes the fill is resolved
        // from all three once more: a sheet registered again under the same name - another
        // texture, a `-double` sheet, a re-read document. Done then and there, rather than inside
        // `theme_style`: a control asks that every frame for every state, and a lookup per ask
        // would be a hundred and fifty map probes a frame to serve something that happens twice in
        // a session. And the records are the group's, so what they hold is what every member draws.

        // The one door: the sprite's paint as the sheet makes it now, with the sub-fields the
        // record said laid over it and nothing else of the old paint kept. A sheet that no longer
        // has the sprite leaves the fill as it was rather than blanking it.
        void _sprite_fill(_context_t *state, const _fill_origin_t &origin, paint_t *fill)
        {
            paint_t paint = _sprite_paint_named(state, origin.name);
            if (paint.kind == paint_kind_t::unset)
            {
                return;
            }
            if (origin.said & _FILL_SAID_TINT)
            {
                paint.color = fill->color;
            }
            if (origin.said & _FILL_SAID_EDGES)
            {
                paint.edge_fit = fill->edge_fit;
            }
            if (origin.said & _FILL_SAID_CENTER)
            {
                paint.center_fit = fill->center_fit;
            }
            if (origin.said & _FILL_SAID_SCALE)
            {
                paint.pixel_scale = fill->pixel_scale;
            }
            if (origin.said & _FILL_SAID_DENSITY)
            {
                paint.density = fill->density;
            }
            if (origin.said & _FILL_SAID_TEXEL)
            {
                paint.texel_points = fill->texel_points;
            }
            if (origin.said & _FILL_SAID_ROTATE)
            {
                paint.rotation = fill->rotation;
            }
            if (origin.said & _FILL_SAID_SAMPLING)
            {
                paint.sampling = fill->sampling;
            }
            *fill = paint;
        }

        void _styles_resolve_sprites(_context_t *state, const char *sheet_name)
        {
            // The words a record said ride in its paint, and a sheet that no longer has a sprite
            // leaves the last good paint there.
            bool every = !sheet_name || !sheet_name[0];
            size_t length = every ? 0 : strlen(sheet_name);
            for (uint32_t index = 0; index < state->share->styles.length; index++)
            {
                _named_style_t &entry = state->share->styles.data[index];
                for (uint32_t which = 0; which < CONTROL_STATE_COUNT; which++)
                {
                    const _fill_origin_t &origin = entry.fill[which];
                    if (!origin.sprite || !origin.name)
                    {
                        continue;
                    }
                    // "<sheet>/<sprite>": when a sheet asked, the fills it can answer for
                    if (!every && (strncmp(origin.name, sheet_name, length) != 0 || origin.name[length] != '/'))
                    {
                        continue;
                    }
                    _sprite_fill(state, origin, &_state_slot(&entry.style, which)->fill);
                }
            }
        }

        // ---- a token stays bound ---------------------------------------------------------------
        // **A paint that names a theme color keeps naming it**: the color in
        // the style is only the result, so whenever the theme changes - set_theme in either form,
        // and theme_load into a context, which lands through it - every bound paint is worked out
        // again from the new tokens and its opacity. Then and there, as a sheet registered again
        // resolves its sprites, rather than inside `theme_style`, which a control asks every frame
        // for every state; and the whole table at once, on the calling thread, as set_style writes
        // it: no frame is begun in between, so none sees a name's base without its variants. The
        // records are the group's and so is the theme, so what they hold is what every member draws.

        void _styles_resolve_tokens(_context_t *state, const theme_t &theme)
        {
            for (uint32_t index = 0; index < state->share->styles.length; index++)
            {
                _named_style_t &entry = state->share->styles.data[index];
                for (uint32_t which = 0; which < CONTROL_STATE_COUNT; which++)
                {
                    style_t *style = _state_slot(&entry.style, which);
                    paint_t *paints[_TOKEN_PAINTS] = {&style->fill, &style->border, &style->text};
                    for (uint32_t paint = 0; paint < _TOKEN_PAINTS; paint++)
                    {
                        const _token_binding_t &binding = entry.tokens[which][paint];
                        if (binding.key)
                        {
                            *paints[paint] = _token_paint(theme, binding);
                        }
                    }
                }
            }
        }

        // ---- writing -------------------------------------------------------------------------

        static void _write_color(document::writer_t *writer, color_t color)
        {
            char hex[16];
            color_to_hex(hex, sizeof(hex), color, true);
            document::write_text(writer, string(hex)); // hex, because that is what a person pastes
        }

        // The registration an image paint's picture is under - the one whose texture or surface
        // it carries - or null: the name a paint from code is saved by, and the density it is
        // read back with.
        static const _image_entry_t *_image_of(_context_t *state, const paint_t &paint)
        {
            for (uint32_t index = 0; index < state->share->images.length; index++)
            {
                const _image_entry_t &entry = state->share->images.data[index];
                bool same = entry.image.surface && entry.image.surface == paint.surface;
#if !defined(PYCO_NO_GRAPHICS)
                same = same || (handle_is_valid(entry.image.texture.handle) && entry.image.texture.handle.value == paint.texture.handle.value);
#endif
                if (same)
                {
                    return &entry;
                }
            }
            return nullptr;
        }

        // A paint back out. A paint bound to a token is written as the token, never as the color it
        // stands at now - the theme it was saved under is not the file's. A sprite is written by the
        // name it came from, and an image a record named by that name with the region and slices it
        // gave; a paint set from code carries no name, so the registered image whose texture or
        // surface it is stands in - and when it is neither, there is nothing honest to write and the
        // save is refused. `origin` is null for a border or a text, which a file never reads from a
        // name.
        static bool _write_paint(_context_t *state, document::record_t *record, const char *key, const paint_t &paint, const _fill_origin_t *origin, const _token_binding_t &token,
                                 const char *style_name)
        {
            document::writer_t writer = document::write(record, string(key));
            if (token.key)
            {
                document::write_identifier(&writer, string("token"));
                document::write_identifier(&writer, string(_theme_color_key_name(token.key)));
                if (token.opacity != 1.0f)
                {
                    document::write_float32(&writer, token.opacity);
                }
                document::write_end(&writer);
                return true;
            }
            switch (paint.kind)
            {
            case paint_kind_t::solid:
                _write_color(&writer, paint.color);
                break;
            case paint_kind_t::gradient:
            {
                document::write_identifier(&writer, string("gradient"));
                const gradient_geometry_t &geometry = paint.geometry;
                bool placed = !_points_zero(geometry); // zero points are left out: the kind's default placement
                if (paint.gradient)
                {
                    // A run is written as the name its pool slot has - which is also why a run set
                    // from code, one the pool never held, has nothing honest to write.
                    const char *gradient_name = _gradient_name(state, paint.gradient);
                    if (!gradient_name)
                    {
                        document::write_end(&writer);
                        set_error("ui: styles_save: style \"%s\": the %s is a gradient whose run is not registered, so it has no name to write", style_name, key);
                        return false;
                    }
                    document::write_text(&writer, string(gradient_name));
                }
                else
                {
                    _write_color(&writer, paint.color);
                    _write_color(&writer, paint.color_end);
                }
                // The kind when it is not linear, or when points follow it in the named form (whose
                // numbers come only after a kind); the points when they are not the default's zero.
                if (geometry.kind != gradient_kind_t::linear || (paint.gradient && placed))
                {
                    document::write_identifier(&writer, string(KIND_WORDS[minimum((uint32_t)geometry.kind, 2u)]));
                }
                if (placed)
                {
                    document::write_float32(&writer, geometry.start.x);
                    document::write_float32(&writer, geometry.start.y);
                    document::write_float32(&writer, geometry.end.x);
                    document::write_float32(&writer, geometry.end.y);
                }
                break;
            }
            case paint_kind_t::image:
            {
                if (origin && origin->name && origin->sprite)
                {
                    document::write_identifier(&writer, string("sprite"));
                    document::write_text(&writer, string(origin->name));
                    break;
                }
                const char *image_name = origin ? origin->name : nullptr;
                if (!image_name)
                {
                    const _image_entry_t *registered = _image_of(state, paint);
                    image_name = registered ? registered->name : nullptr;
                }
                if (!image_name)
                {
                    document::write_end(&writer);
                    set_error("ui: styles_save: style \"%s\": the %s is an image whose texture is not registered, so it has no name to write", style_name, key);
                    return false;
                }
                document::write_identifier(&writer, string("image"));
                document::write_text(&writer, string(image_name));
                document::write_float32(&writer, paint.source.x);
                document::write_float32(&writer, paint.source.y);
                document::write_float32(&writer, paint.source.width);
                document::write_float32(&writer, paint.source.height);
                if (paint.slices.left.set || paint.slices.top.set || paint.slices.right.set || paint.slices.bottom.set)
                {
                    document::write_identifier(&writer, string("slices"));
                    document::write_float32(&writer, paint.slices.left.value);
                    document::write_float32(&writer, paint.slices.top.value);
                    document::write_float32(&writer, paint.slices.right.value);
                    document::write_float32(&writer, paint.slices.bottom.value);
                }
                break;
            }
            case paint_kind_t::unset:
            default:
                document::write_end(&writer);
                return true;
            }
            document::write_end(&writer);
            return true;
        }

        static bool _style_says_anything(const style_t &style)
        {
            if (style.fill.kind != paint_kind_t::unset || style.border.kind != paint_kind_t::unset || style.text.kind != paint_kind_t::unset)
            {
                return true;
            }
            if (style.border_width.set || style.font_size.set || style.icon_size.set || style.opacity.set)
            {
                return true;
            }
            if (style.corner_radius.top_left.set || style.corner_radius.top_right.set || style.corner_radius.bottom_right.set || style.corner_radius.bottom_left.set)
            {
                return true;
            }
            return handle_is_valid(style.face.handle) || style.shadow.color.a > 0.0f;
        }

        static bool _write_style(_context_t *state, document::document_t *file, document::record_t **previous, const _named_style_t &entry, uint32_t which)
        {
            const style_t &style = *_state_slot(&entry.style, which);
            if (which != 0 && !_style_says_anything(style))
            {
                return true; // a state the skin says nothing about is not a record
            }
            char header[192];
            if (which == 0)
            {
                snprintf(header, sizeof(header), "%s", entry.name);
            }
            else
            {
                snprintf(header, sizeof(header), "%s %s", entry.name, STATE_WORDS[which]);
            }
            if (*previous && !document::add_blank(*previous)) // a blank line between records, as theme_save writes
            {
                return false; // said by add_blank
            }
            document::record_t *record = document::add(file, string("style"), string(header));
            if (!record)
            {
                return false;
            }
            *previous = record;
            // **A variant that says only some of an image paint is written back as only that.**
            // Such a paint is an image with no texture, no surface and no region - which is exactly
            // what the merge wants, since the base supplies all three - so writing it as a whole
            // `fill` would ask for a picture that is not there and refuse the save. What it carries
            // is its sub-fields, each written below only when it is set: the tint here, and the
            // fits, the scale, the density, the texel, the turn and the sampling after it. A tint that is not set is not
            // written either - a variant saying only `fill_sampling` read back with a transparent
            // `fill_tint` beside it would be a line the designer never wrote.
            const _fill_origin_t &origin = entry.fill[which];
            bool partial = style.fill.kind == paint_kind_t::image && !origin.name && !style.fill.surface && style.fill.source.width <= 0.0f;
#if !defined(PYCO_NO_GRAPHICS)
            partial = partial && !handle_is_valid(style.fill.texture.handle);
#endif
            if (partial)
            {
                if (style.fill.color.a != 0.0f)
                {
                    document::writer_t writer = document::write(record, string("fill_tint"));
                    _write_color(&writer, style.fill.color);
                    document::write_end(&writer);
                }
            }
            else if (style.fill.kind != paint_kind_t::unset && !_write_paint(state, record, "fill", style.fill, &origin, entry.tokens[which][_TOKEN_FILL], entry.name))
            {
                return false;
            }
            // **The sub-fields of a fill a record named are the ones that record said, and no
            // others.** Over a sprite the rest are the sheet's - derived, and resolved again
            // whenever it changes - so writing them would pin them: that is how a skin saved on a
            // Retina display came to say `fill_scale: 2` and draw its corners double at 1, and how
            // a sprite's own fits became lines the designer never wrote. Any other fill writes the
            // ones it carries: a variant's are all words its record said, and a paint from code
            // has nothing else to go by - but its density, which an `image` form reads back from
            // the picture's registration, is written only where it is another.
            bool image = style.fill.kind == paint_kind_t::image;
            bool named = origin.name != nullptr;
            if (image && named && (origin.said & _FILL_SAID_TINT))
            {
                document::writer_t writer = document::write(record, string("fill_tint"));
                _write_color(&writer, style.fill.color);
                document::write_end(&writer);
            }
            if (image && (named ? (origin.said & _FILL_SAID_EDGES) != 0 : style.fill.edge_fit != image_fit_t::unset))
            {
                document::write_enum(record, string("fill_edges"), FIT_WORDS, (uint32_t)PYCO_COUNT_OF(FIT_WORDS), style.fill.edge_fit == image_fit_t::tile ? 1u : 0u);
            }
            if (image && (named ? (origin.said & _FILL_SAID_CENTER) != 0 : style.fill.center_fit != image_fit_t::unset))
            {
                document::write_enum(record, string("fill_center"), FIT_WORDS, (uint32_t)PYCO_COUNT_OF(FIT_WORDS), style.fill.center_fit == image_fit_t::tile ? 1u : 0u);
            }
            if (image && (named ? (origin.said & _FILL_SAID_SCALE) != 0 : style.fill.pixel_scale > 0.0f))
            {
                document::write_float32(record, string("fill_scale"), style.fill.pixel_scale);
            }
            if (image)
            {
                bool density = false;
                if (named)
                {
                    density = (origin.said & _FILL_SAID_DENSITY) != 0;
                }
                else if (partial)
                {
                    density = style.fill.density > 0.0f; // no picture to read one from: said where it is set
                }
                else
                {
                    const _image_entry_t *registered = _image_of(state, style.fill);
                    density = registered && _paint_density(style.fill) != _registered_density(*registered);
                }
                if (density)
                {
                    document::write_float32(record, string("fill_density"), _paint_density(style.fill));
                }
            }
            // A pattern's texel has no default a registration could give it - 0 is no pattern - so
            // a paint from code writes the one it carries; a named fill, the one its record said.
            if (image && (named ? (origin.said & _FILL_SAID_TEXEL) != 0 : style.fill.texel_points > 0.0f))
            {
                document::write_float32(record, string("fill_texel"), style.fill.texel_points);
            }
            if (image && (named ? (origin.said & _FILL_SAID_ROTATE) != 0 : style.fill.rotation != rotation_t::none))
            {
                document::write_uint32(record, string("fill_rotate"), style.fill.rotation == rotation_t::quarter ? 90u : (style.fill.rotation == rotation_t::half ? 180u : 270u));
            }
            if (image && (named ? (origin.said & _FILL_SAID_SAMPLING) != 0 : style.fill.sampling != image_sampling_t::automatic))
            {
                document::write_enum(record, string("fill_sampling"), SAMPLING_WORDS, (uint32_t)PYCO_COUNT_OF(SAMPLING_WORDS), style.fill.sampling == image_sampling_t::nearest ? 1u : 0u);
            }
            if (style.border.kind != paint_kind_t::unset && !_write_paint(state, record, "border", style.border, nullptr, entry.tokens[which][_TOKEN_BORDER], entry.name))
            {
                return false;
            }
            if (style.text.kind != paint_kind_t::unset && !_write_paint(state, record, "text", style.text, nullptr, entry.tokens[which][_TOKEN_TEXT], entry.name))
            {
                return false;
            }
            if (handle_is_valid(style.face.handle))
            {
                const char *face_name = entry.face_source[which] ? entry.face_source[which] : _face_name(state, style.face);
                if (!face_name)
                {
                    set_error("ui: styles_save: style \"%s\": the face is not registered, so it has no name to write (register_face names one)", entry.name);
                    return false;
                }
                document::write_text(record, string("face"), string(face_name));
            }
            if (style.font_size.set)
            {
                document::write_float32(record, string("font_size"), style.font_size.value);
            }
            if (style.icon_size.set)
            {
                document::write_float32(record, string("icon_size"), style.icon_size.value);
            }
            if (style.opacity.set)
            {
                document::write_float32(record, string("opacity"), style.opacity.value);
            }
            if (style.border_width.set)
            {
                document::write_float32(record, string("border_width"), style.border_width.value);
            }
            if (style.corner_radius.top_left.set || style.corner_radius.top_right.set || style.corner_radius.bottom_right.set || style.corner_radius.bottom_left.set)
            {
                document::writer_t writer = document::write(record, string("corner_radius"));
                bool uniform = style.corner_radius.top_left.value == style.corner_radius.top_right.value && style.corner_radius.top_left.value == style.corner_radius.bottom_right.value &&
                               style.corner_radius.top_left.value == style.corner_radius.bottom_left.value;
                document::write_float32(&writer, style.corner_radius.top_left.value);
                if (!uniform)
                {
                    document::write_float32(&writer, style.corner_radius.top_right.value);
                    document::write_float32(&writer, style.corner_radius.bottom_right.value);
                    document::write_float32(&writer, style.corner_radius.bottom_left.value);
                }
                document::write_end(&writer);
            }
            if (style.shadow.color.a > 0.0f)
            {
                document::writer_t writer = document::write(record, string("shadow"));
                document::write_float32(&writer, style.shadow.blur.value);
                document::write_float32(&writer, style.shadow.offset.x);
                document::write_float32(&writer, style.shadow.offset.y);
                document::write_float32(&writer, style.shadow.spread.value);
                _write_color(&writer, style.shadow.color);
                document::write_end(&writer);
            }
            return true;
        }

        bool styles_save(context_t context, const char *path)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: styles_save: invalid context");
                return false;
            }
            allocator_t *temporary = allocator_temporary();
            document::document_t file = {};
            document::init(temporary, &file);
            document::record_t *previous = nullptr;
            bool ok = true;
            // The gradients a style file declared, in the pool's order, before the styles that name them.
            for (uint32_t slot = 0; state->share->gradients && slot < MAXIMUM_GRADIENTS; slot++)
            {
                const _gradient_slot_t &entry = state->share->gradients[slot];
                if (!entry.name || entry.origin != _gradient_origin_t::styles)
                {
                    continue;
                }
                previous = !previous || document::add_blank(previous) ? document::add(&file, string("gradient"), string(entry.name)) : nullptr;
                if (!previous)
                {
                    ok = false; // said by the door that refused: nothing saved
                    break;
                }
                gradient_write(previous, entry.value);
            }
            for (uint32_t index = 0; index < state->share->styles.length && ok; index++)
            {
                const _named_style_t &entry = state->share->styles.data[index];
                if (!_style_says_anything(entry.style.normal))
                {
                    continue; // set_style(name, {}) is how a skin is removed: an empty style is not a record
                }
                for (uint32_t which = 0; which < CONTROL_STATE_COUNT && ok; which++)
                {
                    ok = _write_style(state, &file, &previous, entry, which);
                }
            }
            ok = ok && document::save(file, path);
            document::destroy(&file);
            return ok;
        }
    } // namespace ui
} // namespace pyco
