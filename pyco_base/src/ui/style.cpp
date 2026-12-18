// style.cpp - the ui core's styling: paints and styles merged one branch
// per field (a set field wins, an unset one inherits; image paints one level deeper), the
// inherited fields folded into the scope as boxes open, the named styles table with per-state
// overrides (filled from code and from the theme file) and the
// images a theme file names.

#include "internal.h"
#include <math.h> // floorf; isfinite: a size

namespace pyco
{
    namespace ui
    {
        // ---- blending ---------------------------------------------------------------------
        // Merging asks "which of these two applies"; blending asks "what is halfway between
        // them". A control ramping between its states is drawn with the second.

        static length_t _interpolate_length(length_t first, length_t second, float32_t amount)
        {
            if (!first.set && !second.set)
            {
                return {};
            }
            // Unset at one end is 0 at that end, not "keep the other": the endpoints have to be
            // what the two styles actually draw, or an appearing border snaps to its full width
            // at the first frame instead of growing into it.
            float32_t from = first.set ? first.value : 0.0f;
            float32_t to = second.set ? second.value : 0.0f;
            // Device pixels are a different unit, so a hairline may not be blended into a point
            // measure - the nearer end wins outright, as an identity does.
            bool device_pixels = (amount < 0.5f ? first : second).device_pixels;
            if (first.set && second.set && first.device_pixels != second.device_pixels)
            {
                return amount < 0.5f ? first : second;
            }
            return {interpolate(from, to, amount), true, device_pixels};
        }

        static corners_t _interpolate_corners(const corners_t &first, const corners_t &second, float32_t amount)
        {
            return {_interpolate_length(first.top_left, second.top_left, amount), _interpolate_length(first.top_right, second.top_right, amount),
                    _interpolate_length(first.bottom_right, second.bottom_right, amount), _interpolate_length(first.bottom_left, second.bottom_left, amount)};
        }

        paint_t interpolate_paint(const paint_t &first, const paint_t &second, float32_t amount)
        {
            // An unset end is the other's color at zero alpha, so a fill appearing fades in
            // rather than arriving whole. Two paints of different kinds cannot be blended as one
            // shape - a gradient is not a partly-solid fill - so the nearer end wins and only the
            // colors ramp, which is what keeps a state variant from flickering through a third
            // appearance nobody designed.
            if (first.kind == paint_kind_t::unset && second.kind == paint_kind_t::unset)
            {
                return {};
            }
            if (first.kind == paint_kind_t::unset || second.kind == paint_kind_t::unset)
            {
                const paint_t &set = first.kind == paint_kind_t::unset ? second : first;
                if (set.gradient)
                {
                    return amount < 0.5f ? first : second; // a run's stops have no alpha to ramp here: the nearer end, as for two kinds
                }
                paint_t faded = set;
                faded.color.a = 0.0f;
                faded.color_end.a = 0.0f;
                const paint_t &from = first.kind == paint_kind_t::unset ? faded : first;
                const paint_t &to = first.kind == paint_kind_t::unset ? second : faded;
                paint_t blended = set;
                blended.color = color_interpolate(from.color, to.color, amount);
                blended.color_end = color_interpolate(from.color_end, to.color_end, amount);
                return blended;
            }
            paint_t blended = amount < 0.5f ? first : second; // the identities: texture, source, slices, the fits, a gradient's run
            blended.color = color_interpolate(first.color, second.color, amount);
            if (first.kind == second.kind)
            {
                blended.color_end = color_interpolate(first.color_end, second.color_end, amount);
                // Two inline pairs laid the same way blend their axis as they blend their colors -
                // each resolved first, since a zero geometry is its kind's default placement and
                // not the point (0, 0). A run behind a pointer is an identity like a texture - two
                // runs cannot be blended into a third with nowhere to keep it - and so is a
                // geometry of another kind.
                if (!first.gradient && !second.gradient && first.geometry.kind == second.geometry.kind)
                {
                    gradient_geometry_t from = _gradient_laid(first.geometry);
                    gradient_geometry_t to = _gradient_laid(second.geometry);
                    blended.geometry.start = vector2_interpolate(from.start, to.start, amount);
                    blended.geometry.end = vector2_interpolate(from.end, to.end, amount);
                }
            }
            return blended;
        }

        style_t interpolate_style(const style_t &first, const style_t &second, float32_t amount)
        {
            style_t blended = {};
            blended.fill = interpolate_paint(first.fill, second.fill, amount);
            blended.border = interpolate_paint(first.border, second.border, amount);
            blended.border_width = _interpolate_length(first.border_width, second.border_width, amount);
            blended.corner_radius = _interpolate_corners(first.corner_radius, second.corner_radius, amount);
            blended.shadow.blur = _interpolate_length(first.shadow.blur, second.shadow.blur, amount);
            blended.shadow.spread = _interpolate_length(first.shadow.spread, second.shadow.spread, amount);
            blended.shadow.offset = vector2_interpolate(first.shadow.offset, second.shadow.offset, amount);
            blended.shadow.color = color_interpolate(first.shadow.color, second.shadow.color, amount);
            blended.text = interpolate_paint(first.text, second.text, amount);
            blended.font_size = _interpolate_length(first.font_size, second.font_size, amount);
            blended.icon_size = _interpolate_length(first.icon_size, second.icon_size, amount);
            blended.opacity = _interpolate_length(first.opacity, second.opacity, amount);
            // A face is an identity and never blends: half of one typeface is not a typeface.
            blended.face = (amount < 0.5f ? first : second).face;
            return blended;
        }

        // ---- merging --------------------------------------------------------------------

        static bool _color_set(color_t color) { return color.a != 0.0f; } // a tint's "unset" is {}: white when drawn

        paint_t checkerboard_paint(context_t context, float32_t square)
        {
            _context_t *state = _context(context);
            if (!state || !state->checkerboard.pixels || !(square > 0.0f))
            {
                return {};
            }
            paint_t paint = {};
            paint.kind = paint_kind_t::image;
            paint.color = {1.0f, 1.0f, 1.0f, 1.0f};
#if !defined(PYCO_NO_GRAPHICS)
            paint.texture = state->gpu.checkerboard; // invalid on a software context, where the surface is what is drawn
#endif
            paint.surface = &state->checkerboard;
            paint.center_fit = image_fit_t::tile;
            // One texel a cell, `square` points: a pattern's rule, drawn exactly at the scale the
            // emission draws at, so one paint is right in any zoom and across a
            // change of scale. Nearest, or the cells' edges are a blur of both greys.
            paint.texel_points = square;
            paint.sampling = image_sampling_t::nearest;
            return paint;
        }

        paint_t merge_paint(const paint_t &base, const paint_t &over)
        {
            if (over.kind == paint_kind_t::unset)
            {
                return base;
            }
            if (over.kind != paint_kind_t::image || base.kind != paint_kind_t::image)
            {
                return over;
            }
            // two image paints: the variant says only what changed
            paint_t merged = base;
            if (_color_set(over.color))
            {
                merged.color = over.color;
            }
#if !defined(PYCO_NO_GRAPHICS)
            if (handle_is_valid(over.texture.handle))
            {
                merged.texture = over.texture;
            }
#endif
            if (over.surface)
            {
                merged.surface = over.surface;
            }
            if (over.source.width > 0.0f || over.source.height > 0.0f)
            {
                merged.source = over.source;
            }
            if (over.slices.left.set || over.slices.top.set || over.slices.right.set || over.slices.bottom.set)
            {
                merged.slices = over.slices;
            }
            if (over.edge_fit != image_fit_t::unset)
            {
                merged.edge_fit = over.edge_fit;
            }
            if (over.center_fit != image_fit_t::unset)
            {
                merged.center_fit = over.center_fit;
            }
            if (over.pixel_scale > 0.0f)
            {
                merged.pixel_scale = over.pixel_scale;
            }
            if (over.texel_points > 0.0f)
            {
                merged.texel_points = over.texel_points;
            }
            if (over.density > 0.0f)
            {
                merged.density = over.density; // a variant whose picture is its own says it; a tint-only one keeps a `-double` base's
            }
            if (over.rotation != rotation_t::none)
            {
                merged.rotation = over.rotation; // none is unset: a file can only say a quarter, a half or three quarters
            }
            if (over.sampling != image_sampling_t::automatic)
            {
                merged.sampling = over.sampling;
            }
            return merged;
        }

        static length_t _merge_length(length_t base, length_t over) { return over.set ? over : base; }

        style_t merge_style(const style_t &base, const style_t &over)
        {
            style_t merged = {};
            merged.fill = merge_paint(base.fill, over.fill);
            merged.border = merge_paint(base.border, over.border);
            merged.border_width = _merge_length(base.border_width, over.border_width);
            merged.corner_radius.top_left = _merge_length(base.corner_radius.top_left, over.corner_radius.top_left);
            merged.corner_radius.top_right = _merge_length(base.corner_radius.top_right, over.corner_radius.top_right);
            merged.corner_radius.bottom_right = _merge_length(base.corner_radius.bottom_right, over.corner_radius.bottom_right);
            merged.corner_radius.bottom_left = _merge_length(base.corner_radius.bottom_left, over.corner_radius.bottom_left);
            merged.shadow = _color_set(over.shadow.color) ? over.shadow : base.shadow;
            merged.text = merge_paint(base.text, over.text);
            merged.face = handle_is_valid(over.face.handle) ? over.face : base.face;
            merged.font_size = _merge_length(base.font_size, over.font_size);
            merged.icon_size = _merge_length(base.icon_size, over.icon_size);
            merged.opacity = _merge_length(base.opacity, over.opacity);
            return merged;
        }

        // ---- the scope fold -------------------------------------------------------------

        bool _style_sets_scope(const style_t &style)
        {
            return style.text.kind != paint_kind_t::unset || handle_is_valid(style.face.handle) || style.font_size.set || style.icon_size.set || style.opacity.set;
        }

        bool _size_valid(const length_t &size) { return size.set && size.value > 0.0f && isfinite(size.value); }

        bool _fold_style(scope_t *scope, const style_t &style)
        {
            bool sizes = true;
            if (style.text.kind != paint_kind_t::unset)
            {
                scope->text = style.text;
            }
            if (handle_is_valid(style.face.handle))
            {
                scope->face = style.face;
            }
            if (style.font_size.set)
            {
                if (_size_valid(style.font_size))
                {
                    scope->font_size = style.font_size;
                }
                else
                {
                    sizes = false; // no size: the inherited one stands
                }
            }
            if (style.icon_size.set)
            {
                if (_size_valid(style.icon_size))
                {
                    scope->icon_size = style.icon_size;
                }
                else
                {
                    sizes = false;
                }
            }
            if (style.opacity.set)
            {
                float32_t inherited = scope->opacity.set ? scope->opacity.value : 1.0f;
                scope->opacity = points(clamp(inherited * style.opacity.value, 0.0f, 1.0f));
            }
            return sizes;
        }

        uint32_t _pack_color(color_t color, float32_t opacity)
        {
            float32_t channels[4] = {color.r, color.g, color.b, color.a * opacity};
            uint32_t packed = 0;
            for (uint32_t channel_index = 0; channel_index < 4; channel_index++)
            {
                float32_t value = clamp(channels[channel_index], 0.0f, 1.0f);
                packed |= (uint32_t)floorf(value * 255.0f + 0.5f) << (channel_index * 8);
            }
            return packed;
        }

        // ---- named styles and images ----------------------------------------------------

        const char *_copy_name(_context_t *state, const char *name)
        {
            size_t length = strlen(name);
            char *copy = (char *)allocate(state->share->allocator, length + 1);
            memcpy(copy, name, length + 1);
            return copy;
        }

        void _styles_init(_share_t *share)
        {
            list_init(&share->styles, share->allocator);
            map_init(&share->style_names, share->allocator);
            list_init(&share->images, share->allocator);
            map_init(&share->image_names, share->allocator);
            list_init(&share->faces, share->allocator);
            map_init(&share->face_names, share->allocator);
        }

        void _styles_free(_share_t *share)
        {
            for (uint32_t style_index = 0; style_index < share->styles.length; style_index++)
            {
                _style_clear_sources(share, &share->styles.data[style_index]);
                free(share->allocator, (void *)share->styles.data[style_index].name, strlen(share->styles.data[style_index].name) + 1);
            }
            for (uint32_t face_index = 0; face_index < share->faces.length; face_index++)
            {
                free(share->allocator, (void *)share->faces.data[face_index].name, strlen(share->faces.data[face_index].name) + 1);
            }
            for (uint32_t image_index = 0; image_index < share->images.length; image_index++)
            {
                free(share->allocator, (void *)share->images.data[image_index].name, strlen(share->images.data[image_index].name) + 1);
            }
            if (share->gradients)
            {
                for (uint32_t slot = 0; slot < MAXIMUM_GRADIENTS; slot++)
                {
                    if (share->gradients[slot].name)
                    {
                        free(share->allocator, (void *)share->gradients[slot].name, strlen(share->gradients[slot].name) + 1);
                    }
                }
                free(share->allocator, share->gradients, sizeof(_gradient_slot_t) * MAXIMUM_GRADIENTS);
                share->gradients = nullptr;
            }
            list_free(&share->styles);
            map_free(&share->style_names);
            list_free(&share->images);
            map_free(&share->image_names);
            list_free(&share->faces);
            map_free(&share->face_names);
        }

        // ---- the table's own doors -------------------------------------------------------
        // What `set_style` and the `.pdoc` serialisation in styles.cpp both go through, so the
        // entry, its name and the source names beside it are made and freed in one place.

        _named_style_t *_style_entry(_context_t *state, const char *name)
        {
            uint64_t key = hash_text(name);
            uint32_t *existing = map_get(&state->share->style_names, key);
            if (existing)
            {
                return &state->share->styles.data[*existing];
            }
            map_set(&state->share->style_names, key, state->share->styles.length);
            _named_style_t *entry = list_push_zeroed(&state->share->styles);
            entry->name = _copy_name(state, name);
            return entry;
        }

        void _style_clear_sources(_share_t *share, _named_style_t *entry)
        {
            for (uint32_t index = 0; index < CONTROL_STATE_COUNT; index++)
            {
                if (entry->fill[index].name)
                {
                    free(share->allocator, (void *)entry->fill[index].name, strlen(entry->fill[index].name) + 1);
                }
                entry->fill[index] = {}; // the words a record said go with the name they were said about
                for (uint32_t paint = 0; paint < _TOKEN_PAINTS; paint++)
                {
                    entry->tokens[index][paint] = {}; // ... and the theme colors its paints were bound to: what code says is concrete
                }
                if (entry->face_source[index])
                {
                    free(share->allocator, (void *)entry->face_source[index], strlen(entry->face_source[index]) + 1);
                    entry->face_source[index] = nullptr;
                }
            }
        }

        void _style_set_source(_context_t *state, _named_style_t *entry, uint32_t state_index, const _fill_origin_t &fill, const char *face)
        {
            if (state_index >= CONTROL_STATE_COUNT)
            {
                return;
            }
            entry->fill[state_index] = {fill.name ? _copy_name(state, fill.name) : nullptr, fill.name && fill.sprite, fill.said};
            if (face)
            {
                entry->face_source[state_index] = _copy_name(state, face);
            }
        }

        void register_face(context_t context, const char *name, pyco::text::face_t face)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: register_face: invalid context");
                return;
            }
            if (!name || !name[0])
            {
                set_error("ui: register_face: a face needs a name");
                return;
            }
            uint64_t key = hash_text(name);
            uint32_t *existing = map_get(&state->share->face_names, key);
            if (existing)
            {
                state->share->faces.data[*existing].face = face;
                return;
            }
            map_set(&state->share->face_names, key, state->share->faces.length);
            _face_entry_t *entry = list_push_zeroed(&state->share->faces);
            entry->name = _copy_name(state, name);
            entry->face = face;
        }

        pyco::text::face_t _face_by_name(_context_t *state, const char *name)
        {
            const uint32_t *index = name ? map_get(&state->share->face_names, hash_text(name)) : nullptr;
            return index ? state->share->faces.data[*index].face : pyco::text::face_t{};
        }

        const char *_face_name(_context_t *state, pyco::text::face_t face)
        {
            for (uint32_t index = 0; index < state->share->faces.length; index++)
            {
                if (state->share->faces.data[index].face.handle.value == face.handle.value)
                {
                    return state->share->faces.data[index].name;
                }
            }
            return nullptr;
        }

        const _image_entry_t *_image_by_name(_context_t *state, const char *name)
        {
            const uint32_t *index = name ? map_get(&state->share->image_names, hash_text(name)) : nullptr;
            return index ? &state->share->images.data[*index] : nullptr;
        }

        void _set_style(_context_t *state, const char *name, const named_style_t &style)
        {
            _named_style_t *entry = _style_entry(state, name);
            // A style set from code carries no source names, and a *replacement* must not keep
            // the ones the file it came from left behind - `styles_save` would then write a
            // sprite for a paint that is now a flat color, and a sheet registered again would
            // resolve it back into the sprite over what the code set.
            _style_clear_sources(state->share, entry);
            entry->style = style;
        }

        void set_style(context_t context, const char *name, const named_style_t &style)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: set_style: invalid context");
                return;
            }
            if (!name || !name[0])
            {
                set_error("ui: set_style: a style needs a name");
                return;
            }
            _set_style(state, name, style); // the records are the group's, and what every member draws
        }

        style_t theme_style(context_t context, const char *name, control_state_t state_kind)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: theme_style: invalid context");
                return {};
            }
            const uint32_t *index = name ? map_get(&state->share->style_names, hash_text(name)) : nullptr;
            if (!index)
            {
                return {}; // a theme without a skin for it: the tokens
            }
            // The record's own paints: a sprite fill holds no scale, so it is what every member of
            // the group draws, each at its own.
            const _named_style_t &entry = state->share->styles.data[*index];
            const style_t *over = nullptr;
            switch (state_kind)
            {
            case control_state_t::hovered:
                over = &entry.style.hovered;
                break;
            case control_state_t::active:
                over = &entry.style.active;
                break;
            case control_state_t::focused:
                over = &entry.style.focused;
                break;
            case control_state_t::disabled:
                over = &entry.style.disabled;
                break;
            case control_state_t::automatic:
            case control_state_t::normal:
            default:
                break;
            }
            return over ? merge_style(entry.style.normal, *over) : entry.style.normal;
        }

        _image_entry_t *_image_entry(_context_t *state, const char *name, const char *function)
        {
            if (!name || !name[0])
            {
                set_error("ui: %s: an image needs a name", function);
                return nullptr;
            }
            uint64_t key = hash_text(name);
            uint32_t *existing = map_get(&state->share->image_names, key);
            if (existing)
            {
                return &state->share->images.data[*existing];
            }
            map_set(&state->share->image_names, key, state->share->images.length);
            _image_entry_t *entry = list_push_zeroed(&state->share->images);
            entry->name = _copy_name(state, name);
            return entry;
        }

        // ---- named gradients ------------------------------------------------------------

        // The slot holding a name, or null.
        static _gradient_slot_t *_gradient_slot(_context_t *state, const char *name)
        {
            for (uint32_t slot = 0; state->share->gradients && slot < MAXIMUM_GRADIENTS; slot++)
            {
                if (state->share->gradients[slot].name && strcmp(state->share->gradients[slot].name, name) == 0)
                {
                    return &state->share->gradients[slot];
                }
            }
            return nullptr;
        }

        // Whether a name appears earlier in the batch, which makes it no new name the second time.
        static bool _earlier_in_batch(const _named_gradient_t *gradients, uint32_t index)
        {
            for (uint32_t earlier = 0; earlier < index; earlier++)
            {
                if (strcmp(gradients[earlier].name, gradients[index].name) == 0)
                {
                    return true;
                }
            }
            return false;
        }

        bool _register_gradients(_context_t *state, const _named_gradient_t *gradients, uint32_t count, _gradient_origin_t origin, const char *where, const gradient_t **registered)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                if (!gradients[index].name || !gradients[index].name[0] || !gradients[index].value)
                {
                    set_error("%s: a gradient needs a name and a run", where);
                    return false;
                }
            }
            if (!state->share->gradients)
            {
                state->share->gradients = allocate_array<_gradient_slot_t>(state->share->allocator, MAXIMUM_GRADIENTS);
                if (!state->share->gradients)
                {
                    set_error("%s: out of memory", where);
                    return false;
                }
            }
            // The names that are new, against the slots that are free: all of it is known before a
            // slot is touched, so a batch the pool cannot take is refused whole.
            uint32_t free_slots = 0;
            for (uint32_t slot = 0; slot < MAXIMUM_GRADIENTS; slot++)
            {
                free_slots += state->share->gradients[slot].name ? 0 : 1;
            }
            uint32_t fresh = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                fresh += !_gradient_slot(state, gradients[index].name) && !_earlier_in_batch(gradients, index) ? 1 : 0;
            }
            if (fresh > free_slots)
            {
                set_error("%s: the pool of %u named gradients is full - %u free, and %u new name%s asked for", where, MAXIMUM_GRADIENTS, free_slots, fresh, fresh == 1 ? "" : "s");
                return false;
            }
            // Every new name copied before any is placed, so running out of memory half way leaves
            // nothing behind either.
            char *copies[MAXIMUM_GRADIENTS] = {};
            uint32_t copied = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                if (_gradient_slot(state, gradients[index].name) || _earlier_in_batch(gradients, index))
                {
                    continue;
                }
                size_t length = strlen(gradients[index].name);
                copies[copied] = (char *)allocate(state->share->allocator, length + 1);
                if (!copies[copied])
                {
                    for (uint32_t undo = 0; undo < copied; undo++)
                    {
                        free(state->share->allocator, copies[undo], strlen(copies[undo]) + 1);
                    }
                    set_error("%s: out of memory", where);
                    return false;
                }
                memcpy(copies[copied], gradients[index].name, length + 1);
                copied++;
            }
            // Nothing below can fail: every name has a slot waiting and a copy made.
            uint32_t placed = 0;
            for (uint32_t index = 0; index < count; index++)
            {
                _gradient_slot_t *found = _gradient_slot(state, gradients[index].name);
                for (uint32_t slot = 0; !found && slot < MAXIMUM_GRADIENTS; slot++)
                {
                    if (!state->share->gradients[slot].name)
                    {
                        found = &state->share->gradients[slot];
                        found->name = copies[placed++];
                    }
                }
                // in place: every paint that points at this slot draws the new stops
                found->value = *gradients[index].value;
                found->value.stop_count = minimum(found->value.stop_count, GRADIENT_MAXIMUM_STOPS);
                found->origin = origin;
                if (registered)
                {
                    registered[index] = &found->value;
                }
            }
            return true;
        }

        gradient_geometry_t _gradient_laid(const gradient_geometry_t &geometry)
        {
            bool placed = geometry.start.x != 0.0f || geometry.start.y != 0.0f || geometry.end.x != 0.0f || geometry.end.y != 0.0f;
            return placed ? geometry : gradient_default_geometry(geometry.kind);
        }

        const gradient_t *_register_gradient(_context_t *state, const char *name, const gradient_t &gradient, _gradient_origin_t origin)
        {
            const char *where = string_format(allocator_temporary(), "ui: register_gradient(%s)", name ? name : ""); // at its length: a name of any length is in front of the words
            const _named_gradient_t one = {name, &gradient};
            const gradient_t *slot = nullptr;
            return _register_gradients(state, &one, 1, origin, where, &slot) ? slot : nullptr;
        }

        const char *_gradient_name(_context_t *state, const gradient_t *gradient)
        {
            if (!state->share->gradients || !gradient)
            {
                return nullptr;
            }
            for (uint32_t slot = 0; slot < MAXIMUM_GRADIENTS; slot++)
            {
                if (state->share->gradients[slot].name && &state->share->gradients[slot].value == gradient)
                {
                    return state->share->gradients[slot].name;
                }
            }
            return nullptr;
        }

        const gradient_t *register_gradient(context_t context, const char *name, const gradient_t &gradient)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: register_gradient: invalid context");
                return nullptr;
            }
            return _register_gradient(state, name, gradient, _gradient_origin_t::code);
        }

        const gradient_t *theme_gradient(context_t context, const char *name)
        {
            _context_t *state = _context(context);
            if (!state || !name || !state->share->gradients)
            {
                return nullptr;
            }
            for (uint32_t slot = 0; slot < MAXIMUM_GRADIENTS; slot++)
            {
                if (state->share->gradients[slot].name && strcmp(state->share->gradients[slot].name, name) == 0)
                {
                    return &state->share->gradients[slot].value;
                }
            }
            return nullptr;
        }

#if !defined(PYCO_NO_GRAPHICS)
        void register_image(context_t context, const char *name, graphics::texture_t texture)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: register_image: invalid context");
                return;
            }
            uint32_t width = 0;
            uint32_t height = 0;
            if (!graphics::is_valid(state->graphics) || !graphics::texture_size(state->graphics, texture, &width, &height))
            {
                set_error("ui: register_image(%s): the texture is not one of this context's graphics context", name ? name : "");
                return;
            }
            _image_entry_t *entry = _image_entry(state, name, "register_image");
            if (!entry)
            {
                return;
            }
            entry->image.texture = texture;
            entry->image.width = width;
            entry->image.height = height;
        }
#endif

        void register_image(context_t context, const char *name, const shapes::surface_t *surface)
        {
            _context_t *state = _context(context);
            if (!state)
            {
                set_error("ui: register_image: invalid context");
                return;
            }
            if (!surface || !surface->pixels)
            {
                set_error("ui: register_image(%s): an empty surface", name ? name : "");
                return;
            }
            _image_entry_t *entry = _image_entry(state, name, "register_image");
            if (!entry)
            {
                return;
            }
            entry->image.surface = surface;
            entry->image.width = surface->width;
            entry->image.height = surface->height;
        }

        bool _registered_image(context_t context, const char *name, paint_t *paint)
        {
            _context_t *state = _context(context);
            const uint32_t *index = state && name ? map_get(&state->share->image_names, hash_text(name)) : nullptr;
            if (!index)
            {
                return false;
            }
            const _image_slot_t *image = &state->share->images.data[*index].image;
            *paint = {};
            paint->kind = paint_kind_t::image;
            paint->color = {1.0f, 1.0f, 1.0f, 1.0f};
#if !defined(PYCO_NO_GRAPHICS)
            paint->texture = image->texture;
#endif
            paint->surface = image->surface;
            return true;
        }
    } // namespace ui
} // namespace pyco
