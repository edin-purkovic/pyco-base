// sheet.cpp - a sprite sheet: a name to a region and its nine-slice insets, at a pixel scale,
// and the .pdoc round trip over it. The same shape theme.cpp has and for the same reason - a
// sheet_t is data and a sheet file is a document, so neither belongs beside a renderer.
//
// The struct is what everything here is about: `sheet_add` fills it and `sheet_load` fills the
// same fields from a document, adding nothing an app cannot say in code. A game that ships no
// sheet file loses nothing, which is what "code first, a file is a serialisation" means.

#include "internal.h"

namespace pyco
{
    namespace ui
    {
        // ---- the struct -------------------------------------------------------------------

        static allocator_t *_sheet_allocator(sheet_t *sheet)
        {
            if (!sheet->allocator)
            {
                sheet->allocator = allocator_default();
            }
            return sheet->allocator;
        }

        // The sprites are kept sorted by name, so sheet_find is a binary search and a duplicate is
        // found by the same walk that decides where a new one goes. `place` is where the name
        // belongs whether or not it is there already.
        static bool _sheet_place(const sheet_t &sheet, const char *name, uint32_t *place)
        {
            uint32_t low = 0;
            uint32_t high = sheet.sprites.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                int32_t order = strcmp(sheet.sprites.data[middle].name, name);
                if (order == 0)
                {
                    *place = middle;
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
            *place = low;
            return false;
        }

        // Null on a refused room, nothing written.
        static char *_copy_text(allocator_t *allocator, string_t text)
        {
            char *copy = (char *)allocate(allocator, (size_t)text.length + 1);
            if (!copy)
            {
                return nullptr;
            }
            if (text.length)
            {
                memcpy(copy, text.data, text.length);
            }
            copy[text.length] = 0;
            return copy;
        }

        void sheet_init(sheet_t *sheet, allocator_t *allocator, uint32_t width, uint32_t height, float32_t pixel_scale)
        {
            sheet_free(sheet);
            sheet->allocator = allocator ? allocator : allocator_default();
            sheet->width = width;
            sheet->height = height;
            sheet->pixel_scale = pixel_scale;
            list_init(&sheet->sprites, sheet->allocator);
        }

        void sheet_set_source(sheet_t *sheet, const char *name, const char *image)
        {
            if (!sheet)
            {
                return;
            }
            allocator_t *allocator = _sheet_allocator(sheet);
            if (sheet->name)
            {
                free(allocator, sheet->name, strlen(sheet->name) + 1);
            }
            if (sheet->image)
            {
                free(allocator, sheet->image, strlen(sheet->image) + 1);
            }
            sheet->name = name ? _copy_text(allocator, string(name)) : nullptr;
            sheet->image = image ? _copy_text(allocator, string(image)) : nullptr;
        }

        void sheet_free(sheet_t *sheet)
        {
            if (!sheet)
            {
                return;
            }
            allocator_t *allocator = sheet->allocator;
            if (allocator)
            {
                for (uint32_t index = 0; index < sheet->sprites.length; index++)
                {
                    const char *name = sheet->sprites.data[index].name;
                    if (name)
                    {
                        free(allocator, (void *)name, strlen(name) + 1);
                    }
                }
                if (sheet->name)
                {
                    free(allocator, sheet->name, strlen(sheet->name) + 1);
                }
                if (sheet->image)
                {
                    free(allocator, sheet->image, strlen(sheet->image) + 1);
                }
                if (sheet->image_path)
                {
                    free(allocator, sheet->image_path, strlen(sheet->image_path) + 1);
                }
            }
            list_free(&sheet->sprites);
            *sheet = {};
        }

        // The geometry a sprite has to satisfy to be in this sheet at all: inside the image, and
        // its insets inside itself. Both are caught here rather than at the draw, where a region
        // outside the image is a sample of whatever is next to it and an inset past its own region
        // is a corner made of the sprite beside it.
        // "path:line: " when the sprite came from a document and "" when it was added in code.
        // The buffer is a path's worth: a message that truncates loses the very line number it
        // exists to carry, which is how the first cut of this lost every one of them.
        struct _sheet_place_t
        {
            char text[filesystem::MAXIMUM_PATH + 32];
        };

        static _sheet_place_t _sheet_where(const char *where, uint32_t line)
        {
            _sheet_place_t place = {};
            if (where)
            {
                snprintf(place.text, sizeof(place.text), "%s:%u: ", where, line);
            }
            return place;
        }

        static bool _sprite_geometry(const sheet_t &sheet, const sprite_t &sprite, const char *where, uint32_t line)
        {
            const char *name = sprite.name ? sprite.name : "";
            _sheet_place_t place = _sheet_where(where, line);
            if (sprite.region.width <= 0.0f || sprite.region.height <= 0.0f)
            {
                set_error("%ssheet: sprite '%s' has an empty region", place.text, name);
                return false;
            }
            if (sheet.width && sheet.height &&
                (sprite.region.x < 0.0f || sprite.region.y < 0.0f ||
                 sprite.region.x + sprite.region.width > (float32_t)sheet.width ||
                 sprite.region.y + sprite.region.height > (float32_t)sheet.height))
            {
                set_error("%ssheet: sprite '%s' region %g, %g, %g, %g is outside the image (%u x %u)", place.text, name,
                          sprite.region.x, sprite.region.y, sprite.region.width, sprite.region.height, sheet.width, sheet.height);
                return false;
            }
            float32_t left = sprite.slices.left.set ? sprite.slices.left.value : 0.0f;
            float32_t top = sprite.slices.top.set ? sprite.slices.top.value : 0.0f;
            float32_t right = sprite.slices.right.set ? sprite.slices.right.value : 0.0f;
            float32_t bottom = sprite.slices.bottom.set ? sprite.slices.bottom.value : 0.0f;
            if (left < 0.0f || top < 0.0f || right < 0.0f || bottom < 0.0f ||
                left + right > sprite.region.width || top + bottom > sprite.region.height)
            {
                set_error("%ssheet: sprite '%s' insets %g, %g, %g, %g do not fit its %g x %g region", place.text, name,
                          left, top, right, bottom, sprite.region.width, sprite.region.height);
                return false;
            }
            return true;
        }

        static bool _sheet_add(sheet_t *sheet, const sprite_t &sprite, const char *where, uint32_t line)
        {
            if (!sprite.name || !sprite.name[0])
            {
                set_error("sheet: a sprite needs a name");
                return false;
            }
            if (!_sprite_geometry(*sheet, sprite, where, line))
            {
                return false;
            }
            allocator_t *allocator = _sheet_allocator(sheet);
            if (!sheet->sprites.allocator)
            {
                list_init(&sheet->sprites, allocator);
            }
            uint32_t place = 0;
            if (_sheet_place(*sheet, sprite.name, &place))
            {
                set_error("%ssheet: a sprite named '%s' is already in the sheet", _sheet_where(where, line).text, sprite.name);
                return false;
            }
            // Its name and its place had before the sheet changes: refused, the sheet as it was, said.
            char *name = _copy_text(allocator, string(sprite.name));
            sprite_t added = sprite;
            added.name = name;
            if (!name || !list_insert(&sheet->sprites, place, added))
            {
                if (name)
                {
                    free(allocator, name, strlen(name) + 1);
                }
                set_error("%ssheet: the room for the sprite '%s' was refused", _sheet_where(where, line).text, sprite.name);
                return false;
            }
            return true;
        }

        bool sheet_add(sheet_t *sheet, const sprite_t &sprite)
        {
            if (!sheet)
            {
                set_error("sheet_add: no sheet");
                return false;
            }
            return _sheet_add(sheet, sprite, nullptr, 0);
        }

        const sprite_t *sheet_find(const sheet_t &sheet, const char *name)
        {
            uint32_t place = 0;
            if (!name || !name[0] || !sheet.sprites.length || !_sheet_place(sheet, name, &place))
            {
                return nullptr; // a lookup miss, never error()
            }
            return &sheet.sprites.data[place];
        }

        // ---- a sprite as a paint ----------------------------------------------------------

        // **A sprite says its sheet's density, and the scale is the emission's**:
        // the paint is drawn at the scale it draws at over the density, rounded down to a
        // whole number (_paint_pixel_scale), which is the only right answer for a `-double` sheet
        // and the same paint's answer in every zoom. The density is said even where the sheet's is
        // 1: it is a fact of the picture, and a variant whose own picture this is must not inherit
        // a `-double` base's in the merge.
        static float32_t _sheet_density(const sheet_t &sheet) { return sheet.pixel_scale > 0.0f ? sheet.pixel_scale : 1.0f; }

        static paint_t _sprite_paint(const sheet_t &sheet, const sprite_t &sprite)
        {
            paint_t paint = {};
            paint.kind = paint_kind_t::image;
            paint.color = {1.0f, 1.0f, 1.0f, 1.0f};
            paint.source = sprite.region;
            paint.slices = sprite.slices;
            paint.edge_fit = sprite.edge_fit;
            paint.center_fit = sprite.center_fit;
            paint.density = _sheet_density(sheet);
            return paint;
        }

#if !defined(PYCO_NO_GRAPHICS)
        paint_t sprite_paint(const sheet_t &sheet, const sprite_t &sprite, graphics::texture_t texture)
        {
            paint_t paint = _sprite_paint(sheet, sprite);
            paint.texture = texture;
            return paint;
        }
#endif

        paint_t sprite_paint(const sheet_t &sheet, const sprite_t &sprite, const shapes::surface_t *surface)
        {
            paint_t paint = _sprite_paint(sheet, sprite);
            paint.surface = surface;
            return paint;
        }

        // ---- registered sheets ------------------------------------------------------------

#if !defined(PYCO_NO_GRAPHICS)
        void register_sheet(context_t context, const char *name, const sheet_t *sheet, graphics::texture_t texture)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: register_sheet: invalid context");
                return;
            }
            if (!sheet)
            {
                set_error("ui: register_sheet(%s): no sheet", name ? name : "");
                return;
            }
            register_image(context, name, texture);
            _image_entry_t *entry = _image_entry(state, name, "register_sheet");
            if (entry)
            {
                entry->sheet = sheet;
                // A skin loaded from a file keeps the *name* a fill came from, so registering this
                // sheet again - a different texture, a `-double` sheet, a re-read document -
                // resolves every fill built from it again, without the file being read again.
                _styles_resolve_sprites(state, name);
            }
        }
#endif

        void register_sheet(context_t context, const char *name, const sheet_t *sheet, const shapes::surface_t *surface)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: register_sheet: invalid context");
                return;
            }
            if (!sheet)
            {
                set_error("ui: register_sheet(%s): no sheet", name ? name : "");
                return;
            }
            register_image(context, name, surface);
            _image_entry_t *entry = _image_entry(state, name, "register_sheet");
            if (entry)
            {
                entry->sheet = sheet;
                // A skin loaded from a file keeps the *name* a fill came from, so registering this
                // sheet again - a different texture, a `-double` sheet, a re-read document -
                // resolves every fill built from it again, without the file being read again.
                _styles_resolve_sprites(state, name);
            }
        }

        paint_t sprite_paint(context_t context, const char *qualified_name)
        {
            _context_t *state = _context(context);
            return state ? _sprite_paint_named(state, qualified_name) : paint_t{};
        }

        float32_t _registered_density(const _image_entry_t &entry) { return entry.sheet ? _sheet_density(*entry.sheet) : 1.0f; }

        paint_t _sprite_paint_named(_context_t *state, const char *qualified_name)
        {
            const char *separator = qualified_name ? strchr(qualified_name, '/') : nullptr;
            if (!separator || separator == qualified_name || !separator[1])
            {
                return {}; // the theme's "no skin for this" answer: a control asks every frame
            }
            char sheet_name[128];
            size_t length = (size_t)(separator - qualified_name);
            if (length + 1 > sizeof(sheet_name))
            {
                return {};
            }
            memcpy(sheet_name, qualified_name, length);
            sheet_name[length] = 0;
            const uint32_t *index = map_get(&state->share->image_names, hash_text(sheet_name));
            if (!index)
            {
                return {};
            }
            const _image_entry_t &entry = state->share->images.data[*index];
            if (!entry.sheet)
            {
                return {};
            }
            const sprite_t *sprite = sheet_find(*entry.sheet, separator + 1);
            if (!sprite)
            {
                return {};
            }
            paint_t paint = _sprite_paint(*entry.sheet, *sprite);
#if !defined(PYCO_NO_GRAPHICS)
            paint.texture = entry.image.texture;
#endif
            paint.surface = entry.image.surface;
            return paint;
        }

        // ---- the document ------------------------------------------------------------------
        // The serialisation of the struct above, and nothing more. Flat records, references by
        // name, nothing nested - the format's own rules - so a `sheet` record says what the image
        // is and one `sprite` record per region follows it.

        // `image_fit_t` has three values and only two spellings - unset *reads* as stretch but is
        // not the same field state, and a round trip has to keep them apart or every plain sprite
        // grows two lines on its second save. So the two names are matched by hand rather than
        // through read_enum's index, which would have to name unset something.
        static bool _read_fit(const document::record_t &record, const char *key, image_fit_t *fit)
        {
            if (!document::has(record, string(key)))
            {
                return true; // absent: left unset, which the emission reads as stretch
            }
            document::reader_t reader = document::read(record, string(key));
            string_t value = {};
            if (!document::read_identifier(&reader, &value) || !document::read_end(&reader))
            {
                return false;
            }
            if (string_equals(value, string("stretch")))
            {
                *fit = image_fit_t::stretch;
                return true;
            }
            if (string_equals(value, string("tile")))
            {
                *fit = image_fit_t::tile;
                return true;
            }
            set_error("%s:%u: sheet: '%s' is stretch or tile, got '%.*s'", record.path ? record.path : "", record.line, key,
                      (int)value.length, value.data);
            return false;
        }

        bool sheet_load(const char *path, sheet_t *sheet, allocator_t *allocator)
        {
            if (!sheet || !path)
            {
                set_error("sheet_load: no sheet or no path");
                return false;
            }
            document::document_t file = {}; // load() inits over what is there: never hand it stack garbage
            if (!document::load(allocator_temporary(), path, &file))
            {
                return false;
            }
            document::record_t *header = document::find_next(&file, string("sheet"), nullptr);
            if (!header)
            {
                set_error("%s: no `sheet` record", path);
                document::destroy(&file);
                return false;
            }
            string_t image = {};
            uint32_t width = 0;
            uint32_t height = 0;
            float32_t pixel_scale = 1.0f;
            document::reader_t image_reader = document::read(*header, string("image"));
            document::reader_t size = document::read(*header, string("size"));
            bool ok = document::read_text(&image_reader, allocator_temporary(), &image) && document::read_end(&image_reader) &&
                      document::read_uint32(&size, &width) && document::read_uint32(&size, &height) && document::read_end(&size);
            if (ok && document::has(*header, string("pixel_scale")))
            {
                ok = document::read_float32(*header, string("pixel_scale"), &pixel_scale);
            }
            if (!ok)
            {
                document::destroy(&file);
                return false;
            }
            // Nothing is written into the caller's sheet until the whole document reads, so a
            // failed load leaves the sheet it was handed exactly as it was - the rule theme_load
            // follows, and the only one an app can build a retry on.
            sheet_t loaded = {};
            sheet_init(&loaded, allocator ? allocator : sheet->allocator, width, height, pixel_scale);
            char header_name[128] = {};
            if (header->name.length + 1 > sizeof(header_name))
            {
                set_error("%s:%u: sheet: the sheet's name is longer than %zu characters", path, header->line, sizeof(header_name) - 1);
                sheet_free(&loaded);
                return false;
            }
            if (header->name.length)
            {
                memcpy(header_name, header->name.data, header->name.length);
            }
            sheet_set_source(&loaded, header_name[0] ? header_name : nullptr, image.data);
            // ...and where that resolves to, which is what opens: the document's own folder, so an
            // app loads the image without knowing where the document came from.
            loaded.image_path = filesystem::path_join(loaded.allocator, filesystem::path_directory(string(path)), image);
            for (document::record_t *record = document::find_next(&file, string("sprite"), nullptr); record;
                 record = document::find_next(&file, string("sprite"), record))
            {
                char name[128];
                if (record->name.length == 0)
                {
                    set_error("%s:%u: sheet: a sprite record needs a name", path, record->line);
                    ok = false;
                    break;
                }
                if (record->name.length + 1 > sizeof(name))
                {
                    set_error("%s:%u: sheet: a sprite's name is longer than %zu characters", path, record->line, sizeof(name) - 1);
                    ok = false;
                    break;
                }
                memcpy(name, record->name.data, record->name.length);
                name[record->name.length] = 0;
                sprite_t sprite = {};
                sprite.name = name;
                document::reader_t region = document::read(*record, string("region"));
                if (!document::read_float32(&region, &sprite.region.x) || !document::read_float32(&region, &sprite.region.y) ||
                    !document::read_float32(&region, &sprite.region.width) || !document::read_float32(&region, &sprite.region.height) ||
                    !document::read_end(&region))
                {
                    ok = false;
                    break;
                }
                if (document::has(*record, string("slices")))
                {
                    document::reader_t slices = document::read(*record, string("slices"));
                    float32_t values[4] = {};
                    if (!document::read_float32(&slices, &values[0]) || !document::read_float32(&slices, &values[1]) ||
                        !document::read_float32(&slices, &values[2]) || !document::read_float32(&slices, &values[3]) ||
                        !document::read_end(&slices))
                    {
                        ok = false;
                        break;
                    }
                    sprite.slices = {points(values[0]), points(values[1]), points(values[2]), points(values[3])};
                }
                if (!_read_fit(*record, "edges", &sprite.edge_fit) || !_read_fit(*record, "center", &sprite.center_fit))
                {
                    ok = false;
                    break;
                }
                if (!_sheet_add(&loaded, sprite, path, record->line))
                {
                    ok = false;
                    break;
                }
            }
            document::destroy(&file);
            if (!ok)
            {
                sheet_free(&loaded);
                return false;
            }
            sheet_free(sheet);
            *sheet = loaded;
            return true;
        }

        bool sheet_save(const sheet_t &sheet, const char *path)
        {
            document::document_t file = {}; // init() destroys a live document first: never hand it stack garbage
            document::init(allocator_temporary(), &file);
            document::record_t *header = document::add(&file, string("sheet"), string(sheet.name ? sheet.name : ""));
            if (!header)
            {
                document::destroy(&file); // said by add: the file is as it was
                return false;
            }
            document::write_text(header, string("image"), string(sheet.image ? sheet.image : ""));
            document::writer_t size = document::write(header, string("size"));
            document::write_uint32(&size, sheet.width);
            document::write_uint32(&size, sheet.height);
            document::write_end(&size);
            document::write_float32(header, string("pixel_scale"), sheet.pixel_scale > 0.0f ? sheet.pixel_scale : 1.0f);
            document::record_t *previous = header;
            for (uint32_t index = 0; index < sheet.sprites.length; index++)
            {
                const sprite_t &sprite = sheet.sprites.data[index];
                document::record_t *record = document::add_blank(previous) ? document::add(&file, string("sprite"), string(sprite.name)) : nullptr;
                if (!record)
                {
                    document::destroy(&file); // said by the door that refused: the file is as it was
                    return false;
                }
                document::writer_t region = document::write(record, string("region"));
                document::write_float32(&region, sprite.region.x);
                document::write_float32(&region, sprite.region.y);
                document::write_float32(&region, sprite.region.width);
                document::write_float32(&region, sprite.region.height);
                document::write_end(&region);
                if (sprite.slices.left.set || sprite.slices.top.set || sprite.slices.right.set || sprite.slices.bottom.set)
                {
                    document::writer_t slices = document::write(record, string("slices"));
                    document::write_float32(&slices, sprite.slices.left.set ? sprite.slices.left.value : 0.0f);
                    document::write_float32(&slices, sprite.slices.top.set ? sprite.slices.top.value : 0.0f);
                    document::write_float32(&slices, sprite.slices.right.set ? sprite.slices.right.value : 0.0f);
                    document::write_float32(&slices, sprite.slices.bottom.set ? sprite.slices.bottom.value : 0.0f);
                    document::write_end(&slices);
                }
                // Only what was set is written, so a round trip is exact: `stretch` is what unset
                // reads as, and writing it back would turn every plain sprite into two more lines.
                if (sprite.edge_fit != image_fit_t::unset)
                {
                    document::write_identifier(record, string("edges"), string(sprite.edge_fit == image_fit_t::tile ? "tile" : "stretch"));
                }
                if (sprite.center_fit != image_fit_t::unset)
                {
                    document::write_identifier(record, string("center"), string(sprite.center_fit == image_fit_t::tile ? "tile" : "stretch"));
                }
                previous = record;
            }
            bool saved = document::save(file, path);
            document::destroy(&file);
            return saved;
        }
    } // namespace ui
} // namespace pyco
