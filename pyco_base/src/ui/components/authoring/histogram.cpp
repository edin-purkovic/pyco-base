// histogram.cpp - where the pixels are.
//
// A histogram is bins of counts and nothing else: a value like the curve, with no builder and no
// context, so a tool with no window measures an image with it and `pyco-base-tests` checks the
// whole of the arithmetic headlessly. The view over it is a component like any other.
//
// Two rules hold this file up.
//
// **The serial and the parallel answer are the same, by construction.** One function counts a
// run of rows into a set of bins, and both doors call it - the thread that asked, or a worker
// with a partial of its own. Nothing in the counting knows which it is, so there is no second
// implementation to drift, and the case that asserts the two are equal is checking the merge
// rather than the arithmetic.
//
// **Each channel is one ribbon, and never a path.** A histogram under a drag is counted again
// every frame, so what it draws is a new shape every frame - and a path is a coverage mask cached
// in the atlas under its geometry, which made the first cut an entry a frame that nothing would
// ask for again, until the pages ran out and the glyphs after it had nowhere to go. A ribbon is a
// quad record a bin with the sides the bins share drawn hard, so a translucent overlay has no
// seam at any bin, and nothing it draws goes near the atlas.

#include "internal.h"
#include <math.h>
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace ui
    {
        // ---- the value -------------------------------------------------------------------------

        bool histogram_init(histogram_t *histogram, allocator_t *allocator, uint32_t bins, uint32_t channels)
        {
            if (!histogram)
            {
                return false;
            }
            histogram_free(histogram);
            // Both bounded, so `bins * channels` - every size below - can never wrap: unbounded
            // channels made 4096 x 1048576 a zero-byte allocation that the clear then memset far
            // past. The sizes are size_t besides, which is the arithmetic that cannot wrap at all.
            if (!bins || !channels || bins > HISTOGRAM_MAXIMUM_BINS || channels > HISTOGRAM_MAXIMUM_CHANNELS)
            {
                set_error("ui::histogram_init: %u bin(s) and %u channel(s) is not a histogram (bins 1..%u, channels 1..%u)", bins, channels,
                          HISTOGRAM_MAXIMUM_BINS, HISTOGRAM_MAXIMUM_CHANNELS);
                return false;
            }
            allocator_t *owner = allocator ? allocator : allocator_default();
            histogram->allocator = owner;
            histogram->counts = allocate_array<uint32_t>(owner, (size_t)bins * channels);
            histogram->maximum = allocate_array<uint32_t>(owner, channels);
            histogram->total = allocate_array<uint64_t>(owner, channels);
            if (!histogram->counts || !histogram->maximum || !histogram->total)
            {
                histogram_free(histogram);
                set_error("ui::histogram_init: out of memory");
                return false;
            }
            histogram->bins = bins;
            histogram->channels = channels;
            histogram_clear(histogram);
            return true;
        }

        void histogram_free(histogram_t *histogram)
        {
            if (!histogram)
            {
                return; // null is a no-op, as every free in the library is
            }
            if (!histogram->allocator)
            {
                *histogram = {}; // never initialised: nothing to give back
                return;
            }
            free(histogram->allocator, histogram->counts, (size_t)histogram->bins * histogram->channels * sizeof(uint32_t));
            free(histogram->allocator, histogram->maximum, (size_t)histogram->channels * sizeof(uint32_t));
            free(histogram->allocator, histogram->total, (size_t)histogram->channels * sizeof(uint64_t));
            *histogram = {};
        }

        void histogram_clear(histogram_t *histogram)
        {
            if (!histogram || !histogram->counts)
            {
                return;
            }
            memset(histogram->counts, 0, (size_t)histogram->bins * histogram->channels * sizeof(uint32_t));
            memset(histogram->maximum, 0, (size_t)histogram->channels * sizeof(uint32_t));
            memset(histogram->total, 0, (size_t)histogram->channels * sizeof(uint64_t));
            histogram->version++;
        }

        // The tallest bin and the sample count of one row, recomputed after anything writes into
        // it. Kept on the histogram so a view scales without a pass of its own every frame - which
        // is the whole reason `maximum` and `total` are fields rather than questions.
        static void _histogram_summarise(histogram_t *histogram, uint32_t channel)
        {
            const uint32_t *counts = histogram->counts + (size_t)channel * histogram->bins;
            uint32_t tallest = 0;
            uint64_t total = 0;
            for (uint32_t bin = 0; bin < histogram->bins; bin++)
            {
                tallest = counts[bin] > tallest ? counts[bin] : tallest;
                total += counts[bin];
            }
            histogram->maximum[channel] = tallest;
            histogram->total[channel] = total;
        }

        void histogram_add(histogram_t *histogram, uint32_t channel, const channel_t &values, uint32_t count, float64_t minimum, float64_t maximum)
        {
            if (!histogram || !histogram->counts || channel >= histogram->channels || !values.data || !count)
            {
                return;
            }
            // A range is finite and has width. An infinite bound passed `maximum > minimum` and
            // made the scale 0 and the offset infinite, whose product is a NaN that no clamp
            // catches - converting it to a bin index is undefined. Its width has to be finite too:
            // two finite bounds a long way apart overflow when subtracted.
            float64_t span = maximum - minimum;
            if (!isfinite(minimum) || !isfinite(maximum) || !isfinite(span) || !(span > 0.0))
            {
                set_error("ui::histogram_add: [%g, %g] is not a finite range with bins to count into", minimum, maximum);
                return;
            }
            uint32_t *counts = histogram->counts + (size_t)channel * histogram->bins;
            float64_t bins = (float64_t)histogram->bins;
            float64_t last = (float64_t)(histogram->bins - 1);
            for (uint32_t index = 0; index < count; index++)
            {
                float64_t value = series_value(values, index);
                // Not a number is not a sample - a gap, as a chart draws one - and it is skipped
                // before anything is computed from it: converting a NaN to a bin index is
                // undefined, which on x86 is INT64_MIN and a write far outside the counts, and on
                // arm64 is 0 and a sample that was never there counted into the first bin.
                if (value != value)
                {
                    continue;
                }
                // Outside lands in the end bins rather than being dropped: a histogram that
                // silently counted fewer samples than it was given would make every percentile
                // and every total a lie about the data. Clamped **before** the conversion, which
                // is defined only inside int64's range - an infinity, or a value a long way past
                // an end, is outside it.
                float64_t position = (value - minimum) / span * bins; // divided first: an infinite sample is an infinite position, never 0 x infinity
                uint32_t bin = position <= 0.0 ? 0u : (position >= last ? (uint32_t)last : (uint32_t)position);
                counts[bin]++;
            }
            _histogram_summarise(histogram, channel);
            histogram->version++;
        }

        uint32_t histogram_percentile(const histogram_t &histogram, uint32_t channel, float64_t fraction)
        {
            if (!histogram.counts || channel >= histogram.channels || !histogram.bins)
            {
                return 0;
            }
            uint64_t total = histogram.total[channel];
            if (!total)
            {
                return 0;
            }
            const uint32_t *counts = histogram.counts + (size_t)channel * histogram.bins;
            // The bin at and below which `fraction` of the samples lie. `<=` on the running sum,
            // so a fraction of 0 answers the first bin that holds anything rather than bin 0
            // whatever is in it, and a fraction of 1 answers the last such bin.
            float64_t wanted = clamp(fraction, 0.0, 1.0) * (float64_t)total;
            uint64_t seen = 0;
            for (uint32_t bin = 0; bin < histogram.bins; bin++)
            {
                seen += counts[bin];
                if ((float64_t)seen >= wanted && counts[bin])
                {
                    return bin;
                }
            }
            return histogram.bins - 1;
        }

        // ---- an image's five channels ----------------------------------------------------------
        // Rec. 709 luma over the **sRGB-encoded** values, which is what every image tool's "RGB"
        // histogram shows - a luminance computed in linear light is a different picture and would
        // not line up with the levels handles drawn under it.

        static uint32_t _histogram_luma(uint32_t red, uint32_t green, uint32_t blue)
        {
            // Fixed point over 16 bits: the same answer on every machine, which a golden image and
            // a serial-equals-parallel case both need.
            uint32_t luma = (13933u * red + 46871u * green + 4732u * blue + 32768u) >> 16;
            return luma > 255u ? 255u : luma;
        }

        // The one counting pass. Both doors call it - the calling thread over every row, or a
        // worker over its own run into a partial - so the serial and the parallel answers are the
        // same arithmetic and not two implementations that agree today.
        static void _histogram_count_rows(const uint8_t *pixels, uint32_t row_stride, uint32_t first_column, uint32_t columns,
                                          uint32_t first_row, uint32_t last_row, uint32_t *counts, uint32_t bins)
        {
            for (uint32_t row = first_row; row < last_row; row++)
            {
                const uint8_t *pixel = pixels + (size_t)row * row_stride + (size_t)first_column * 4;
                for (uint32_t column = 0; column < columns; column++, pixel += 4)
                {
                    uint32_t red = pixel[0];
                    uint32_t green = pixel[1];
                    uint32_t blue = pixel[2];
                    uint32_t alpha = pixel[3];
                    counts[(size_t)(uint32_t)histogram_channel_t::luminance * bins + _histogram_luma(red, green, blue)]++;
                    counts[(size_t)(uint32_t)histogram_channel_t::red * bins + red]++;
                    counts[(size_t)(uint32_t)histogram_channel_t::green * bins + green]++;
                    counts[(size_t)(uint32_t)histogram_channel_t::blue * bins + blue]++;
                    counts[(size_t)(uint32_t)histogram_channel_t::alpha * bins + alpha]++;
                }
            }
        }

        struct _histogram_job_t
        {
            const uint8_t *pixels;
            uint32_t row_stride;
            uint32_t first_column, columns, first_row;
            uint32_t *counts; // the histogram's own, written under `merging` and nowhere else
            mutex_t merging;
        };

        // One batch of rows into a partial on **this batch's own stack**, merged into the
        // histogram under the lock. Not a partial per worker: `worker_index` is 0 for every thread
        // that is not one of this pool's workers - the caller helping while it waits, another
        // pool's worker helping this queue - so two threads can be handed batches under the one
        // index and count into one partial at once. A batch is only ever one thread's, so its
        // partial needs no rule at all, and the lock is taken once per batch of
        // HISTOGRAM_ROWS_PER_JOB rows rather than once per pixel.
        static void _histogram_job(void *user_data, uint32_t begin, uint32_t end, uint32_t worker_index)
        {
            PYCO_UNUSED(worker_index);
            const _histogram_job_t *job = (const _histogram_job_t *)user_data;
            uint32_t partial[HISTOGRAM_IMAGE_CHANNELS * 256];
            memset(partial, 0, sizeof(partial));
            _histogram_count_rows(job->pixels, job->row_stride, job->first_column, job->columns, job->first_row + begin, job->first_row + end,
                                  partial, 256);
            lock(job->merging);
            for (uint32_t entry = 0; entry < PYCO_COUNT_OF(partial); entry++)
            {
                job->counts[entry] += partial[entry];
            }
            unlock(job->merging);
        }

        // One edge of a region, clamped into [0, limit] **in float before** it becomes an
        // integer: the conversion is defined only inside the integer's range, and a coordinate a
        // long way outside the image, an infinity or a NaN is outside it. A NaN is the near edge.
        static uint32_t _histogram_edge(float32_t value, uint32_t limit)
        {
            return value > 0.0f ? (value < (float32_t)limit ? (uint32_t)value : limit) : 0u;
        }

        // The region a caller asked for, clamped into the image. `{}` is the whole of it.
        static bool _histogram_region(rectangle_t region, uint32_t width, uint32_t height,
                                      uint32_t *first_column, uint32_t *columns, uint32_t *first_row, uint32_t *rows)
        {
            float32_t left = region.width > 0.0f ? region.x : 0.0f;
            float32_t top = region.height > 0.0f ? region.y : 0.0f;
            float32_t right = region.width > 0.0f ? region.x + region.width : (float32_t)width;
            float32_t bottom = region.height > 0.0f ? region.y + region.height : (float32_t)height;
            uint32_t x0 = _histogram_edge(left, width);
            uint32_t y0 = _histogram_edge(top, height);
            uint32_t x1 = _histogram_edge(right, width);
            uint32_t y1 = _histogram_edge(bottom, height);
            if (x1 <= x0 || y1 <= y0)
            {
                return false;
            }
            *first_column = x0;
            *columns = x1 - x0;
            *first_row = y0;
            *rows = y1 - y0;
            return true;
        }

        static void _histogram_add_pixels(histogram_t *histogram, const uint8_t *pixels, uint32_t width, uint32_t height,
                                          rectangle_t region, jobs::context_t workers)
        {
            if (!histogram || !histogram->counts || !pixels || !width || !height)
            {
                return;
            }
            if (histogram->bins != 256 || histogram->channels != HISTOGRAM_IMAGE_CHANNELS)
            {
                set_error("ui::histogram_add_image: an image histogram is 256 bins over %u channels, not %u over %u",
                          HISTOGRAM_IMAGE_CHANNELS, histogram->bins, histogram->channels);
                return;
            }
            uint32_t first_column = 0, columns = 0, first_row = 0, rows = 0;
            if (!_histogram_region(region, width, height, &first_column, &columns, &first_row, &rows))
            {
                return; // a region outside the image counts nothing, which is not an error
            }
            uint32_t row_stride = width * 4;
            mutex_t merging = {};
            if (jobs::is_valid(workers) && rows >= HISTOGRAM_ROWS_PER_JOB * 2)
            {
                merging = mutex_create();
            }
            if (!merging._sdl)
            {
                // No workers, too few rows to be worth a fan-out, or no lock to merge under: this
                // thread counts straight into the histogram, through the same counting pass.
                _histogram_count_rows(pixels, row_stride, first_column, columns, first_row, first_row + rows, histogram->counts, 256);
            }
            else
            {
                _histogram_job_t job = {pixels, row_stride, first_column, columns, first_row, histogram->counts, merging};
                jobs::parallel_for(workers, rows, HISTOGRAM_ROWS_PER_JOB, _histogram_job, &job);
                destroy(merging);
            }
            for (uint32_t channel = 0; channel < histogram->channels; channel++)
            {
                _histogram_summarise(histogram, channel);
            }
            histogram->version++;
        }

        void histogram_add_image(histogram_t *histogram, const image_t &image, rectangle_t region, jobs::context_t workers)
        {
            _histogram_add_pixels(histogram, image.pixels, image.width, image.height, region, workers);
        }

        void histogram_add_surface(histogram_t *histogram, const shapes::surface_t &surface, rectangle_t region, jobs::context_t workers)
        {
            _histogram_add_pixels(histogram, surface.pixels, surface.width, surface.height, region, workers);
        }

        // ---- the outline ------------------------------------------------------------------------

        // A bin's height as a fraction of the area, linear or logarithmic. The log adds
        // HISTOGRAM_LOG_FLOOR first so that an empty bin is 0 rather than minus infinity and a bin
        // holding one sample is visible, which is the whole reason a log axis is offered: beside a
        // dense channel a sparse one is a flat line on a linear one.
        float32_t _histogram_fraction(uint32_t count, uint32_t tallest, bool logarithmic)
        {
            if (!tallest)
            {
                return 0.0f;
            }
            float32_t fraction = 0.0f;
            if (!logarithmic)
            {
                fraction = (float32_t)count / (float32_t)tallest;
            }
            else
            {
                float32_t ceiling = logf((float32_t)tallest + HISTOGRAM_LOG_FLOOR);
                if (!(ceiling > 0.0f))
                {
                    return 0.0f;
                }
                fraction = logf((float32_t)count + HISTOGRAM_LOG_FLOOR) / ceiling;
            }
            // A bin taller than the scale - an end bin on a linear view - reaches the top and stops
            // there: its clipping mark is what says how heavy it is.
            return fraction < 1.0f ? fraction : 1.0f;
        }

        void _histogram_ribbon(render_buffer_t buffer, const histogram_t &histogram, uint32_t channel, rectangle_t area, uint32_t tallest,
                               bool logarithmic, const paint_t &paint, allocator_t *scratch)
        {
            if (!histogram.counts || channel >= histogram.channels || !histogram.bins || !(area.width > 0.0f) || !(area.height > 0.0f))
            {
                return;
            }
            const uint32_t *counts = histogram.counts + (size_t)channel * histogram.bins;
            uint32_t pairs = histogram.bins + 2;
            vector2_t *tops = allocate_array<vector2_t>(scratch, pairs);
            vector2_t *bases = allocate_array<vector2_t>(scratch, pairs);
            if (!tops || !bases)
            {
                return;
            }
            float32_t baseline = area.y + area.height;
            // One pair per bin centre, and the two ends at the strip's own edges at the end bins'
            // heights: `bins + 2`, which is what the capacity case counts. A stepped outline would
            // be two pairs a bin, and at a bin a pixel wide nobody can tell them apart.
            tops[0] = {area.x, baseline - area.height * _histogram_fraction(counts[0], tallest, logarithmic)};
            bases[0] = {area.x, baseline};
            for (uint32_t bin = 0; bin < histogram.bins; bin++)
            {
                float32_t at = area.x + area.width * ((float32_t)bin + 0.5f) / (float32_t)histogram.bins;
                tops[bin + 1] = {at, baseline - area.height * _histogram_fraction(counts[bin], tallest, logarithmic)};
                bases[bin + 1] = {at, baseline};
            }
            tops[pairs - 1] = {area.x + area.width, tops[pairs - 2].y};
            bases[pairs - 1] = {area.x + area.width, baseline};
            add_ribbon(buffer, tops, bases, pairs, paint);
        }

        // ---- the view ---------------------------------------------------------------------------
        // The overlay order is red, green, blue, luminance, alpha: what an image tool draws, so the
        // mix over a neutral image reads grey rather than whichever channel happened to be last.

        struct _histogram_drawn_t
        {
            uint32_t channel; // histogram_channel_t
            uint32_t bit;     // HISTOGRAM_*
        };
        static const _histogram_drawn_t HISTOGRAM_ORDER[HISTOGRAM_IMAGE_CHANNELS] = {
            {(uint32_t)histogram_channel_t::red, HISTOGRAM_RED},
            {(uint32_t)histogram_channel_t::green, HISTOGRAM_GREEN},
            {(uint32_t)histogram_channel_t::blue, HISTOGRAM_BLUE},
            {(uint32_t)histogram_channel_t::luminance, HISTOGRAM_LUMINANCE},
            {(uint32_t)histogram_channel_t::alpha, HISTOGRAM_ALPHA},
        };

        // The caller's colors are given **in bit order** - luminance, red, green, blue, alpha -
        // which is the order the bits are declared in and not the order they are drawn in, so an
        // app fills the array by reading the flags rather than by knowing the overlay rule.
        color_t _histogram_channel_color(const theme_t &tokens, uint32_t channel, const color_t *colors)
        {
            if (colors && colors[channel].a > 0.0f)
            {
                return colors[channel];
            }
            switch ((histogram_channel_t)channel)
            {
            case histogram_channel_t::red:
            {
                return tokens.error; // the theme's own red, so a preset that retunes its palette retunes this
            }
            case histogram_channel_t::green:
            {
                return tokens.success;
            }
            case histogram_channel_t::blue:
            {
                return tokens.link;
            }
            case histogram_channel_t::alpha:
            {
                return tokens.text;
            }
            case histogram_channel_t::luminance:
            {
                break;
            }
            }
            return tokens.text_muted;
        }

        uint32_t _histogram_tallest(const histogram_t &histogram, uint32_t channels, bool logarithmic)
        {
            // **A linear view scales to the tallest interior bin.** The two end bins are where a
            // clipped image piles up - a blown sky, a crushed shadow - and one of them setting the
            // scale flattens every other bin into the baseline, which hides the very distribution
            // the view is for. They reach the top and stop there, and the clipping marks say they
            // are heavy. A log view keeps the tallest overall: the log already stops a spike from
            // flattening the rest, and clipping it there would only lose the spike's own height.
            // So does an image with nothing between its ends - a mask of black and white - which
            // has no interior to scale to and would otherwise be drawn as nothing at all.
            uint32_t interior = 0;
            uint32_t overall = 0;
            for (uint32_t entry = 0; entry < HISTOGRAM_IMAGE_CHANNELS; entry++)
            {
                uint32_t channel = HISTOGRAM_ORDER[entry].channel;
                if (!(channels & HISTOGRAM_ORDER[entry].bit) || channel >= histogram.channels)
                {
                    continue;
                }
                overall = histogram.maximum[channel] > overall ? histogram.maximum[channel] : overall;
                const uint32_t *counts = histogram.counts + (size_t)channel * histogram.bins;
                for (uint32_t bin = 1; bin + 1 < histogram.bins; bin++)
                {
                    interior = counts[bin] > interior ? counts[bin] : interior;
                }
            }
            return !logarithmic && interior ? interior : overall;
        }

        // Every drawn channel against **one** y scale - _histogram_tallest's, over the channels
        // being drawn - or an overlay would say three different things about the same height.
        void _histogram_draw(builder_t builder, render_buffer_t buffer, const histogram_t &histogram, rectangle_t area,
                             uint32_t channels, bool logarithmic, const color_t *colors, float32_t opacity)
        {
            const theme_t &tokens = theme(builder);
            allocator_t *scratch = allocator_temporary();
            uint32_t tallest = _histogram_tallest(histogram, channels, logarithmic);
            if (!tallest)
            {
                return;
            }
            for (uint32_t entry = 0; entry < HISTOGRAM_IMAGE_CHANNELS; entry++)
            {
                uint32_t channel = HISTOGRAM_ORDER[entry].channel;
                if (!(channels & HISTOGRAM_ORDER[entry].bit) || channel >= histogram.channels)
                {
                    continue;
                }
                color_t color = _histogram_channel_color(tokens, channel, colors);
                _histogram_ribbon(buffer, histogram, channel, area, tallest, logarithmic, solid(_fade(color, opacity)), scratch);
            }
        }

        uint32_t _histogram_readout(const histogram_t &histogram, uint32_t channels, uint32_t bin, char *out, uint32_t capacity)
        {
            if (!out || !capacity)
            {
                return 0;
            }
            out[0] = 0;
            if (!histogram.counts || bin >= histogram.bins)
            {
                return 0;
            }
            // In the channels' own order rather than the overlay's: a reader scans a plate left to
            // right, and luminance, red, green, blue, alpha is the order every image tool lists them.
            static const struct
            {
                uint32_t bit;
                uint32_t channel;
                const char *initial;
            } NAMED[] = {
                {HISTOGRAM_LUMINANCE, (uint32_t)histogram_channel_t::luminance, "L"},
                {HISTOGRAM_RED, (uint32_t)histogram_channel_t::red, "R"},
                {HISTOGRAM_GREEN, (uint32_t)histogram_channel_t::green, "G"},
                {HISTOGRAM_BLUE, (uint32_t)histogram_channel_t::blue, "B"},
                {HISTOGRAM_ALPHA, (uint32_t)histogram_channel_t::alpha, "A"},
            };
            uint32_t drawn = 0;
            for (uint32_t entry = 0; entry < PYCO_COUNT_OF(NAMED); entry++)
            {
                drawn += (channels & NAMED[entry].bit) && NAMED[entry].channel < histogram.channels ? 1u : 0u;
            }
            if (!drawn)
            {
                return 0;
            }
            // snprintf is safe here where it is not for a float: `%u` has no locale-dependent form.
            int written = snprintf(out, capacity, "%u", bin);
            uint32_t used = written > 0 ? minimum((uint32_t)written, capacity - 1) : 0u;
            for (uint32_t entry = 0; entry < PYCO_COUNT_OF(NAMED); entry++)
            {
                if (!(channels & NAMED[entry].bit) || NAMED[entry].channel >= histogram.channels)
                {
                    continue;
                }
                uint32_t count = histogram.counts[(size_t)NAMED[entry].channel * histogram.bins + bin];
                written = drawn == 1 ? snprintf(out + used, capacity - used, ": %u", count)
                                     : snprintf(out + used, capacity - used, "  %s %u", NAMED[entry].initial, count);
                used = written > 0 ? minimum(used + (uint32_t)written, capacity - 1) : used;
            }
            return used;
        }

        void histogram_view(builder_t builder, const histogram_t *histogram, const histogram_view_options_t &options, source_t source)
        {
            // The option, where set, wins - `box_t::source`'s rule: a component passes its caller's
            // place through it, and the call's own is what stands where it passed none. It stood the
            // other way round here, where the option was read by nothing: a call's own place is
            // always there in a debug build.
            source = options.source.file ? options.source : source;
            const theme_t &tokens = theme(builder);
            uint32_t channels = options.channels ? options.channels : HISTOGRAM_LUMINANCE;
            style_t style = options.style;
            if (style.fill.kind == paint_kind_t::unset)
            {
                style.fill = solid(tokens.chart.plot_background.a > 0.0f ? tokens.chart.plot_background : tokens.background);
            }
            if (style.border.kind == paint_kind_t::unset)
            {
                style.border = solid(tokens.border);
                style.border_width = pixels(1);
                style.corner_radius = corners(tokens.corner_radius);
            }
            box_t box = {};
            box.id = "histogram";
            box.key = options.key;
            box.width = options.width > 0.0f ? fixed(options.width) : grow();
            box.height = fixed(options.height > 0.0f ? options.height : HISTOGRAM_HEIGHT);
            box.overflow = overflow_t::clip;
            box.style = style;
            box.source = source;

            // An item only when it has a read-out to answer with: a strip nobody can ask anything
            // of has no business taking the pointer away from what is under it.
            // The id before the box, so the solved rectangle can be asked for by name: a box is
            // not an item, so there is no item_t to read one off, and `element_result` answers
            // last frame's solve - which is what every component's own drawing is measured
            // against, the solve not having run yet in the frame that records it.
            uint64_t strip_id = id(builder, "histogram", options.key);
            item_t strip = {};
            element_t element = {};
            if (options.readout)
            {
                item_options_t gesture = {};
                gesture.cursor = application::cursor_t::crosshair;
                strip = item(builder, box, gesture, source);
                element = strip.element;
            }
            else
            {
                element = pyco::ui::box(builder, box, source);
            }
            element_result_t strip_was = element_result(builder, strip_id);
            rectangle_t solved = strip_was.rectangle;
            float32_t points_scale = scale(builder);          // this frame's: what the read-out's words are laid out at
            float32_t width = solved.width / strip_was.scale; // last frame's pixels, by the scale they were solved at
            float32_t height = solved.height / strip_was.scale;
            if (!histogram || !histogram->counts || !(width > 1.0f) || !(height > 1.0f))
            {
                return; // the frame before the solve has placed it, or nothing to draw
            }
            render_buffer_t buffer = element_render(builder, element);
            rectangle_t area = {0.0f, 0.0f, width, height};
            // Inside a disabled control the view is drawn as that control's own marks are, at
            // `_disabled_alpha()` - or a disabled levels control is a dimmed column of fields over
            // a histogram at full strength, which reads as enabled. The scope says it whether the
            // control set `disabled` or a gallery forced the state.
            scope_t around = scope(builder);
            float32_t dim = around.disabled || around.forced_state == control_state_t::disabled ? _disabled_alpha() : 1.0f;
            uint32_t drawn = 0;
            for (uint32_t entry = 0; entry < HISTOGRAM_IMAGE_CHANNELS; entry++)
            {
                drawn += (channels & HISTOGRAM_ORDER[entry].bit) ? 1u : 0u;
            }
            // One channel is drawn whole: the overlay opacity exists so that two channels crossing
            // read as a mix, and a single channel faded for no reason is just a fainter picture.
            _histogram_draw(builder, buffer, *histogram, area, channels, options.logarithmic, options.colors,
                            (drawn > 1 ? HISTOGRAM_OVERLAY_OPACITY : 1.0f) * dim);

            // The clipping marks: a wedge at whichever end holds more than HISTOGRAM_CLIP_FRACTION
            // of a channel's samples in its one end bin, which is what "there is detail past the
            // end of the range" means as a number rather than as a look.
            if (options.clipping)
            {
                for (uint32_t end = 0; end < 2; end++)
                {
                    bool clipped = false;
                    for (uint32_t entry = 0; entry < HISTOGRAM_IMAGE_CHANNELS && !clipped; entry++)
                    {
                        uint32_t channel = HISTOGRAM_ORDER[entry].channel;
                        if (!(channels & HISTOGRAM_ORDER[entry].bit) || channel >= histogram->channels || !histogram->total[channel])
                        {
                            continue;
                        }
                        const uint32_t *counts = histogram->counts + (size_t)channel * histogram->bins;
                        uint32_t bin = end ? histogram->bins - 1 : 0;
                        clipped = (float64_t)counts[bin] > (float64_t)histogram->total[channel] * HISTOGRAM_CLIP_FRACTION;
                    }
                    if (!clipped)
                    {
                        continue;
                    }
                    constexpr float32_t MARK = 6.0f;
                    rectangle_t wedge = {end ? width - MARK : 0.0f, 0.0f, MARK, MARK};
                    add_rect(buffer, wedge, {.fill = solid(_fade(tokens.warning.a > 0.0f ? tokens.warning : tokens.error, dim))});
                }
            }

            if (options.readout && (strip.hovered || strip.held))
            {
                float32_t at = strip.pointer.x / strip.scale;
                uint32_t bin = (uint32_t)clamp(at / width * (float32_t)histogram->bins, 0.0f, (float32_t)(histogram->bins - 1));
                float32_t column = width / (float32_t)histogram->bins;
                add_rect(buffer, {area.x + column * (float32_t)bin, area.y, column < 1.0f ? 1.0f : column, height},
                         {.fill = solid(_fade(tokens.text, 0.35f))});
                char words[96];
                _histogram_readout(*histogram, channels, bin, words, sizeof(words));
                const char *text = format(builder, "%s", words);
                pyco::text::text_style_t label = {};
                label.face = face(builder);
                label.pixel_size = font_size(builder) * points_scale;
                pyco::text::paragraph_t paragraph = pyco::text::layout(text_context(context(builder)), label, string(text), {}, allocator_temporary());
                if (!paragraph.lines)
                {
                    return; // not laid out, and said: no plate this frame
                }
                float32_t box_width = paragraph.size.x / points_scale + 8.0f;
                float32_t box_height = paragraph.size.y / points_scale + 4.0f;
                rectangle_t plate = {clamp(area.x + column * (float32_t)bin + 4.0f, 0.0f, width - box_width), 4.0f, box_width, box_height};
                add_rect(buffer, plate, {.fill = solid(_fade(style.fill.color, 0.9f)), .border = solid(tokens.border), .border_width = pixels(1)});
                add_text(buffer, paragraph, {plate.x + 4.0f, plate.y + 2.0f}, solid(tokens.text_muted));
            }
        }

    } // namespace ui
} // namespace pyco
