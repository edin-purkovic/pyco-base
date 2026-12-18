// waveform.cpp - the waveform. A sound drawn for the cost of its pixel columns and
// never of its samples, a ruler in seconds over it, a selection, a playhead the app moves, and the
// canvas's zoom and pan - built on the public core like every family here.
//
// The construction, and the reason for
// each part of it:
//  - **One virtual_item that is the item and a horizontal scroll container at once** - the canvas's
//    construction, for the canvas's reason. On a trackpad the sideways two-finger swipe *is* the
//    wheel, and the core has no way for an item to claim one axis of it: an item gated by
//    `wheel_modifiers` never sees a bare swipe, and one that takes the bare wheel starves the page it
//    sits in of the vertical scroll. A scroll container is what the core routes an axis to on its
//    own, so the sound at the current zoom is the container's content width and the core's own
//    wheel and bar scroll it - a sideways swipe pans, a vertical one walks on to the page, since the
//    content is never taller than the view. The zoom is the item's: Control or Command with the
//    wheel, and a pinch, about the pointer - and under WAVEFORM_WHEEL_ZOOM a mouse's notch, which
//    the core tells from a swipe (`item_options_t::wheel_notched`).
//  - **The window is the caller's, in seconds and in float64**, and only the scroll the core applied
//    since the frame was laid out is added to it - as the canvas keeps its origin - so a pan and a
//    zoom about a point are exact however long the sound is. The container's offset is derived from
//    the window every frame, never the other way round.
//  - **The drawing is per device column**, from a min/max pyramid with a sum of squares built once
//    per sound (charts/internal.h, the line mark's own): the extremes at WAVEFORM_PEAK_OPACITY and
//    the RMS body whole inside them, two rects a column - and once a column covers fewer than two
//    samples, where an envelope means nothing, the samples themselves as a line through them.
//  - **The pyramids are built where the app chooses.** The view builds its own on the main thread
//    on the first frame a sound is shown, which is right for a clip; a long sound's are a summary
//    the app builds on a worker (waveform_summarize, the same build function) and hands over, used
//    only while it was built from exactly the samples the options name.
//  - **Everything is declared inside the solve**, where the viewport is known - so `samples` is read
//    there, after waveform_view has returned, and must outlive the frame.

#include "internal.h"
#include "../charts/internal.h"
#include <math.h>
#include <stdio.h>

namespace pyco
{
    namespace ui
    {
        // ---- the colors ---------------------------------------------------------------------------

        // **A waveform is a plot of a signal**, so it is drawn in the chart's tokens and not in a
        // control's: the plot's ground, the palette's first series for the envelope - measured per
        // preset to read on that ground, where `accent` is a button's fill and on Tiniri Dark sits
        // within a few values of the input surface the first cut drew it on, so the extremes all but
        // vanished there - the chart's brush for a selected span,
        // with its two edges in the envelope's color, and the axis for a lane's zero. The ruler is
        // the canvas's, token for token: one ruler.
        _waveform_tokens_t _waveform_theme(const theme_t &tokens, color_t color)
        {
            _waveform_tokens_t out = {};
            color_t envelope = color.a > 0.0f ? color : tokens.chart.series[0];
            out.ground = tokens.chart.plot_background.a > 0.0f ? tokens.chart.plot_background : tokens.background;
            out.peak = _fade(envelope, WAVEFORM_PEAK_OPACITY);
            out.body = envelope;
            out.selection = tokens.chart.brush.a > 0.0f ? tokens.chart.brush : _fade(tokens.selection, WAVEFORM_SELECTION_OPACITY);
            out.selection_edge = envelope;
            out.baseline = tokens.chart.axis.a > 0.0f ? tokens.chart.axis : tokens.border;
            out.playhead = tokens.text;
            out.ruler = tokens.background;
            out.ruler_edge = tokens.border;
            out.ruler_mark = tokens.text_muted;
            out.ruler_pointer = tokens.text;
            return out;
        }

        static _waveform_tokens_t _waveform_dimmed(_waveform_tokens_t tokens)
        {
            float32_t alpha = _disabled_alpha();
            tokens.peak = _fade(tokens.peak, alpha);
            tokens.body = _fade(tokens.body, alpha);
            tokens.selection = _fade(tokens.selection, alpha);
            tokens.selection_edge = _fade(tokens.selection_edge, alpha);
            tokens.playhead = _fade(tokens.playhead, alpha);
            tokens.ruler_mark = _fade(tokens.ruler_mark, alpha);
            return tokens;
        }

        // ---- the ruler's words ----------------------------------------------------------------------
        // A duration is neither a number nor a date, which is why the ruler writes its own labels
        // rather than tick_options_t::format: `m:ss` from a second up - `h:mm:ss` on a strip that
        // reaches an hour, so one strip never mixes the two - and below a second the same with
        // `.mmm`, more digits once the rung is under a millisecond: never fewer than the rung needs,
        // or two ticks read the same. Integers alone go through snprintf, so no locale reaches a label.
        uint32_t _waveform_time_label(float64_t seconds, float64_t step, bool hours, char *out, uint32_t capacity)
        {
            if (!out || !capacity)
            {
                return 0;
            }
            seconds = seconds > 0.0 ? seconds : 0.0;
            uint32_t decimals = 0;
            if (step < 1.0 - 1.0e-9)
            {
                decimals = 3;
                while (decimals < 9 && step > 0.0 && step < pow(10.0, -(float64_t)decimals) * (1.0 - 1.0e-9))
                {
                    decimals++;
                }
            }
            uint64_t unit = 1;
            for (uint32_t digit = 0; digit < decimals; digit++)
            {
                unit *= 10;
            }
            // through the pixel boundary: a label's ticks held to what a double counts whole, 2^53 - past
            // some 285 million years at a second's rung - and a NaN is 0
            int64_t held = 0;
            float_to_integer(floor(seconds * (float64_t)unit + 0.5), 0, (int64_t)1 << 53, &held);
            uint64_t ticks = (uint64_t)held;
            uint64_t whole = ticks / unit;
            int written = hours ? snprintf(out, capacity, "%llu:%02llu:%02llu", (unsigned long long)(whole / 3600), (unsigned long long)((whole / 60) % 60), (unsigned long long)(whole % 60))
                                : snprintf(out, capacity, "%llu:%02llu", (unsigned long long)(whole / 60), (unsigned long long)(whole % 60));
            if (written > 0 && decimals && (uint32_t)written < capacity)
            {
                int fraction = snprintf(out + written, capacity - (uint32_t)written, ".%0*llu", (int)decimals, (unsigned long long)(ticks % unit));
                written = fraction > 0 ? written + fraction : written;
            }
            return written > 0 ? minimum((uint32_t)written, capacity - 1) : 0;
        }

        constexpr uint32_t WAVEFORM_LABEL_BYTES = 32;      // "1193046:28:15.123456789" and its terminator: the longest a frame count of 32 bits can say
        constexpr float32_t WAVEFORM_MINOR_SPACING = 6.0f; // points between two minor marks at the least: closer, a strip of them is a grey band

        // The device column an x in the element's points is drawn at: the nearest boundary, as a
        // boundary is snapped everywhere in this family.
        static float64_t _waveform_column(float64_t x, float32_t scale) { return floor(x * (float64_t)scale + 0.5) / (float64_t)scale; }

        // ---- the ruler's ladder ---------------------------------------------------------------------
        // **A ruler in seconds steps the way a clock does**, not the way a number axis does. The value
        // ladder's 1 / 2 / 2.5 / 5 rungs are right for a quantity and wrong for a duration: its 2.5 s
        // labels its ticks 0:03 and 0:08, and its 100 s puts the marks at 1:40, 3:20 and 5:00 - real
        // places, between every mark a person counts in. So past a second the rungs are every audio
        // editor's - 1, 2, 5, 10, 15 and 30 seconds, the same in minutes, then 1, 2, 3, 6 and 12 hours
        // and 1, 2 and 5 days on up - and below a second they are 1, 2 and 5 in tenths, hundredths and
        // on down, which is what a count of milliseconds is. A rung carries the minors it is divided by.
        struct _waveform_rung_t
        {
            float64_t step;  // seconds between two majors
            uint32_t minors; // the parts a major is divided into by the minor marks
        };
        static const _waveform_rung_t _WAVEFORM_CLOCK_RUNGS[] = {
            {1.0, 5},
            {2.0, 4},
            {5.0, 5},
            {10.0, 5},
            {15.0, 3},
            {30.0, 3},
            {60.0, 4},
            {120.0, 4},
            {300.0, 5},
            {600.0, 5},
            {900.0, 3},
            {1800.0, 3},
            {3600.0, 4},
            {7200.0, 4},
            {10800.0, 3},
            {21600.0, 6},
            {43200.0, 4},
            {86400.0, 4},
        };

        // The smallest rung at least `least` seconds long.
        static _waveform_rung_t _waveform_rung(float64_t least)
        {
            if (!(least > 0.0) || !isfinite(least))
            {
                return {1.0, 5};
            }
            const uint32_t mantissas[3] = {1, 2, 5};
            const uint32_t mantissa_minors[3] = {5, 4, 5};
            if (least <= 1.0)
            {
                // a decade at or below a second: 1, 2 and 5 of a power of ten
                float64_t decade = pow(10.0, floor(log10(least)));
                for (uint32_t pass = 0; pass < 2; pass++, decade *= 10.0)
                {
                    for (uint32_t index = 0; index < 3; index++)
                    {
                        float64_t step = (float64_t)mantissas[index] * decade;
                        if (step >= least * (1.0 - 1.0e-9))
                        {
                            return {step, mantissa_minors[index]};
                        }
                    }
                }
                return {1.0, 5};
            }
            for (uint32_t index = 0; index < PYCO_COUNT_OF(_WAVEFORM_CLOCK_RUNGS); index++)
            {
                if (_WAVEFORM_CLOCK_RUNGS[index].step >= least * (1.0 - 1.0e-9))
                {
                    return _WAVEFORM_CLOCK_RUNGS[index];
                }
            }
            // longer than a day: 1, 2 and 5 of a power of ten in days
            float64_t days = least / 86400.0;
            float64_t decade = pow(10.0, floor(log10(days)));
            for (uint32_t pass = 0; pass < 2; pass++, decade *= 10.0)
            {
                for (uint32_t index = 0; index < 3; index++)
                {
                    float64_t step = (float64_t)mantissas[index] * decade;
                    if (step >= days * (1.0 - 1.0e-9))
                    {
                        return {step * 86400.0, mantissa_minors[index]};
                    }
                }
            }
            return {least, 1};
        }

        uint32_t _waveform_ruler_marks(float64_t start, float64_t seconds, float32_t width, float32_t scale, _ruler_mark_t **out, allocator_t *scratch)
        {
            *out = nullptr;
            if (!(seconds > 0.0) || !(width > 0.0f) || !isfinite(start) || !isfinite(seconds))
            {
                return 0;
            }
            float64_t per_point = seconds / (float64_t)width;
            _waveform_rung_t rung = _waveform_rung(per_point * (float64_t)WAVEFORM_RULER_SPACING);
            // minors only while they are far enough apart to read as marks
            uint32_t minors = rung.minors;
            if (minors > 1 && rung.step / (float64_t)minors / per_point < (float64_t)WAVEFORM_MINOR_SPACING)
            {
                minors = 1;
            }
            float64_t minor = rung.step / (float64_t)minors;
            float64_t end = start + seconds;
            float64_t first_index = ceil(start / minor - 1.0e-9);
            float64_t last_index = floor(end / minor + 1.0e-9);
            // written so a NaN refuses: a start near 1e308 over a minor under a second makes both indices
            // infinite, which pass `>=`, and their difference no number, which passed `> 1e7`
            if (!(last_index >= first_index) || !(last_index - first_index <= 1.0e7))
            {
                return 0;
            }
            // sized by the count the window holds, never a fixed table a wide strip could run off - a whole number in
            // [0, 1e7] by the test just above, so the cast is exact
            uint32_t capacity = (uint32_t)(last_index - first_index) + 1;
            _ruler_mark_t *marks = allocate_array<_ruler_mark_t>(scratch, capacity);
            if (!marks)
            {
                return 0;
            }
            bool hours = end >= 3600.0;
            uint32_t written = 0;
            // the indices through the pixel boundary: held to what a double counts whole, so a start of 1e300
            // is one held mark, never `(int64_t)1e300`; the two only come closer, so never more than the capacity
            int64_t index_first = 0;
            int64_t index_last = 0;
            float_to_integer(first_index, -((int64_t)1 << 53), (int64_t)1 << 53, &index_first);
            float_to_integer(last_index, -((int64_t)1 << 53), (int64_t)1 << 53, &index_last);
            for (int64_t index = index_first; index <= index_last; index++)
            {
                // a major is a whole number of rungs, computed as one so its label rounds from the
                // exact multiple rather than from a sum of minors
                bool major = index % (int64_t)minors == 0;
                int64_t rungs = index / (int64_t)minors; // whole: the remainder is the minor's place, and a major has none
                float64_t value = major ? (float64_t)rungs * rung.step : (float64_t)index * minor;
                if (value < 0.0)
                {
                    continue; // before the sound
                }
                float64_t along = _waveform_column((value - start) / seconds * (float64_t)width, scale);
                if (along < 0.0 || along >= (float64_t)width)
                {
                    continue;
                }
                const char *label = nullptr;
                if (major)
                {
                    char *text = allocate_array<char>(scratch, WAVEFORM_LABEL_BYTES);
                    if (text && _waveform_time_label(value, rung.step, hours, text, WAVEFORM_LABEL_BYTES))
                    {
                        label = text;
                    }
                }
                marks[written++] = {(float32_t)along, major, label};
            }
            *out = marks;
            return written;
        }

        // ---- the gesture ---------------------------------------------------------------------------
        enum class _waveform_gesture_t : uint32_t
        {
            none = 0,
            press,  // a plain left press the drag threshold has not decided yet: a click, or a selection
            select, // the selection, from the threshold on - or from a Shift press, which extends one at once
            pan,    // Space with the left button, or the middle one
        };

        struct _waveform_selection_t // what Escape puts back of a selection: whether there was one, too
        {
            bool has;
            float64_t start, end;
        };

        struct _waveform_state_t
        {
            _waveform_gesture_t gesture;
            float64_t press_time;           // the second under the press: a click's `time`
            float64_t anchor;               // the selection's fixed end, on a frame boundary
            float64_t grab;                 // the pan: the second under the press, kept under the pointer
            float32_t press_x;              // ... and where the press was, the element's points
            _authoring_snapshot_t snapshot; // the selection as the gesture found it
        };

        static void _waveform_state_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _waveform_state_t *state = (_waveform_state_t *)value;
            if (state)
            {
                _authoring_snapshot_free(&state->snapshot);
            }
        }

        static state_kind_t _waveform_state_kind(context_t owner)
        {
            return register_state(owner, "ui.waveform", sizeof(_waveform_state_t), alignof(_waveform_state_t), state_lifetime_t::while_declared, _waveform_state_release, nullptr);
        }

        static void _waveform_end(_waveform_state_t *state)
        {
            _authoring_snapshot_free(&state->snapshot);
            state->gesture = _waveform_gesture_t::none;
        }

        // ---- the pyramids --------------------------------------------------------------------------
        // A lane as a pyramid's source: one channel of the frames read in place, or all of them
        // averaged - the mixed lane, with no copy of the mix anywhere.
        static _minmax_source_t _waveform_source(const float32_t *samples, uint32_t frame_count, uint32_t channels, uint32_t lane, bool mixed)
        {
            _minmax_source_t source = {};
            source.channel = channel(samples + (mixed ? 0 : lane), channels * (uint32_t)sizeof(float32_t));
            source.count = frame_count;
            source.average = mixed ? channels : 1;
            return source;
        }

        // A lane's pyramid, **one function** for the view's own and for a summary's, so the two
        // cannot differ in what a column draws: 64 frames a block at the bottom, with the sums of
        // squares the RMS is read from.
        static bool _waveform_build(_minmax_pyramid_t *pyramid, const float32_t *samples, uint32_t frame_count, uint32_t channels, uint32_t lane, bool mixed, uint64_t version,
                                    allocator_t *allocator)
        {
            return _minmax_pyramid_build(pyramid, _waveform_source(samples, frame_count, channels, lane, mixed), version, WAVEFORM_PYRAMID_BASE, true, allocator);
        }

        // ---- the summary: the same pyramids, built where the app chooses ----------------------------
        // Every one the view can ask of a sound - each channel's, then the mix's when there is more
        // than one channel (a mono sound's mix is its channel) - so a summary is two contiguous runs
        // the view reads a lane's pyramid from by index, whichever way the lanes are drawn.
        bool waveform_summarize(const float32_t *samples, uint32_t frame_count, uint32_t channels, uint64_t version, allocator_t *allocator, waveform_summary_t *out)
        {
            if (!out)
            {
                set_error("ui::waveform_summarize: nowhere to put the summary");
                return false;
            }
            if (!samples || !frame_count || !channels)
            {
                set_error("ui::waveform_summarize: nothing to summarise - %s", !samples ? "no samples" : (!frame_count ? "no frames" : "no channels"));
                return false;
            }
            allocator_t *owner = allocator ? allocator : allocator_default();
            uint32_t count = channels > 1 ? channels + 1 : 1;
            _minmax_pyramid_t *pyramids = allocate_array<_minmax_pyramid_t>(owner, count);
            bool built = pyramids != nullptr;
            for (uint32_t index = 0; built && index < count; index++)
            {
                bool mix = index == channels; // the one after the channels
                built = _waveform_build(&pyramids[index], samples, frame_count, channels, mix ? 0 : index, mix, version, owner);
            }
            if (!built)
            {
                // a summary promises the whole pyramid, so a part of one is not handed over: a view
                // whose lane had no level would draw every sample under the window
                for (uint32_t index = 0; pyramids && index < count; index++)
                {
                    _minmax_pyramid_free(&pyramids[index]);
                }
                pyco::free(owner, pyramids, sizeof(_minmax_pyramid_t) * count);
                set_error("ui::waveform_summarize: out of memory for %u frame(s) of %u channel(s)", frame_count, channels);
                return false;
            }
            waveform_summary_free(out);
            out->allocator = owner;
            out->samples = samples;
            out->frame_count = frame_count;
            out->channels = channels;
            out->version = version;
            out->_pyramids = pyramids;
            out->_pyramid_count = count;
            return true;
        }

        void waveform_summary_free(waveform_summary_t *summary)
        {
            if (!summary)
            {
                return;
            }
            for (uint32_t index = 0; summary->_pyramids && index < summary->_pyramid_count; index++)
            {
                _minmax_pyramid_free(&summary->_pyramids[index]);
            }
            if (summary->_pyramids)
            {
                pyco::free(summary->allocator, summary->_pyramids, sizeof(_minmax_pyramid_t) * summary->_pyramid_count);
            }
            *summary = {};
        }

        // Why a summary is not the one for these options, or null when it is. **The view's own key,
        // part for part**: a summary is used only while it was built from exactly these samples.
        static const char *_waveform_summary_differs(const waveform_summary_t &summary, const waveform_options_t &options)
        {
            if (!summary._pyramids || summary._pyramid_count != (summary.channels > 1 ? summary.channels + 1 : 1))
            {
                return "it holds nothing (never summarised, or freed)";
            }
            if (summary.samples != options.samples)
            {
                return "it was built from another buffer";
            }
            if (summary.frame_count != options.frame_count)
            {
                return "it was built from another frame count";
            }
            if (summary.channels != options.channels)
            {
                return "it was built from another channel count";
            }
            if (summary.version != options.version)
            {
                return "it was built at another version";
            }
            return nullptr;
        }

        // The lanes' pyramids in a summary that matches: the channels', or the mix's alone.
        static const _minmax_pyramid_t *_waveform_summary_lanes(const waveform_summary_t &summary, bool mixed_lane)
        {
            return summary.channels > 1 && mixed_lane ? &summary._pyramids[summary.channels] : summary._pyramids;
        }

        // ---- the view's own ---------------------------------------------------------------------------
        // One per lane, in the store under the view's id with a release hook - the rule every owned
        // allocation in the store follows - and **keyed on everything they are derived from**: the
        // samples' pointer, the frame count, the channel count, `version` and whether the lanes are
        // mixed. A buffer swapped at the same version is a different sound, and a key that named the
        // version alone would draw the old one for it. Written by waveform_view and by nothing else:
        // a reader that created the entry would be a second writer, and one of two copies is lost.
        //
        // **The key and the pyramids are a cache, so the entry holds a pointer to them and nothing
        // else**: the store compares an entry's bytes and a change asks for the
        // next frame, and what the next frame reads of a pyramid is the envelope, which is paint. Kept
        // in the entry, a sound rewritten in place - `version` moved, nothing else - asked for a frame
        // the solved tree did not.
        struct _waveform_pyramids_t
        {
            allocator_t *allocator;
            const float32_t *samples;
            uint32_t frame_count, channels;
            uint64_t version;
            bool mixed;
            uint32_t lanes;
            _minmax_pyramid_t *pyramids; // `lanes`
        };
        struct _waveform_pyramids_entry_t
        {
            _waveform_pyramids_t *set; // made with the entry, freed by its release hook
        };

        static void _waveform_pyramids_free(_waveform_pyramids_t *set)
        {
            if (!set->pyramids)
            {
                return;
            }
            for (uint32_t lane = 0; lane < set->lanes; lane++)
            {
                _minmax_pyramid_free(&set->pyramids[lane]);
            }
            pyco::free(set->allocator, set->pyramids, sizeof(_minmax_pyramid_t) * set->lanes);
            set->pyramids = nullptr;
            set->lanes = 0;
        }

        static void _waveform_pyramids_release(void *value, void *user_data)
        {
            PYCO_UNUSED(user_data);
            _waveform_pyramids_entry_t *entry = (_waveform_pyramids_entry_t *)value;
            if (entry && entry->set)
            {
                allocator_t *set_allocator = entry->set->allocator; // the one it was made with, which it keeps
                _waveform_pyramids_free(entry->set);
                pyco::free(set_allocator, entry->set, sizeof(*entry->set));
                entry->set = nullptr;
            }
        }

        static state_kind_t _waveform_pyramids_kind(context_t owner)
        {
            return register_state(owner, "ui.waveform.pyramids", sizeof(_waveform_pyramids_entry_t), alignof(_waveform_pyramids_entry_t), state_lifetime_t::while_declared,
                                  _waveform_pyramids_release, nullptr);
        }

        static const _waveform_pyramids_t *_waveform_pyramids(builder_t builder, uint64_t id, const waveform_options_t &options, uint32_t lanes, bool mixed)
        {
            context_t owner = context(builder);
            _waveform_pyramids_entry_t *entry = (_waveform_pyramids_entry_t *)write_state(builder, id, _waveform_pyramids_kind(owner));
            if (!entry)
            {
                return nullptr;
            }
            if (!entry->set)
            {
                entry->set = allocate_struct<_waveform_pyramids_t>(allocator(owner));
                if (!entry->set)
                {
                    return nullptr;
                }
                entry->set->allocator = allocator(owner);
            }
            _waveform_pyramids_t *set = entry->set;
            bool fresh = set->pyramids && set->samples == options.samples && set->frame_count == options.frame_count && set->channels == options.channels &&
                         set->version == options.version && set->mixed == mixed && set->lanes == lanes;
            if (fresh)
            {
                return set;
            }
            _waveform_pyramids_free(set);
            set->allocator = allocator(owner);
            set->samples = options.samples;
            set->frame_count = options.frame_count;
            set->channels = options.channels;
            set->version = options.version;
            set->mixed = mixed;
            if (!options.samples || options.frame_count < 2 || !lanes)
            {
                return set; // nothing to summarise: a sound this short is drawn from its samples
            }
            set->pyramids = allocate_array<_minmax_pyramid_t>(set->allocator, lanes);
            if (!set->pyramids)
            {
                return set;
            }
            set->lanes = lanes;
            for (uint32_t lane = 0; lane < lanes; lane++)
            {
                _waveform_build(&set->pyramids[lane], options.samples, options.frame_count, options.channels, lane, mixed, options.version, set->allocator);
            }
            return set;
        }

        // What the lanes are drawn from this frame: a summary of these very samples when the app
        // handed one, else the view's own. **A view drawing from a summary holds no pyramid of its
        // own** - one it built before the summary arrived is given back on the first frame the
        // summary is used, or a long sound is held twice - and it asks the store whether there is
        // one before releasing it, so the frames after that touch no entry at all. A summary that is
        // not these samples' is not drawn from, and the view says so.
        static const _minmax_pyramid_t *_waveform_lane_pyramids(builder_t builder, uint64_t id, const waveform_options_t &options, uint32_t lanes, bool mixed)
        {
            bool summarised = options.samples && options.frame_count >= 2; // shorter, nothing is asked of a pyramid
            if (summarised && options.summary)
            {
                const char *differs = _waveform_summary_differs(*options.summary, options);
                if (!differs)
                {
                    state_kind_t kind = _waveform_pyramids_kind(context(builder));
                    const _waveform_pyramids_entry_t *held = (const _waveform_pyramids_entry_t *)state(builder, id, kind);
                    if (held && held->set && held->set->pyramids)
                    {
                        release_state(builder, id, kind); // the hook gives them back at end; nothing this frame reads them
                    }
                    return _waveform_summary_lanes(*options.summary, options.mixed);
                }
                diagnose(builder, diagnostic_kind_t::waveform_summary_mismatch,
                         format(builder, "waveform \"%s\": its summary is not drawn from - %s - so the view built its own, on the main thread", options.box.id, differs));
            }
            const _waveform_pyramids_t *pyramids = _waveform_pyramids(builder, id, options, lanes, mixed);
            return pyramids && pyramids->lanes == lanes ? pyramids->pyramids : nullptr;
        }

        // ---- what the solve is handed ---------------------------------------------------------------
        // In the frame's arena and not on waveform_view's stack: the callback runs inside `end`, long
        // after waveform_view has returned.
        struct _waveform_record_t
        {
            waveform_t *waveform;
            waveform_options_t options; // copied: the caller's may be on its stack. What it points at is the caller's to keep
            _waveform_tokens_t tokens;
            pyco::text::context_t text; // the ruler's labels
            pyco::text::text_style_t label_style;
            const _minmax_pyramid_t *pyramids; // the lanes', or null to be drawn from the samples
            uint32_t lanes;
            bool mixed;
            float64_t start, seconds, duration; // the window waveform_view settled on
            float32_t ruler;                    // points the ruler takes along the top; 0 without
            float32_t scrollbar;                // points a horizontal bar takes along the bottom, when there is one
            bool pointer_valid;
            float32_t pointer_x; // points
        };

        // A lane's amplitude, -1 .. 1 with 0 on the baseline: linear, or in decibels below full scale
        // with the sign kept, so silence is the baseline and a full-scale sample the lane's edge.
        static float64_t _waveform_amplitude(float64_t value, bool decibels)
        {
            if (!isfinite(value))
            {
                return 0.0;
            }
            float64_t magnitude = fabs(value) > 1.0 ? 1.0 : fabs(value);
            if (decibels)
            {
                float64_t floor_db = (float64_t)WAVEFORM_DECIBEL_FLOOR;
                float64_t db = magnitude > 0.0 ? 20.0 * log10(magnitude) : floor_db;
                magnitude = db <= floor_db ? 0.0 : (db - floor_db) / -floor_db;
            }
            return value < 0.0 ? -magnitude : magnitude;
        }

        // Where a second is drawn, in the element's points, and the second under a point.
        static float64_t _waveform_x(float64_t seconds, float64_t start, float64_t window, float32_t width) { return (seconds - start) / window * (float64_t)width; }

        // The samples themselves, once a column covers fewer than two of them: a line through them,
        // and a dot at each once they are far enough apart to read as dots - half a device pixel
        // apart, where the switch happens, a dot a sample would be a thicker line.
        static void _waveform_draw_samples(const _waveform_record_t &record, render_buffer_t buffer, const _minmax_source_t &source, float32_t width, float32_t centre,
                                           float32_t half, allocator_t *scratch)
        {
            const waveform_options_t &options = record.options;
            float64_t rate = (float64_t)options.sample_rate;
            float64_t first_time = record.start * rate;
            float64_t last_time = (record.start + record.seconds) * rate;
            // in range by the declaration's rule: `waveform_view` clamps the window into the sound - start in
            // [0, duration - seconds], a NaN to 0 - and refuses a rate of 0, so both times lie in [0, frame_count]
            int64_t first = (int64_t)floor(first_time) - 1;
            int64_t last = (int64_t)ceil(last_time) + 1;
            first = first < 0 ? 0 : first;
            last = last > (int64_t)options.frame_count - 1 ? (int64_t)options.frame_count - 1 : last;
            if (last < first)
            {
                return;
            }
            uint32_t count = (uint32_t)(last - first + 1);
            vector2_t *points = allocate_array<vector2_t>(scratch, count);
            if (!points)
            {
                return;
            }
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t frame = (uint32_t)first + index;
                float64_t x = _waveform_x((float64_t)frame / rate, record.start, record.seconds, width);
                float64_t y = (float64_t)centre - _waveform_amplitude(_minmax_value(source, frame), options.decibels) * (float64_t)half;
                points[index] = {(float32_t)x, (float32_t)y};
            }
            if (count >= 2)
            {
                add_stroke(buffer, points, count, {.width = ui::points(1.0f), .paint = solid(record.tokens.body)});
            }
            float32_t spacing = (float32_t)((float64_t)width / (record.seconds * rate));
            if (spacing < 2.0f * WAVEFORM_DOT_SIZE)
            {
                return;
            }
            float32_t dot = WAVEFORM_DOT_SIZE;
            for (uint32_t index = 0; index < count; index++)
            {
                add_rect(buffer, {points[index].x - dot * 0.5f, points[index].y - dot * 0.5f, dot, dot}, {.fill = solid(record.tokens.body), .corner_radius = corners(dot * 0.5f)});
            }
        }

        // The envelope: for each device column the extremes of the samples under it at
        // WAVEFORM_PEAK_OPACITY and their RMS whole inside them - two rects a column, whatever the
        // sound's length, since each column is a descent through the pyramid and never a walk.
        uint32_t _waveform_columns(float32_t width, float32_t scale, float64_t seconds, float64_t *per_column, float32_t *column_width)
        {
            float32_t device_columns = floorf(width * scale);
            int64_t columns = 0;
            float_to_integer((float64_t)device_columns, 0, WAVEFORM_COLUMNS_MAXIMUM, &columns); // a NaN: none
            *per_column = seconds / ((float64_t)width * (float64_t)scale);
            *column_width = 1.0f / scale;
            if ((float64_t)columns < (float64_t)device_columns)
            {
                *per_column = seconds / (float64_t)columns;
                *column_width = width / (float32_t)columns;
            }
            return (uint32_t)columns;
        }

        static void _waveform_draw_envelope(const _waveform_record_t &record, render_buffer_t buffer, const _minmax_pyramid_t *pyramid, const _minmax_source_t &source, float32_t width,
                                            float32_t centre, float32_t half, float32_t scale)
        {
            const waveform_options_t &options = record.options;
            float64_t rate = (float64_t)options.sample_rate;
            float64_t per_column = 0.0;
            float32_t column_width = 0.0f;
            uint32_t columns = _waveform_columns(width, scale, record.seconds, &per_column, &column_width);
            float32_t pixel = 1.0f / scale;
            paint_t peak = solid(record.tokens.peak);
            paint_t body = solid(record.tokens.body);
            float64_t frame_count = (float64_t)options.frame_count;
            float64_t next = floor(record.start * rate);
            for (uint32_t column = 0; column < columns; column++)
            {
                float64_t first = next;
                next = floor((record.start + (float64_t)(column + 1) * per_column) * rate);
                float64_t low = first < 0.0 ? 0.0 : first;
                float64_t high = next > frame_count ? frame_count : next;
                if (high <= low)
                {
                    continue;
                }
                uint32_t minimum_index = 0;
                uint32_t maximum_index = 0;
                float64_t squares = 0.0;
                // in range by the declaration's rule: the window clamped into the sound, a rate of 0 refused,
                // and `per_column` finite over at least one column - so `low` < `high` lie in [0, frame_count]
                if (!_minmax_pyramid_query(pyramid, source, (uint32_t)low, (uint32_t)high, &minimum_index, &maximum_index, options.no_rms ? nullptr : &squares))
                {
                    continue;
                }
                float64_t lowest = _minmax_value(source, minimum_index);
                float64_t highest = _minmax_value(source, maximum_index);
                float32_t x = (float32_t)column * column_width;
                float32_t top = (float32_t)((float64_t)centre - _waveform_amplitude(highest, options.decibels) * (float64_t)half);
                float32_t bottom = (float32_t)((float64_t)centre - _waveform_amplitude(lowest, options.decibels) * (float64_t)half);
                if (bottom - top < pixel)
                {
                    float32_t middle = (top + bottom) * 0.5f; // a flat stretch is still a line one device pixel tall
                    top = middle - pixel * 0.5f;
                    bottom = middle + pixel * 0.5f;
                }
                add_rect(buffer, {x, top, column_width, bottom - top}, {.fill = peak});
                if (options.no_rms)
                {
                    continue;
                }
                // the RMS, held inside the extremes: a signal off its baseline has a body on one side
                float64_t rms = sqrt(squares / (high - low));
                float64_t upper = rms < highest ? rms : highest;
                float64_t lower = -rms > lowest ? -rms : lowest;
                if (upper <= lower)
                {
                    continue;
                }
                float32_t body_top = (float32_t)((float64_t)centre - _waveform_amplitude(upper, options.decibels) * (float64_t)half);
                float32_t body_bottom = (float32_t)((float64_t)centre - _waveform_amplitude(lower, options.decibels) * (float64_t)half);
                if (body_bottom - body_top > 0.0f)
                {
                    add_rect(buffer, {x, body_top, column_width, body_bottom - body_top}, {.fill = body});
                }
            }
        }

        static void _waveform_declare(void *user_data, builder_t builder, const viewport_t &viewport)
        {
            _waveform_record_t *record = (_waveform_record_t *)user_data;
            waveform_t *waveform = record->waveform;
            const waveform_options_t &options = record->options;
            float32_t scale = viewport.scale > 0.0f ? viewport.scale : 1.0f;
            float32_t pixel = 1.0f / scale;
            vector2_t size = viewport.size;
            float32_t width = size.x;
            // A bar is drawn **over** the container's bottom whenever the window is narrower than the
            // sound, and the lanes stop above it - or the lowest one is drawn under the thumb.
            bool bar = record->seconds < record->duration * (1.0 - 1.0e-12);
            float32_t lanes_top = record->ruler;
            float32_t lanes_bottom = maximum(lanes_top, size.y - (bar ? record->scrollbar : 0.0f));

            // the layout every later call reads its gestures through
            _waveform_frame_t &frame = waveform->_frame;
            frame.start = record->start;
            frame.seconds = record->seconds;
            frame.offset = viewport.offset_x;
            frame.duration = record->duration;
            frame.viewport = size;
            frame.lanes_top = lanes_top;
            frame.lanes_bottom = lanes_bottom;
            frame.scale = scale;
            frame.valid = true;
            if (!(width > 0.0f) || !(record->seconds > 0.0))
            {
                return;
            }

            // 1. the lanes, under the ruler: the selection's wash, each lane's baseline and its sound,
            //    and the playhead over them
            box_t cover = {};
            cover.id = "lanes";
            cover.position = position_t::absolute;
            cover.width = fixed(width);
            cover.height = fixed(size.y);
            cover.overflow = overflow_t::clip;
            render_buffer_t buffer = element_render(builder, ui::box(builder, cover));
            float32_t lanes_height = lanes_bottom - lanes_top;
            if (waveform->has_selection && waveform->selection_end >= waveform->selection_start && lanes_height > 0.0f)
            {
                float64_t left = _waveform_column(_waveform_x(waveform->selection_start, record->start, record->seconds, width), scale);
                float64_t right = _waveform_column(_waveform_x(waveform->selection_end, record->start, record->seconds, width), scale);
                float64_t shown_left = left < 0.0 ? 0.0 : left;
                float64_t shown_right = right > (float64_t)width ? (float64_t)width : right;
                if (shown_right > shown_left)
                {
                    add_rect(buffer, {(float32_t)shown_left, lanes_top, (float32_t)(shown_right - shown_left), lanes_height}, {.fill = solid(record->tokens.selection)});
                }
                paint_t edge = solid(record->tokens.selection_edge);
                if (left >= 0.0 && left < (float64_t)width)
                {
                    add_rect(buffer, {(float32_t)left, lanes_top, pixel, lanes_height}, {.fill = edge});
                }
                if (right >= 0.0 && right < (float64_t)width && right != left)
                {
                    add_rect(buffer, {(float32_t)right - pixel, lanes_top, pixel, lanes_height}, {.fill = edge});
                }
            }
            allocator_t *scratch = allocator_temporary();
            float64_t samples_per_column = record->seconds * (float64_t)options.sample_rate / ((float64_t)width * (float64_t)scale);
            float32_t lane_height = record->lanes ? lanes_height / (float32_t)record->lanes : lanes_height;
            for (uint32_t lane = 0; lane < record->lanes && lane_height > 0.0f; lane++)
            {
                float32_t top = lanes_top + lane_height * (float32_t)lane;
                float32_t centre = (float32_t)_waveform_column((float64_t)(top + lane_height * 0.5f), scale);
                float32_t half = maximum(lane_height * 0.5f - 2.0f, 1.0f);
                add_rect(buffer, {0.0f, centre, width, pixel}, {.fill = solid(record->tokens.baseline)});
                if (!options.samples || !options.frame_count)
                {
                    continue;
                }
                _minmax_source_t source = _waveform_source(options.samples, options.frame_count, options.channels, lane, record->mixed);
                const _minmax_pyramid_t *pyramid = record->pyramids ? &record->pyramids[lane] : nullptr;
                if (samples_per_column < 2.0 || !pyramid || pyramid->level_count == 0)
                {
                    _waveform_draw_samples(*record, buffer, source, width, centre, half, scratch);
                }
                else
                {
                    _waveform_draw_envelope(*record, buffer, pyramid, source, width, centre, half, scale);
                }
            }
            float64_t playhead = _waveform_column(_waveform_x(waveform->playhead, record->start, record->seconds, width), scale);
            bool playhead_shown = options.show_playhead && playhead >= 0.0 && playhead <= (float64_t)width;
            playhead = playhead >= (float64_t)width ? (float64_t)width - (float64_t)pixel : playhead; // the window's closed end: its last device column
            if (playhead_shown && lanes_height > 0.0f)
            {
                add_rect(buffer, {(float32_t)playhead, lanes_top, pixel, lanes_height}, {.fill = solid(record->tokens.playhead)});
            }

            // 2. the ruler, over the lanes' top, and the playhead's mark in it
            if (record->ruler <= 0.0f)
            {
                return;
            }
            box_t strip = {};
            strip.id = "ruler";
            strip.position = position_t::absolute;
            strip.width = fixed(width);
            strip.height = fixed(record->ruler);
            strip.overflow = overflow_t::clip;
            render_buffer_t ruler_buffer = element_render(builder, ui::box(builder, strip));
            _ruler_mark_t *marks = nullptr;
            _ruler_t ruler = {};
            ruler.length = width;
            ruler.thickness = record->ruler;
            ruler.scale = scale;
            ruler.ground = record->tokens.ruler;
            ruler.edge = record->tokens.ruler_edge;
            ruler.mark = record->tokens.ruler_mark;
            ruler.pointer_color = record->tokens.ruler_pointer;
            ruler.mark_count = _waveform_ruler_marks(record->start, record->seconds, width, scale, &marks, scratch);
            ruler.marks = marks;
            ruler.pointer_valid = record->pointer_valid;
            ruler.pointer = (float32_t)_waveform_column(record->pointer_x, scale);
            ruler.text = record->text;
            ruler.label_style = record->label_style;
            _authoring_draw_ruler(ruler_buffer, ruler, scratch);
            if (playhead_shown)
            {
                float32_t mark = WAVEFORM_PLAYHEAD_MARK;
                float32_t x = (float32_t)playhead + pixel * 0.5f;
                vector2_t triangle[3] = {{x - mark * 0.5f, record->ruler - mark * 0.75f}, {x + mark * 0.5f, record->ruler - mark * 0.75f}, {x, record->ruler}};
                add_convex(ruler_buffer, triangle, 3, solid(record->tokens.playhead));
            }
        }

        // ---- the value -----------------------------------------------------------------------------

        void waveform_reveal(waveform_t *waveform, float64_t seconds)
        {
            if (!waveform)
            {
                return;
            }
            bool explicit_window = waveform->view_seconds > 0.0;
            float64_t window = explicit_window ? waveform->view_seconds : waveform->_frame.seconds;
            if (!(window > 0.0))
            {
                return; // nothing laid out yet, so the whole sound is what is in view
            }
            float64_t start = explicit_window ? waveform->view_start : waveform->_frame.start;
            if (seconds < start)
            {
                start = seconds;
            }
            else if (seconds > start + window)
            {
                start = seconds - window;
            }
            waveform->view_start = start;
            waveform->view_seconds = window;
        }

        void waveform_zoom_to_selection(waveform_t *waveform)
        {
            if (!waveform || !waveform->has_selection || !(waveform->selection_end > waveform->selection_start))
            {
                return;
            }
            waveform->view_start = waveform->selection_start;
            waveform->view_seconds = waveform->selection_end - waveform->selection_start;
        }

        // A second on the frame boundary nearest it: what a dragged selection lands on.
        static float64_t _waveform_whole(float64_t seconds, float64_t rate, float64_t duration)
        {
            float64_t frame = floor(seconds * rate + 0.5) / rate;
            return frame < 0.0 ? 0.0 : (frame > duration ? duration : frame);
        }

        // Escape: the selection back as the gesture found it, and the report of what that changed.
        static void _waveform_cancel(_waveform_state_t *state, waveform_t *waveform, waveform_event_t *event)
        {
            _waveform_selection_t before = {};
            uint32_t length = 0;
            if (_authoring_snapshot_restore(state->snapshot, &before, &length, 1) && length == 1)
            {
                bool differs = before.has != waveform->has_selection ||
                               (before.has && (before.start != waveform->selection_start || before.end != waveform->selection_end));
                waveform->has_selection = before.has;
                waveform->selection_start = before.start;
                waveform->selection_end = before.end;
                event->selection_changed = event->selection_changed || differs;
            }
            _waveform_end(state);
        }

        waveform_event_t waveform_view(builder_t builder, waveform_t *waveform, const waveform_options_t &options, source_t source)
        {
            waveform_event_t event = {};
            if (!waveform)
            {
                set_error("ui::waveform_view: a waveform is required");
                return event;
            }
            if (!options.box.id)
            {
                set_error("ui::waveform_view: the waveform's box needs an id");
                return event;
            }
            if (!options.sample_rate)
            {
                set_error("ui::waveform_view: the sample rate is required - it is what turns a frame into seconds");
                return event;
            }
            if (options.frame_count && (!options.samples || !options.channels))
            {
                set_error("ui::waveform_view: %u frames and no samples or channels to read them from", options.frame_count);
                return event;
            }
            context_t owner = context(builder);
            float32_t points_scale = scale(builder);
            uint32_t interactions = options.interactions;
            float64_t rate = (float64_t)options.sample_rate;
            float64_t duration = (float64_t)options.frame_count / rate;
            bool mixed = options.mixed || options.channels <= 1;
            uint32_t lanes = options.mixed ? 1u : (options.channels ? options.channels : 1u);
            bool disabled = options.box.disabled || scope(builder).disabled;

            box_t shell = options.box;
            shell.padding = {}; // the viewport's origin is the element's, which is what every mapping here is in
            shell.scrollbars = true;
            shell.source = source;
            shell.style = options.style;
            _waveform_tokens_t tokens = _waveform_theme(theme(builder), options.color);
            tokens = disabled ? _waveform_dimmed(tokens) : tokens;
            if (shell.style.fill.kind == paint_kind_t::unset)
            {
                shell.style.fill = solid(tokens.ground);
            }

            item_t before = interaction(builder, shell);
            uint64_t view_id = before.id;
            _waveform_state_t *state = (_waveform_state_t *)write_state(builder, view_id, _waveform_state_kind(owner));
            if (!state)
            {
                return event;
            }

            // ---- the window, before anything this frame moves it -----------------------------------------
            // The caller's - both 0 is the whole sound - with the scroll the core applied since the
            // frame was laid out added to it: the wheel and the bar move the container, and the
            // container's offset stands for the window at the width it was laid out with.
            _waveform_frame_t &frame = waveform->_frame;
            bool whole = !(waveform->view_seconds > 0.0);
            float64_t seconds = whole ? duration : waveform->view_seconds;
            float64_t start = whole ? 0.0 : waveform->view_start;
            scroll_offset_t offset_now = scroll_offset(builder, view_id);
            bool laid_out = frame.valid && frame.seconds > 0.0 && frame.viewport.x > 0.0f;
            if (laid_out)
            {
                start += (offset_now.x - frame.offset) * frame.seconds / (float64_t)frame.viewport.x;
            }

            // The pointer, in the element's points, from where the element was last drawn - which is
            // the picture the input was resolved against - and the second under it through that
            // picture's window. Both by the scale that picture was solved at:
            // `pointer` answers this frame's, taken back to the last one's - a factor of 1 to the
            // bit while no zoom moves.
            float32_t frame_scale = frame.scale > 0.0f ? frame.scale : points_scale;
            vector2_t window_pointer = pointer(builder);
            float32_t then = points_scale / frame_scale;
            vector2_t at = {window_pointer.x * then - before.rectangle.x / frame_scale, window_pointer.y * then - before.rectangle.y / frame_scale};
            bool over_view = laid_out && at.x >= 0.0f && at.y >= 0.0f && at.x < frame.viewport.x && at.y < frame.lanes_bottom;
            bool over_lanes = over_view && at.y >= frame.lanes_top;
            float64_t time_at = laid_out ? frame.start + (float64_t)at.x / (float64_t)frame.viewport.x * frame.seconds : 0.0;
            bool space = key_held(builder, application::key_t::space);

            // ---- has the gesture in flight ended? -----------------------------------------------------------
            // Asked before anything is applied, because the frame that reports a release has no travel
            // and no pointer in it. **A gesture lives while its item is held**: one neither held nor
            // released ended some other way - a window losing focus, a full queue - and ends here.
            bool released = state->gesture != _waveform_gesture_t::none && before.released;
            bool gone = state->gesture != _waveform_gesture_t::none && !released && !before.held;
            bool reset = false;
            if (released || gone)
            {
                _waveform_gesture_t ended = state->gesture;
                event.selection_ended = ended == _waveform_gesture_t::select;
                // a click is a plain left press let go without a drag - the frame that reports the
                // release says the gesture's button
                bool plain = released && ended == _waveform_gesture_t::press && before.button == POINTER_BUTTON_LEFT;
                event.clicked = plain && before.clicked;
                reset = plain && before.double_clicked && (interactions & WAVEFORM_RESET);
                _waveform_end(state);
            }

            // ---- the presses that begin a gesture ----------------------------------------------------------
            if (state->gesture == _waveform_gesture_t::none && before.pressed && over_view)
            {
                bool pan = (interactions & WAVEFORM_PAN) && (before.button == POINTER_BUTTON_MIDDLE || (before.button == POINTER_BUTTON_LEFT && space));
                if (pan)
                {
                    state->gesture = _waveform_gesture_t::pan;
                    state->grab = start + (float64_t)at.x / (float64_t)frame.viewport.x * seconds;
                    state->press_x = at.x;
                }
                else if (before.button == POINTER_BUTTON_LEFT)
                {
                    state->gesture = _waveform_gesture_t::press;
                    state->press_time = time_at < 0.0 ? 0.0 : (time_at > duration ? duration : time_at);
                    state->anchor = _waveform_whole(time_at, rate, duration);
                    bool extend = (interactions & WAVEFORM_SELECT) && waveform->has_selection && (modifiers(builder) & application::MODIFIER_SHIFT);
                    if (extend)
                    {
                        // the nearer end moves to the press, and the far one is where the drag pivots
                        bool nearer_start = fabs(time_at - waveform->selection_start) <= fabs(time_at - waveform->selection_end);
                        _waveform_selection_t found = {waveform->has_selection, waveform->selection_start, waveform->selection_end};
                        if (_authoring_snapshot_take(&state->snapshot, allocator(owner), &found, 1, sizeof(found)))
                        {
                            state->anchor = nearer_start ? waveform->selection_end : waveform->selection_start;
                            state->gesture = _waveform_gesture_t::select;
                        }
                    }
                }
            }
            // the drag threshold crossed: a plain press becomes a selection
            if (state->gesture == _waveform_gesture_t::press && before.drag_started && (interactions & WAVEFORM_SELECT))
            {
                _waveform_selection_t found = {waveform->has_selection, waveform->selection_start, waveform->selection_end};
                if (_authoring_snapshot_take(&state->snapshot, allocator(owner), &found, 1, sizeof(found)))
                {
                    state->gesture = _waveform_gesture_t::select;
                }
            }

            // ---- Escape, while there is something for it to put back ---------------------------------------
            bool cancellable = state->gesture == _waveform_gesture_t::select;
            for (uint32_t key_index = 0; cancellable && key_index < before.key_count; key_index++)
            {
                if (before.keys[key_index].key == application::key_t::escape)
                {
                    _waveform_cancel(state, waveform, &event);
                    cancellable = false;
                }
            }

            // ---- the selection: its far end written while the drag runs, since the release has no pointer ----
            if (state->gesture == _waveform_gesture_t::select && (before.held || before.pressed) && laid_out)
            {
                float64_t to = _waveform_whole(time_at, rate, duration);
                float64_t low = to < state->anchor ? to : state->anchor;
                float64_t high = to < state->anchor ? state->anchor : to;
                if (!waveform->has_selection || waveform->selection_start != low || waveform->selection_end != high)
                {
                    waveform->has_selection = true;
                    waveform->selection_start = low;
                    waveform->selection_end = high;
                    event.selection_changed = true;
                }
            }

            // ---- the window: the gestures that move it -----------------------------------------------------
            if (laid_out)
            {
                float64_t width = (float64_t)frame.viewport.x;
                // the pan: the second grabbed at the press kept under the pointer - absolute travel
                // from the press, so the same position twice is the same window
                if (state->gesture == _waveform_gesture_t::pan && before.held)
                {
                    float64_t x = (float64_t)state->press_x + (float64_t)(before.drag_total.x / frame_scale);
                    start = state->grab - x / width * seconds;
                }
                // the zoom, about the pointer: a notch is 2^(1/3), a trackpad's fraction of one its own
                // fraction, a pinch the factor it reports
                bool zooms = (interactions & (WAVEFORM_ZOOM | WAVEFORM_WHEEL_ZOOM)) != 0;
                float64_t factor = 1.0;
                if (zooms && before.wheel.y != 0.0f)
                {
                    factor *= pow(2.0, (float64_t)before.wheel.y / (float64_t)WAVEFORM_ZOOM_NOTCHES);
                }
                if (zooms && before.pinch_scale > 0.0f && before.pinch_scale != 1.0f)
                {
                    factor *= (float64_t)before.pinch_scale;
                }
                if (factor != 1.0 && duration > 0.0)
                {
                    float64_t fraction = (float64_t)at.x / width;
                    float64_t held = start + fraction * seconds; // the second under the pointer, which stays there
                    float64_t shortest = minimum((float64_t)WAVEFORM_MINIMUM_FRAMES / rate, duration);
                    seconds = clamp(seconds / factor, shortest, duration);
                    start = held - fraction * seconds;
                }
            }
            if (reset)
            {
                start = 0.0;
                seconds = duration;
            }
            // follow: the window pages to the playhead - whole pages, and only once it has left - while
            // no gesture of the person's is moving it
            if (waveform->follow && state->gesture == _waveform_gesture_t::none && seconds > 0.0)
            {
                float64_t playhead = waveform->playhead;
                if (playhead > start + seconds)
                {
                    start += floor((playhead - start) / seconds) * seconds;
                }
                else if (playhead < start)
                {
                    start -= ceil((start - playhead) / seconds) * seconds;
                }
            }
            // clamped to the sound: never deeper than WAVEFORM_MINIMUM_FRAMES across, never wider than it
            if (duration > 0.0)
            {
                float64_t shortest = minimum((float64_t)WAVEFORM_MINIMUM_FRAMES / rate, duration);
                seconds = clamp(seconds, shortest, duration);
                start = clamp(start, 0.0, duration - seconds);
            }
            else
            {
                seconds = 0.0;
                start = 0.0;
            }
            event.view_changed = laid_out && (start != frame.start || seconds != frame.seconds);
            waveform->view_start = start;
            waveform->view_seconds = seconds;

            // ---- what the app is told about the pointer -----------------------------------------------------
            event.pointer_valid = over_lanes && (before.hovered || before.held);
            if (event.pointer_valid)
            {
                event.time = time_at;
            }
            if (event.clicked)
            {
                event.time = state->press_time; // the release's own frame has no pointer to ask: where it was pressed
            }
            event.context_menu = before.right_clicked && over_lanes;

            // ---- the element -----------------------------------------------------------------------------
            item_options_t taking = {};
            taking.focusable = interactions != 0 && !disabled;
            taking.buttons = POINTER_BUTTON_LEFT | POINTER_BUTTON_RIGHT | ((interactions & WAVEFORM_PAN) ? POINTER_BUTTON_MIDDLE : 0u);
            taking.drag = true;
            // the middle pans, on purpose, where it is taken; the right is the menu's and drags nothing
            taking.drag_buttons = POINTER_BUTTON_LEFT | ((interactions & WAVEFORM_PAN) ? POINTER_BUTTON_MIDDLE : 0u);
            taking.no_activation_keys = true; // Space is the pan's, never an activation
            if (interactions & (WAVEFORM_ZOOM | WAVEFORM_WHEEL_ZOOM))
            {
                taking.wheel = true;
                taking.wheel_modifiers = application::MODIFIER_CONTROL | application::MODIFIER_SUPER; // the container's and the page's otherwise
                taking.wheel_notched = (interactions & WAVEFORM_WHEEL_ZOOM) != 0;                     // ... but for a mouse's notch: a trackpad's pan still pans
            }
            taking.pinch = (interactions & (WAVEFORM_ZOOM | WAVEFORM_WHEEL_ZOOM)) != 0;
            bool panning = state->gesture == _waveform_gesture_t::pan || ((interactions & WAVEFORM_PAN) && space && (before.hovered || before.held));
            taking.cursor = panning ? application::cursor_t::move : ((interactions & WAVEFORM_SELECT) ? application::cursor_t::text : application::cursor_t::arrow);
            taking.role = role_t::image;
            taking.label = "waveform";
            static const chord_t CANCEL[1] = {{application::key_t::escape, 0}};
            if (state->gesture == _waveform_gesture_t::select)
            {
                taking.keys = CANCEL;
                taking.key_count = 1;
            }

            _waveform_record_t *record = allocate_struct<_waveform_record_t>(allocator_temporary());
            if (!record)
            {
                return event;
            }
            record->waveform = waveform;
            record->options = options;
            record->tokens = tokens;
            record->text = text_context(owner);
            record->label_style.face = face(builder);
            record->label_style.pixel_size = CANVAS_RULER_FONT * points_scale;
            record->pyramids = _waveform_lane_pyramids(builder, view_id, options, lanes, mixed);
            record->lanes = lanes;
            record->mixed = mixed;
            record->start = start;
            record->seconds = seconds;
            record->duration = duration;
            record->ruler = options.no_ruler ? 0.0f : WAVEFORM_RULER_THICKNESS;
            record->scrollbar = scrollbar_width(builder);
            record->pointer_valid = over_view && (before.hovered || before.held);
            record->pointer_x = at.x;

            // The container: the sound at this window's zoom is the content's width, so the core's
            // own wheel and bar scroll it; never taller than the view, so a vertical wheel walks on.
            virtual_t content = {};
            float64_t width = laid_out ? (float64_t)frame.viewport.x : 0.0;
            content.content_width = seconds > 0.0 ? duration / seconds * width : 0.0;
            content.content_height = 0.0;
            content.declare = _waveform_declare;
            content.user_data = record;
            if (laid_out && seconds > 0.0)
            {
                // written live, so this frame's solve places the container where the window now is
                scroll_offset_t wanted = {start / seconds * width, 0.0};
                if (fabs(wanted.x - offset_now.x) > 1.0e-7 || fabs(offset_now.y) > 1.0e-7)
                {
                    set_scroll_offset(builder, view_id, wanted);
                }
            }
            virtual_item(builder, shell, taking, content, source);
            return event;
        }
    } // namespace ui
} // namespace pyco
