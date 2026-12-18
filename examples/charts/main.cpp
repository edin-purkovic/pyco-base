// charts - the chart frame and its marks. A page of charts over generated data, drawn
// through the same core every other component is drawn through: themed, inspectable and
// screenshot-checkable like the rest.
//
//   charts [--software] --screenshot out.png [--frames N]
//   charts --page all|plane|space                 which half to draw (default: all, on one scrollable page)
//   charts --scroll <points>                      start scrolled down; a headless run has no wheel
//   charts --probe <x>                            put the crosshair at that x on every chart that
//                                                 has one, which is both what a synchronised
//                                                 dashboard crosshair is and the only way a
//                                                 headless run pictures the read-outs and tooltip
//   charts --theme default|dark|light|one_dark|tiniri_dark|tiniri_light
//   charts --inspect                                the core's inspector over the page
//   charts --track-memory --close-after N           every context on a tracking allocator; exit 1 on a leak
//   charts --benchmark [--frames N]                 the declaration, the solve and the emission of
//                                                   a page, timed begin to end over N frames -
//                                                   headless: a hidden window, nothing presented
//   charts --rest                                   left alone on a hidden window until it asks for
//                                                   nothing; exit 1 if it does not
//
// Builds with PYCO_GRAPHICS=OFF as well: nothing here needs a device. A tool on
// `application::run`, at rest until there is a reason to draw: a chart has no clock of its own,
// and every gesture on one is input.

#include "pyco_base.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace pyco;

constexpr uint32_t SAMPLES = 240;
constexpr uint32_t BARS = 7;

// A schedule kept the way an app keeps one: a task starts somewhere and lasts so long. Its end is
// computed rather than stored, which no channel can say - a channel is a column of numbers - so
// the gantt reads it through the callback door, `series_t::sample`.
struct task_t
{
    float32_t start, length;
    uint32_t color; // an entry of the palette, through the gantt's color channel
};

struct data_t
{
    float32_t x[SAMPLES];
    float32_t sine[SAMPLES];
    float32_t noisy[SAMPLES];
    float32_t drift[SAMPLES];
    float32_t bar_values[BARS];
    float32_t bar_second[BARS];
    float32_t scatter_x[SAMPLES];
    float32_t scatter_y[SAMPLES];
    float32_t scatter_size[SAMPLES];
    int64_t times[SAMPLES];
    float32_t series_over_time[SAMPLES];
    // the marks that need more than one channel
    float32_t open[64], close[64], low[64], high[64];
    float32_t heat[9 * 12];
    task_t tasks[6];
    float32_t shares[6];
    float32_t spread[120];
    // in space
    float32_t surface[41 * 41];
    float32_t cloud_x[400], cloud_y[400], cloud_z[400], cloud_size[400];
    float32_t field[8 * 8];
    float32_t field_thousands[8 * 8]; // the same field in thousands, for an axis that folds them
    float32_t violin[4][90];          // four distributions, for the mark the library does not ship
    float32_t helix_x[200], helix_y[200], helix_z[200];
    float32_t decades[60], decade_x[60];                   // a log axis, which needs values spanning decades
    float32_t band_low[SAMPLES], band_high[SAMPLES];       // a range area: a confidence band
    float32_t error_low[BARS], error_high[BARS];           // error bars, relative to the bar's own value
    float32_t stack_a[BARS], stack_b[BARS], stack_c[BARS]; // three series to stack
    float32_t sparse_x[9], sparse_y[9];                    // few enough samples that a smooth curve says something
    // the data the options need to show what they do
    float32_t gapped[SAMPLES];                               // a line with two holes in it: non-finite samples
    float32_t gapped_joined[SAMPLES], gapped_area[SAMPLES];  // the same holes, drawn joined, above and below it
    float32_t sparse_high[9];                                // the sparse series again, for a second area beside it
    float32_t temperature_low[BARS], temperature_high[BARS]; // floating bars: each day's range
    float32_t temperature[SAMPLES], rainfall[SAMPLES];       // two quantities with two units, on two axes
    float32_t requests[SAMPLES];                             // from thousands to a million: what SI ticks are for
    float32_t centred[60];                                   // a trend that crosses zero, for a sparkline's baseline
    float32_t many_shares[10];                               // more slices than a pie shows; the tail is folded
    float32_t change[9 * 12];                                // a grid of changes around zero, for the diverging ramp
    float32_t growth[SAMPLES];                               // a scatter's color channel around zero
    float32_t legend_series[10][48];                         // ten series: a legend longer than its room
    float32_t mesh_x[60], mesh_y[60], mesh_z[60];            // an icosahedron, three corners a face
    float32_t signed_field[8 * 8];                           // a bar field around zero
};

// A deterministic generator: a page that read the clock or a real random source could not be a
// golden image. The same rule calendar_options_t::today exists for.
static uint32_t _next(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

static float32_t _unit(uint32_t *state)
{
    return (float32_t)(_next(state) % 10000u) / 10000.0f;
}

static void _fill(data_t *data)
{
    uint32_t state = 12345u;
    int64_t start = 0;
    if (!date_time_to_epoch({.year = 2026, .month = 1, .day = 1}, &start))
    {
        return; // no instant for the date: no series (a date int64 nanoseconds cannot hold - this one always has one)
    }
    float32_t walk = 40.0f;
    for (uint32_t index = 0; index < SAMPLES; index++)
    {
        float32_t t = (float32_t)index / (float32_t)(SAMPLES - 1);
        data->x[index] = t * 12.0f;
        data->sine[index] = sinf(t * 6.2831853f) * 30.0f + 50.0f;
        data->noisy[index] = data->sine[index] * 0.6f + _unit(&state) * 22.0f + 10.0f;
        walk += (_unit(&state) - 0.48f) * 6.0f;
        data->drift[index] = walk;
        data->scatter_x[index] = _unit(&state) * 12.0f;
        data->scatter_y[index] = data->scatter_x[index] * 4.0f + _unit(&state) * 40.0f;
        data->scatter_size[index] = _unit(&state);
        data->times[index] = start + (int64_t)index * 6ll * 3600ll * 1000000000ll; // six-hourly for sixty days
        data->series_over_time[index] = 100.0f + sinf(t * 9.0f) * 25.0f + _unit(&state) * 8.0f;
    }
    for (uint32_t index = 0; index < BARS; index++)
    {
        data->bar_values[index] = 20.0f + _unit(&state) * 60.0f;
        data->bar_second[index] = 10.0f + _unit(&state) * 40.0f;
    }
    float32_t price = 100.0f;
    for (uint32_t index = 0; index < 64; index++)
    {
        float32_t open_price = price;
        float32_t move = (_unit(&state) - 0.47f) * 9.0f;
        price += move;
        data->open[index] = open_price;
        data->close[index] = price;
        data->high[index] = (open_price > price ? open_price : price) + _unit(&state) * 3.0f;
        data->low[index] = (open_price < price ? open_price : price) - _unit(&state) * 3.0f;
    }
    for (uint32_t index = 0; index < 9 * 12; index++)
    {
        uint32_t row = index / 12;
        uint32_t column = index % 12;
        data->heat[index] = sinf((float32_t)column * 0.5f) * 30.0f + cosf((float32_t)row * 0.7f) * 20.0f + 50.0f + _unit(&state) * 10.0f;
    }
    for (uint32_t index = 0; index < 6; index++)
    {
        data->tasks[index].start = (float32_t)index * 1.6f + _unit(&state) * 1.2f;
        data->tasks[index].length = 2.0f + _unit(&state) * 4.0f;
        data->tasks[index].color = index % 3;
        data->shares[index] = 5.0f + _unit(&state) * 40.0f;
    }
    // a bell-ish sample for the histogram and the box, from the sum of four uniforms
    for (uint32_t index = 0; index < 120; index++)
    {
        data->spread[index] = (_unit(&state) + _unit(&state) + _unit(&state) + _unit(&state)) * 25.0f;
    }
    // z = f(x, y) over a lattice: a ripple, which is the surface whose ridges show a wrong
    // drawing order at once
    for (uint32_t row = 0; row < 41; row++)
    {
        for (uint32_t column = 0; column < 41; column++)
        {
            float32_t x = ((float32_t)column - 20.0f) * 0.28f;
            float32_t y = ((float32_t)row - 20.0f) * 0.28f;
            float32_t r = sqrtf(x * x + y * y) + 0.0001f;
            data->surface[row * 41 + column] = sinf(r * 2.2f) / r * 2.4f;
        }
    }
    for (uint32_t index = 0; index < 400; index++)
    {
        float32_t t = (float32_t)index / 400.0f;
        data->cloud_x[index] = _unit(&state) * 10.0f;
        data->cloud_y[index] = _unit(&state) * 10.0f;
        data->cloud_z[index] = sinf(t * 12.0f) * 3.0f + _unit(&state) * 4.0f;
        data->cloud_size[index] = _unit(&state);
    }
    for (uint32_t index = 0; index < 64; index++)
    {
        uint32_t row = index / 8;
        uint32_t column = index % 8;
        data->field[index] = 2.0f + sinf((float32_t)column * 0.8f) * 2.0f + cosf((float32_t)row * 0.6f) * 1.6f + _unit(&state);
    }
    for (uint32_t index = 0; index < 9; index++)
    {
        data->sparse_x[index] = (float32_t)index * 1.5f;
        data->sparse_y[index] = 30.0f + _unit(&state) * 45.0f;
    }
    for (uint32_t index = 0; index < 60; index++)
    {
        // five decades, so the log ladder's thinned minors are in the picture
        data->decade_x[index] = (float32_t)index * 0.2f;
        data->decades[index] = powf(10.0f, 0.2f + (float32_t)index * 0.075f) * (0.7f + _unit(&state) * 0.6f);
    }
    for (uint32_t index = 0; index < SAMPLES; index++)
    {
        float32_t spread = 6.0f + sinf((float32_t)index * 0.05f) * 3.0f;
        data->band_low[index] = data->sine[index] - spread;
        data->band_high[index] = data->sine[index] + spread;
    }
    for (uint32_t index = 0; index < BARS; index++)
    {
        data->error_low[index] = 3.0f + _unit(&state) * 6.0f;
        data->error_high[index] = 3.0f + _unit(&state) * 6.0f;
        data->stack_a[index] = 10.0f + _unit(&state) * 20.0f;
        data->stack_b[index] = 8.0f + _unit(&state) * 16.0f;
        data->stack_c[index] = 6.0f + _unit(&state) * 12.0f;
    }
    // four distributions with different shapes: one tight, one wide, one skewed, one bimodal -
    // which is the case a box plot cannot show and a violin exists for
    for (uint32_t group = 0; group < 4; group++)
    {
        for (uint32_t index = 0; index < 90; index++)
        {
            float32_t bell = (_unit(&state) + _unit(&state) + _unit(&state)) / 3.0f;
            float32_t value = 0.0f;
            if (group == 0)
            {
                value = 45.0f + (bell - 0.5f) * 24.0f;
            }
            else if (group == 1)
            {
                value = 50.0f + (bell - 0.5f) * 70.0f;
            }
            else if (group == 2)
            {
                value = 30.0f + bell * bell * 70.0f;
            }
            else
            {
                value = (index % 2 ? 28.0f : 72.0f) + (bell - 0.5f) * 20.0f;
            }
            data->violin[group][index] = value;
        }
    }
    for (uint32_t index = 0; index < 200; index++)
    {
        float32_t t = (float32_t)index / 199.0f * 6.2831853f * 3.0f;
        data->helix_x[index] = cosf(t) * 4.0f;
        data->helix_y[index] = sinf(t) * 4.0f;
        data->helix_z[index] = (float32_t)index / 199.0f * 8.0f;
    }
    // ---- the options' data ----
    for (uint32_t index = 0; index < SAMPLES; index++)
    {
        float32_t t = (float32_t)index / (float32_t)(SAMPLES - 1);
        // two holes: a non-finite sample means "no value", and a line is broken there unless it
        // is told to join the ends
        bool hole = (index >= 60 && index < 78) || (index >= 150 && index < 162);
        data->gapped[index] = hole ? NAN : data->sine[index];
        data->gapped_joined[index] = hole ? NAN : data->sine[index] + 40.0f;
        data->gapped_area[index] = hole ? NAN : data->sine[index] * 0.4f;
        data->temperature[index] = 12.0f + sinf(t * 6.2831853f) * 8.0f + _unit(&state) * 1.5f;
        data->rainfall[index] = 2.0f + (1.0f + cosf(t * 9.0f)) * 6.0f + _unit(&state) * 3.0f;
        data->requests[index] = 4000.0f + t * t * 920000.0f + _unit(&state) * 30000.0f;
        data->growth[index] = data->scatter_y[index] - data->scatter_x[index] * 4.0f - 20.0f;
    }
    for (uint32_t index = 0; index < BARS; index++)
    {
        data->temperature_low[index] = 4.0f + _unit(&state) * 8.0f;
        data->temperature_high[index] = data->temperature_low[index] + 5.0f + _unit(&state) * 9.0f;
    }
    for (uint32_t index = 0; index < 60; index++)
    {
        data->centred[index] = sinf((float32_t)index * 0.31f) * 9.0f + (_unit(&state) - 0.5f) * 6.0f - 1.5f;
    }
    for (uint32_t index = 0; index < 10; index++)
    {
        data->many_shares[index] = 30.0f / (float32_t)(index + 1) + _unit(&state) * 4.0f;
    }
    for (uint32_t index = 0; index < 9; index++)
    {
        data->sparse_high[index] = data->sparse_y[index] + 40.0f;
    }
    for (uint32_t index = 0; index < 9 * 12; index++)
    {
        data->change[index] = data->heat[index] - 55.0f;
    }
    for (uint32_t series = 0; series < 10; series++)
    {
        for (uint32_t index = 0; index < 48; index++)
        {
            data->legend_series[series][index] = 10.0f + (float32_t)series * 6.0f + sinf((float32_t)index * 0.25f + (float32_t)series * 0.6f) * 4.0f;
        }
    }
    for (uint32_t index = 0; index < 64; index++)
    {
        data->signed_field[index] = data->field[index] - 3.0f;
        data->field_thousands[index] = data->field[index] * 1500.0f;
    }
    // An icosahedron: twelve corners on three golden rectangles, twenty faces. A supplied mesh is
    // sorted by centroid, which is exact for a convex solid - nothing in it passes through anything.
    const float32_t golden = 1.618034f;
    const float32_t corners[12][3] = {{-1, golden, 0}, {1, golden, 0}, {-1, -golden, 0}, {1, -golden, 0}, {0, -1, golden}, {0, 1, golden}, {0, -1, -golden}, {0, 1, -golden}, {golden, 0, -1}, {golden, 0, 1}, {-golden, 0, -1}, {-golden, 0, 1}};
    const uint32_t faces[20][3] = {{0, 11, 5}, {0, 5, 1}, {0, 1, 7}, {0, 7, 10}, {0, 10, 11}, {1, 5, 9}, {5, 11, 4}, {11, 10, 2}, {10, 7, 6}, {7, 1, 8}, {3, 9, 4}, {3, 4, 2}, {3, 2, 6}, {3, 6, 8}, {3, 8, 9}, {4, 9, 5}, {2, 4, 11}, {6, 2, 10}, {8, 6, 7}, {9, 8, 1}};
    for (uint32_t face = 0; face < 20; face++)
    {
        for (uint32_t corner = 0; corner < 3; corner++)
        {
            const float32_t *at = corners[faces[face][corner]];
            data->mesh_x[face * 3 + corner] = at[0];
            data->mesh_y[face * 3 + corner] = at[1];
            data->mesh_z[face * 3 + corner] = at[2];
        }
    }
}

// The callback door: one task a sample, read whole - its row is its `y` and its interval `low` to
// `high`, the end being the start plus the length.
static bool _task_sample(void *user_data, uint32_t index, ui::chart_sample_t *out)
{
    const task_t &task = ((const task_t *)user_data)[index];
    out->y = (float64_t)index;
    out->low = task.start;
    out->high = task.start + task.length;
    out->color = (float64_t)task.color;
    return true;
}

// ---- a mark pyco base does not ship, written with what pyco_base.h exposes ----------------------
// This is the proof that a chart can be extended from outside, and it is deliberately a **violin plot**: it needs
// a kernel density estimate (statistics, which pyco base does not have and will not add), a mirrored
// filled outline, the chart's own band and value scales, a legend entry and the theme's palette.
// It uses exactly two things the thirteen shipped marks do not have to reach for - `chart_custom`
// for the draw phase and `ui::add_ribbon` for the fill - and comes out themed, inspectable and
// hit-tested like the rest.
constexpr uint32_t VIOLIN_GROUPS = 4;
constexpr uint32_t VIOLIN_SAMPLES = 90;
constexpr uint32_t VIOLIN_STEPS = 48; // density samples down the value axis

struct violin_t
{
    const float32_t (*groups)[VIOLIN_SAMPLES];
    uint32_t group_count;
    const char **names;
};

// A Gaussian kernel density estimate, with Silverman's rule for the bandwidth. Twenty lines, and
// they belong to the app rather than to pyco base: what a distribution means is not the library's.
static float32_t _density(const float32_t *samples, uint32_t count, float32_t at, float32_t bandwidth)
{
    float32_t sum = 0.0f;
    for (uint32_t index = 0; index < count; index++)
    {
        float32_t z = (at - samples[index]) / bandwidth;
        sum += expf(-0.5f * z * z);
    }
    return sum / ((float32_t)count * bandwidth * 2.5066283f); // sqrt(2 pi)
}

static float32_t _bandwidth(const float32_t *samples, uint32_t count)
{
    float32_t mean = 0.0f;
    for (uint32_t index = 0; index < count; index++)
    {
        mean += samples[index];
    }
    mean /= (float32_t)count;
    float32_t variance = 0.0f;
    for (uint32_t index = 0; index < count; index++)
    {
        float32_t delta = samples[index] - mean;
        variance += delta * delta;
    }
    float32_t deviation = sqrtf(variance / (float32_t)(count > 1 ? count - 1 : 1));
    return 1.06f * deviation * powf((float32_t)count, -0.2f) + 0.0001f; // Silverman
}

static void _draw_violins(void *user_data, ui::builder_t frame, ui::chart_t *chart, ui::render_buffer_t buffer)
{
    const violin_t *violin = (const violin_t *)user_data;
    // Inside the callback the fit and the ticks are settled, so the scales are resolved and the
    // plot is placed. This is the whole of what the draw phase gives an app's own mark.
    for (uint32_t group = 0; group < violin->group_count; group++)
    {
        float32_t band = 0.0f;
        float32_t left = ui::scale_band_position(chart->x, group, &band);
        float32_t centre = left + band * 0.5f;
        float32_t bandwidth = _bandwidth(violin->groups[group], VIOLIN_SAMPLES);
        float32_t peak = 0.0f;
        float32_t density[VIOLIN_STEPS];
        for (uint32_t step = 0; step < VIOLIN_STEPS; step++)
        {
            float64_t value = chart->y.domain_minimum + (chart->y.domain_maximum - chart->y.domain_minimum) * ((float64_t)step / (VIOLIN_STEPS - 1));
            density[step] = _density(violin->groups[group], VIOLIN_SAMPLES, (float32_t)value, bandwidth);
            peak = density[step] > peak ? density[step] : peak;
        }
        if (peak <= 0.0f)
        {
            continue;
        }
        color_t color = ui::chart_series_color(ui::context(frame), group);
        color_t fill = color;
        fill.a *= 0.4f;
        // The outline is not convex, so the fill is a **ribbon** - its right edge over its left, a
        // quad a step with the sides two steps share drawn hard, so the translucent fill has no
        // seam at any step. A convex quad per step through add_convex feathers every side of every
        // one, which is a hairline at each step on the gpu, and this example drew exactly that.
        vector2_t edges[2][VIOLIN_STEPS];
        for (uint32_t step = 0; step < VIOLIN_STEPS; step++)
        {
            float64_t value = chart->y.domain_minimum + (chart->y.domain_maximum - chart->y.domain_minimum) * ((float64_t)step / (VIOLIN_STEPS - 1));
            float32_t half = density[step] / peak * band * 0.45f;
            float32_t y = ui::scale_project(chart->y, value);
            edges[0][step] = {centre - half, y};
            edges[1][step] = {centre + half, y};
        }
        ui::add_ribbon(buffer, edges[1], edges[0], VIOLIN_STEPS, ui::solid(fill));
        // and its two edges, as a stroke each
        for (uint32_t side = 0; side < 2; side++)
        {
            ui::add_stroke(buffer, edges[side], VIOLIN_STEPS, {.width = ui::points(1.25f), .paint = ui::solid(color)});
        }
    }
}

// One chart_t per panel: it is the caller's struct and it carries the view a gesture left, so two
// panels sharing one would share a pan. The names are the panel titles, lower-cased.
struct page_state_t
{
    ui::chart_t lines, steps, area_stacked, area_range;
    ui::chart_t bars_grouped, bars_stacked, bars_horizontal, bars_depth;
    ui::chart_t scatter_size, scatter_color, time_axis, log_axis;
    ui::chart_t histogram, cumulative, candles, ohlc;
    ui::chart_t box, gantt, heatmap, pie;
    ui::chart_t errors, references, violin;
    ui::chart3_t surface, wireframe, cloud, field;
    // the panels that draw the options nothing else drew
    ui::chart_t gaps, widths, area_steps, area_normalized;
    ui::chart_t bars_normalized, bars_floating;
    ui::chart_t scatter_diverging, two_axes, ticks, fitted, zone, long_legend;
    ui::chart_t histogram_bins, histogram_width, box_whiskers, heatmap_diverging;
    ui::chart_t pie_options, errors_horizontal, held, formatted;
    ui::chart3_t perspective, flat, mesh, mesh_edges;
};

// The page is a **scroll container** of rows, two panels to a row. Every mark the library ships is
// on it, and where a mark has a variation worth seeing side by side - grouped against stacked bars,
// a size channel against a color one - both are there, because a chart that is one option
// different from another is exactly what a reader wants to compare.
constexpr float32_t PANEL_HEIGHT = 250.0f;
constexpr float32_t PANEL_GAP = 10.0f;

static void _begin_row(ui::builder_t frame, const char *id)
{
    ui::begin_box(frame, {.id = id,
                          .direction = ui::direction_t::row,
                          .width = ui::grow(),
                          .height = ui::fixed(PANEL_HEIGHT),
                          .gap = ui::points(PANEL_GAP)});
}

static void _begin_panel(ui::builder_t frame, const char *id)
{
    const ui::theme_t &tokens = ui::theme(frame);
    ui::begin_box(frame, {.id = id,
                          .direction = ui::direction_t::column,
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .padding = ui::edges(10.0f, 8.0f),
                          .style = {.fill = ui::solid(tokens.background_raised),
                                    .border = ui::solid(tokens.border),
                                    .border_width = ui::pixels(1),
                                    .corner_radius = ui::corners(tokens.corner_radius)}});
}

static void _heading(ui::builder_t frame, const char *text)
{
    ui::heading(frame, text);
}

// A paragraph, wrapped at the width it is given. A text leaf is `fit` and unwrapped by default, so a
// sentence is as wide as it is long - the sparkline panel's ran past its panel, and with it the
// page (the gallery's `_prose` is the same fix).
static void _prose(ui::builder_t frame, const char *text)
{
    ui::text_muted(frame, text, {.wrap = pyco::text::wrap_t::word, .width = ui::grow()});
}

// A calendar axis written in German, which is what `tick_options_t::names` is for: the ladder's
// patterns stay the ladder's, and only the words change.
static const date_time_names_t GERMAN_NAMES = {
    .months = {"Januar", "Februar", "M\xc3\xa4rz", "April", "Mai", "Juni", "Juli", "August", "September", "Oktober", "November", "Dezember"},
    .months_short = {"Jan", "Feb", "M\xc3\xa4r", "Apr", "Mai", "Jun", "Jul", "Aug", "Sep", "Okt", "Nov", "Dez"},
    .weekdays = {"Sonntag", "Montag", "Dienstag", "Mittwoch", "Donnerstag", "Freitag", "Samstag"},
    .weekdays_short = {"So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"},
    .weekdays_narrow = {"S", "M", "D", "M", "D", "F", "S"},
    .am = "vorm.",
    .pm = "nachm.",
};

// An app's own text for a tooltip row (`chart_options_t::format`): the day's full name and the
// value with what it counts - which the band axis's short name and the bare number cannot say.
// Null for anything else takes the library's row.
static const char *_format_day(void *user_data, const ui::chart_point_t &point, uint32_t series, allocator_t *scratch)
{
    PYCO_UNUSED(series);
    const char *const *names = (const char *const *)user_data;
    if (point.index >= BARS)
    {
        return nullptr;
    }
    return string_format(scratch, "%s: %.0f orders", names[point.index], point.y);
}

static void _draw_page(ui::builder_t frame, page_state_t *state, const data_t *data, const char *page, float32_t scroll, float32_t probe)
{
    // One probe drives every chart on the page, which is exactly the synchronised crosshair a
    // dashboard wants: hover one panel and every other shows its own value at the same x.
    ui::chart_probe_t at = probe >= 0.0f ? ui::chart_probe_t{.set = true, .x = (float64_t)probe} : ui::chart_probe_t{};
    const ui::theme_t &tokens = ui::theme(frame);
    bool all = strcmp(page, "all") == 0;
    bool plane = all || strcmp(page, "plane") == 0;
    bool space = all || strcmp(page, "space") == 0;

    static const char *WEEKDAY_NAMES[BARS] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};
    static const char *SHARE_NAMES[6] = {"Core", "Text", "Graphics", "Audio", "Jobs", "Docs"};
    static const char *VIOLIN_NAMES[VIOLIN_GROUPS] = {"tight", "wide", "skewed", "bimodal"};
    static const char *BOX_NAMES[2] = {"plain", "notched"};

    ui::series_t sine = {.x = ui::channel(data->x), .y = ui::channel(data->sine), .count = SAMPLES, .ordered = true};
    ui::series_t noisy = {.x = ui::channel(data->x), .y = ui::channel(data->noisy), .count = SAMPLES, .ordered = true};
    ui::series_t drift = {.x = ui::channel(data->x), .y = ui::channel(data->drift), .count = SAMPLES, .ordered = true};
    ui::series_t band = {.x = ui::channel(data->x),
                         .y = ui::channel(data->sine),
                         .low = ui::channel(data->band_low),
                         .high = ui::channel(data->band_high),
                         .count = SAMPLES,
                         .ordered = true};
    ui::series_t bars = {.y = ui::channel(data->bar_values), .count = BARS};
    ui::series_t bars_second = {.y = ui::channel(data->bar_second), .count = BARS};
    ui::series_t stack_a = {.y = ui::channel(data->stack_a), .count = BARS};
    ui::series_t stack_b = {.y = ui::channel(data->stack_b), .count = BARS};
    ui::series_t stack_c = {.y = ui::channel(data->stack_c), .count = BARS};
    ui::series_t errors = {.y = ui::channel(data->bar_values),
                           .low = ui::channel(data->error_low),
                           .high = ui::channel(data->error_high),
                           .count = BARS};
    // the **same** third quantity on both channels, since the pair of panels is there to compare
    // the two mappings of one number rather than two different numbers
    ui::series_t cloud = {.x = ui::channel(data->scatter_x),
                          .y = ui::channel(data->scatter_y),
                          .size = ui::channel(data->scatter_size),
                          .color = ui::channel(data->scatter_size),
                          .count = SAMPLES};
    ui::series_t over_time = {.x = ui::channel(data->times), .y = ui::channel(data->series_over_time), .count = SAMPLES, .ordered = true};
    ui::series_t decades = {.x = ui::channel(data->decade_x), .y = ui::channel(data->decades), .count = 60, .ordered = true};
    ui::series_t spread = {.y = ui::channel(data->spread), .count = 120};
    ui::series_t candles = {.y = ui::channel(data->close),
                            .low = ui::channel(data->low),
                            .high = ui::channel(data->high),
                            .open = ui::channel(data->open),
                            .count = 64};
    ui::series_t heat = {.y = ui::channel(data->heat), .count = 9 * 12};
    ui::series_t tasks = {.count = 6, .sample = _task_sample, .user_data = (void *)data->tasks}; // read, never written
    ui::series_t shares = {.y = ui::channel(data->shares), .count = 6};
    ui::series_t surface = {.y = ui::channel(data->surface), .count = 41 * 41};
    ui::series_t point_cloud = {.x = ui::channel(data->cloud_x),
                                .y = ui::channel(data->cloud_y),
                                .high = ui::channel(data->cloud_z),
                                .size = ui::channel(data->cloud_size),
                                .count = 400};
    ui::series_t helix = {.x = ui::channel(data->helix_x), .y = ui::channel(data->helix_y), .high = ui::channel(data->helix_z), .count = 200};
    ui::series_t field_thousands = {.y = ui::channel(data->field_thousands), .count = 64};
    ui::series_t gapped = {.x = ui::channel(data->x), .y = ui::channel(data->gapped), .count = SAMPLES, .ordered = true};
    ui::series_t gapped_joined = {.x = ui::channel(data->x), .y = ui::channel(data->gapped_joined), .count = SAMPLES, .ordered = true};
    ui::series_t gapped_area = {.x = ui::channel(data->x), .y = ui::channel(data->gapped_area), .count = SAMPLES, .ordered = true};
    ui::series_t sparse_low = {.x = ui::channel(data->sparse_x), .y = ui::channel(data->sparse_y), .count = 9, .ordered = true};
    ui::series_t sparse_high = {.x = ui::channel(data->sparse_x), .y = ui::channel(data->sparse_high), .count = 9, .ordered = true};
    ui::series_t temperature_range = {.low = ui::channel(data->temperature_low), .high = ui::channel(data->temperature_high), .count = BARS};
    ui::series_t temperature = {.x = ui::channel(data->x), .y = ui::channel(data->temperature), .count = SAMPLES, .ordered = true};
    ui::series_t rainfall = {.x = ui::channel(data->x), .y = ui::channel(data->rainfall), .count = SAMPLES, .ordered = true};
    ui::series_t requests = {.x = ui::channel(data->x), .y = ui::channel(data->requests), .count = SAMPLES, .ordered = true};
    ui::series_t growth = {.x = ui::channel(data->scatter_x), .y = ui::channel(data->scatter_y), .color = ui::channel(data->growth), .count = SAMPLES};
    ui::series_t change = {.y = ui::channel(data->change), .count = 9 * 12};
    ui::series_t many_shares = {.y = ui::channel(data->many_shares), .count = 10};
    ui::series_t signed_field = {.y = ui::channel(data->signed_field), .count = 64};
    ui::series_t mesh = {.x = ui::channel(data->mesh_x), .y = ui::channel(data->mesh_y), .count = 60};
    // the probe on a calendar axis is an instant: the page's --probe read as days into the series
    int64_t epoch_start = data->times[0];
    const int64_t DAY = 24ll * 3600ll * 1000000000ll;
    ui::chart_probe_t at_time = at.set ? ui::chart_probe_t{.set = true, .nanoseconds = epoch_start + (int64_t)(at.x * (float64_t)DAY)} : ui::chart_probe_t{};
    static const char *DAY_NAMES[BARS] = {"Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday", "Sunday"};
    static const char *MANY_NAMES[10] = {"Core", "Text", "Graphics", "Audio", "Jobs", "Docs", "Shaders", "SVG", "Nodes", "Tools"};
    static const char *WHISKER_NAMES[2] = {"crosses", "none"};
    static const char *TASK_NAMES[6] = {"Design", "Prototype", "Review", "Build", "Test", "Ship"};

    static violin_t violin = {};
    violin.groups = data->violin;
    violin.group_count = VIOLIN_GROUPS;
    violin.names = VIOLIN_NAMES;

    // The id is taken **before** the box is opened: `id` folds the *current* scope, so asking for
    // it from inside the box names an element one level deeper that nobody declares - and a
    // while_declared write under an id no element carries is simply swept, silently.
    uint64_t page_id = ui::id(frame, "page");

    // the scroll container: the page is taller than the window and says so
    ui::begin_box(frame, {.id = "page",
                          .direction = ui::direction_t::column,
                          .width = ui::grow(),
                          .height = ui::grow(),
                          .gap = ui::points(PANEL_GAP),
                          .padding = ui::edges(12.0f, 12.0f),
                          .style = {.fill = ui::solid(tokens.background)},
                          .overflow = ui::overflow_t::scroll_y,
                          .scrollbars = true});
    if (scroll > 0.0f)
    {
        // A headless run has no wheel, so a screenshot of anything below the fold has to be asked
        // for - the same staging every other example does for a layer it cannot open by hand. The
        // solve clamps it, so a value past the end settles at the last screenful rather than
        // showing nothing.
        ui::set_scroll_offset(frame, page_id, {0.0, (float64_t)scroll});
    }

    if (plane)
    {
        _heading(frame, "Lines and areas");
        _begin_row(frame, "row lines");
        _begin_panel(frame, "p lines");
        ui::begin_chart(frame, &state->lines,
                        {.title = "Three series, with a reference line",
                         .x = {.label = "hours", .grid = true},
                         .y = {.grid = true, .minor_grid = true},
                         .legend = {.side = ui::side_t::right},
                         .crosshair = true,
                         .readout = true, // this one panel also shows where the cursor is on each axis
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "lines"}});
        ui::chart_line(frame, &state->lines, sine, {.style = {.label = "sine"}});
        ui::chart_line(frame, &state->lines, noisy, {.style = {.label = "noisy"}});
        ui::chart_line(frame, &state->lines, drift, {.style = {.label = "drift"}, .markers = true});
        ui::chart_reference(frame, &state->lines, {.text = "target", .horizontal = true, .value = 62.0});
        ui::end_chart(frame, &state->lines);
        ui::end_box(frame);
        _begin_panel(frame, "p steps");
        ui::begin_chart(frame, &state->steps,
                        {.title = "Step, smooth and dashed",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.side = ui::side_t::right},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "steps"}});
        ui::chart_line(frame, &state->steps, sine, {.style = {.label = "step"}, .step = ui::step_mode_t::after});
        // a **sparse** series, because a monotone cubic through 240 dense points is
        // indistinguishable from the polyline through them - the curve only says anything where
        // the samples are far enough apart to have something between them
        ui::series_t sparse = {.x = ui::channel(data->sparse_x), .y = ui::channel(data->sparse_y), .count = 9, .ordered = true};
        ui::chart_line(frame, &state->steps, sparse, {.style = {.label = "smooth"}, .smooth = true, .markers = true});
        ui::chart_line(frame, &state->steps, noisy, {.style = {.label = "dashed"}, .dashed = true});
        ui::end_chart(frame, &state->steps);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row areas");
        _begin_panel(frame, "p stacked");
        ui::begin_chart(frame, &state->area_stacked,
                        {.title = "Stacked areas",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.side = ui::side_t::right},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "stacked"}});
        ui::chart_area(frame, &state->area_stacked, sine, {.style = {.label = "one"}, .stacked = true});
        ui::chart_area(frame, &state->area_stacked, noisy, {.style = {.label = "two"}, .stacked = true});
        ui::chart_area(frame, &state->area_stacked, drift, {.style = {.label = "three"}, .stacked = true});
        ui::end_chart(frame, &state->area_stacked);
        ui::end_box(frame);
        _begin_panel(frame, "p band");
        ui::begin_chart(frame, &state->area_range,
                        {.title = "A range band around a line",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "band"}});
        ui::chart_area(frame, &state->area_range, band, {.style = {.label = "spread"}, .range = true, .width = 0.0f});
        ui::chart_line(frame, &state->area_range, sine, {.style = {.label = "mean"}});
        ui::end_chart(frame, &state->area_range);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row gaps");
        _begin_panel(frame, "p gaps");
        ui::begin_chart(frame, &state->gaps,
                        {.title = "Gaps",
                         .subtitle = "two holes: broken, joined across them, and an area joined at 0.4",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.side = ui::side_t::right},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "gaps"}});
        ui::chart_area(frame, &state->gaps, gapped_area, {.style = {.label = "area"}, .connect_gaps = true, .fill_opacity = 0.4f});
        ui::chart_line(frame, &state->gaps, gapped, {.style = {.label = "broken"}});
        ui::chart_line(frame, &state->gaps, gapped_joined, {.style = {.label = "joined"}, .connect_gaps = true});
        ui::end_chart(frame, &state->gaps);
        ui::end_box(frame);
        _begin_panel(frame, "p widths");
        ui::begin_chart(frame, &state->widths,
                        {.title = "Width, markers and opacity",
                         .subtitle = "a line 3 points wide with square markers at 7, and one at 40 % opacity",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.side = ui::side_t::right},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "widths"}});
        ui::chart_line(frame, &state->widths, noisy, {.style = {.label = "faded", .opacity = 0.4f}});
        ui::chart_line(frame, &state->widths, sparse_low,
                       {.style = {.label = "wide"}, .width = 3.0f, .markers = true, .shape = ui::marker_shape_t::square, .marker_size = 7.0f});
        ui::end_chart(frame, &state->widths);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row area options");
        _begin_panel(frame, "p area steps");
        ui::begin_chart(frame, &state->area_steps,
                        {.title = "Areas stepped and smoothed",
                         .subtitle = "nine samples: a step after each, and a monotone curve through them",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.side = ui::side_t::right},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "area steps"}});
        ui::chart_area(frame, &state->area_steps, sparse_low, {.style = {.label = "stepped"}, .step = ui::step_mode_t::after});
        ui::chart_area(frame, &state->area_steps, sparse_high, {.style = {.label = "smooth"}, .smooth = true});
        ui::end_chart(frame, &state->area_steps);
        ui::end_box(frame);
        _begin_panel(frame, "p area normalized");
        ui::begin_chart(frame, &state->area_normalized,
                        {.title = "Areas normalized",
                         .subtitle = "the stacked areas above, each a share of the whole",
                         .x = {.grid = true},
                         .y = {.unit = "%", .grid = true},
                         .legend = {.side = ui::side_t::right},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "area normalized"}});
        ui::chart_area(frame, &state->area_normalized, sine, {.style = {.label = "one"}, .normalized = true});
        ui::chart_area(frame, &state->area_normalized, noisy, {.style = {.label = "two"}, .normalized = true});
        ui::chart_area(frame, &state->area_normalized, drift, {.style = {.label = "three"}, .normalized = true});
        ui::end_chart(frame, &state->area_normalized);
        ui::end_box(frame);
        ui::end_box(frame);

        _heading(frame, "Bars");
        _begin_row(frame, "row bars a");
        _begin_panel(frame, "p grouped");
        ui::begin_chart(frame, &state->bars_grouped,
                        {.title = "Grouped",
                         .x = {.kind = ui::scale_kind_t::band, .names = WEEKDAY_NAMES, .name_count = BARS},
                         .y = {.grid = true},
                         .legend = {.side = ui::side_t::above},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "grouped"}});
        ui::chart_bar(frame, &state->bars_grouped, bars, {.style = {.label = "this week"}, .grouped = true, .corner_radius = ui::points(3.0f)});
        ui::chart_bar(frame, &state->bars_grouped, bars_second, {.style = {.label = "last week"}, .grouped = true, .corner_radius = ui::points(3.0f)});
        ui::end_chart(frame, &state->bars_grouped);
        ui::end_box(frame);
        _begin_panel(frame, "p stackedbars");
        ui::begin_chart(frame, &state->bars_stacked,
                        {.title = "Stacked",
                         .x = {.kind = ui::scale_kind_t::band, .names = WEEKDAY_NAMES, .name_count = BARS},
                         .y = {.grid = true},
                         .legend = {.side = ui::side_t::above},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "stackedbars"}});
        ui::chart_bar(frame, &state->bars_stacked, stack_a, {.style = {.label = "a"}, .stacked = true});
        ui::chart_bar(frame, &state->bars_stacked, stack_b, {.style = {.label = "b"}, .stacked = true});
        ui::chart_bar(frame, &state->bars_stacked, stack_c, {.style = {.label = "c"}, .stacked = true});
        ui::end_chart(frame, &state->bars_stacked);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row bars b");
        _begin_panel(frame, "p horizontal");
        ui::begin_chart(frame, &state->bars_horizontal,
                        {.title = "Horizontal",
                         .x = {.grid = true},
                         .y = {.kind = ui::scale_kind_t::band, .names = WEEKDAY_NAMES, .name_count = BARS},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "horizontal"}});
        ui::chart_bar(frame, &state->bars_horizontal, bars, {.style = {.label = "value"}, .horizontal = true, .corner_radius = ui::points(3.0f)});
        ui::end_chart(frame, &state->bars_horizontal);
        ui::end_box(frame);
        _begin_panel(frame, "p depth");
        ui::begin_chart(frame, &state->bars_depth,
                        {.title = "Extruded - the measurement is the front face",
                         .x = {.kind = ui::scale_kind_t::band, .names = WEEKDAY_NAMES, .name_count = BARS},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "depth"}});
        ui::chart_bar(frame, &state->bars_depth, bars, {.style = {.label = "value"}, .depth = 8.0f});
        ui::end_chart(frame, &state->bars_depth);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row bars c");
        _begin_panel(frame, "p bars normalized");
        ui::begin_chart(frame, &state->bars_normalized,
                        {.title = "Normalized",
                         .subtitle = "the stacked bars above, each a share of its day",
                         .x = {.kind = ui::scale_kind_t::band, .names = WEEKDAY_NAMES, .name_count = BARS},
                         .y = {.unit = "%", .grid = true},
                         .legend = {.side = ui::side_t::above},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "bars normalized"}});
        ui::chart_bar(frame, &state->bars_normalized, stack_a, {.style = {.label = "a"}, .normalized = true});
        ui::chart_bar(frame, &state->bars_normalized, stack_b, {.style = {.label = "b"}, .normalized = true});
        ui::chart_bar(frame, &state->bars_normalized, stack_c, {.style = {.label = "c"}, .normalized = true});
        ui::end_chart(frame, &state->bars_normalized);
        ui::end_box(frame);
        _begin_panel(frame, "p bars floating");
        ui::begin_chart(frame, &state->bars_floating,
                        {.title = "Floating, and narrower",
                         .subtitle = "each day's low to its high, at 0.4 of the band",
                         .x = {.kind = ui::scale_kind_t::band, .names = WEEKDAY_NAMES, .name_count = BARS},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "bars floating"}});
        ui::chart_bar(frame, &state->bars_floating, temperature_range, {.style = {.label = "range"}, .floating = true, .width = 0.4f, .corner_radius = ui::points(3.0f)});
        ui::end_chart(frame, &state->bars_floating);
        ui::end_box(frame);
        ui::end_box(frame);

        _heading(frame, "Scatter, and the axis kinds");
        _begin_row(frame, "row scatter");
        _begin_panel(frame, "p bubbles");
        ui::begin_chart(frame, &state->scatter_size,
                        {.title = "A size channel - mapping area, never radius",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .pick = ui::chart_pick_t::nearest,
                         .interactions = ui::CHART_INTERACTIVE,
                         .crosshair = true,
                         .probe = at,
                         .box = {.id = "bubbles"}});
        // the channel is *named*: only the caller knows the area is a weight, and a tooltip row
        // reading "size" would describe the mapping rather than the quantity
        ui::chart_scatter(frame, &state->scatter_size, cloud,
                          {.size_channel = true, .minimum_size = 4.0f, .maximum_size = 18.0f, .size_label = "weight"});
        ui::end_chart(frame, &state->scatter_size);
        ui::end_box(frame);
        _begin_panel(frame, "p colors");
        ui::begin_chart(frame, &state->scatter_color,
                        {.title = "A color channel, with marker shapes",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "colors"}});
        ui::chart_scatter(frame, &state->scatter_color, cloud,
                          {.shape = ui::marker_shape_t::diamond, .color_channel = true, .color_label = "weight"});
        ui::end_chart(frame, &state->scatter_color);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row axes");
        _begin_panel(frame, "p time");
        ui::begin_chart(frame, &state->time_axis,
                        {.title = "A calendar axis",
                         .x = {.kind = ui::scale_kind_t::time, .grid = true},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .interactions = ui::CHART_INTERACTIVE,
                         .crosshair = true,
                         .probe = at,
                         .box = {.id = "time"}});
        ui::chart_area(frame, &state->time_axis, over_time, {.style = {.label = "value"}});
        ui::chart_line(frame, &state->time_axis, over_time, {.style = {.label = "value"}});
        ui::end_chart(frame, &state->time_axis);
        ui::end_box(frame);
        _begin_panel(frame, "p log");
        ui::begin_chart(frame, &state->log_axis,
                        {.title = "A logarithmic axis, over five decades",
                         .x = {.grid = true},
                         .y = {.kind = ui::scale_kind_t::logarithmic, .grid = true, .minor_grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "log"}});
        ui::chart_line(frame, &state->log_axis, decades, {.style = {.label = "growth"}, .markers = true});
        ui::end_chart(frame, &state->log_axis);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row scatter options");
        _begin_panel(frame, "p scatter diverging");
        ui::begin_chart(frame, &state->scatter_diverging,
                        {.title = "A diverging color channel",
                         .subtitle = "growth around zero, held to -40..40; markers 7 points with an outline",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .pick = ui::chart_pick_t::nearest,
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "scatter diverging"}});
        ui::chart_scatter(frame, &state->scatter_diverging, growth,
                          {.style = {.label = "orders"},
                           .size = 7.0f,
                           .color_channel = true,
                           .diverging = true,
                           .color_minimum = -40.0,
                           .color_maximum = 40.0,
                           .color_label = "growth",
                           .outline = 1.0f});
        ui::end_chart(frame, &state->scatter_diverging);
        ui::end_box(frame);
        _begin_panel(frame, "p two axes");
        ui::begin_chart(frame, &state->two_axes,
                        {.title = "Two axes, with units",
                         .subtitle = "temperature to one decimal on the left, rain on a second axis on the right",
                         .x = {.label = "hours", .grid = true},
                         .y = {.label = "temperature", .unit = "\xc2\xb0"
                                                               "C",
                               .decimals = 1,
                               .grid = true},
                         .y2 = {.label = "rain", .unit = "mm"},
                         .legend = {.side = ui::side_t::above},
                         .crosshair = true,
                         .tooltip = ui::chart_tooltip_t::shared,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "two axes"}});
        ui::chart_area(frame, &state->two_axes, rainfall, {.style = {.label = "rain", .secondary = true}, .fill_opacity = 0.2f});
        ui::chart_line(frame, &state->two_axes, temperature, {.style = {.label = "temperature"}});
        ui::end_chart(frame, &state->two_axes);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row tick options");
        _begin_panel(frame, "p ticks");
        ui::begin_chart(frame, &state->ticks,
                        {.title = "Ticks asked for",
                         .subtitle = "four majors folded to k and M; x 90 points apart with four minors and both ends",
                         .x = {.minor_grid = true, .ticks = {.minimum_spacing = 90.0f, .minor_per_major = 4, .include_ends = true}},
                         .y = {.grid = true, .ticks = {.target = 4, .si = true}},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "ticks"}});
        ui::chart_line(frame, &state->ticks, requests, {.style = {.label = "requests"}});
        ui::end_chart(frame, &state->ticks);
        ui::end_box(frame);
        _begin_panel(frame, "p fitted");
        ui::begin_chart(frame, &state->fitted,
                        {.title = "Fitted from zero, not rounded, reversed",
                         .subtitle = "y holds 0 and ends where the data ends; x runs right to left",
                         .x = {.reversed = true, .grid = true},
                         .y = {.zero = true, .no_nice = true, .grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "fitted"}});
        ui::chart_line(frame, &state->fitted, drift, {.style = {.label = "drift"}});
        ui::end_chart(frame, &state->fitted);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row calendar options");
        _begin_panel(frame, "p zone");
        // Two weeks of the sixty days, written for Tokyo in German, with a maintenance window marked
        // as a band of instants - which is what time_value and time_to are, where value and to are
        // numbers on a value axis.
        ui::begin_chart(frame, &state->zone,
                        {.title = "Two weeks, in another zone and another language",
                         .subtitle = "days 10 to 24 at UTC+9, labelled 'ddd D.' in German, a window marked between two instants",
                         .x = {.kind = ui::scale_kind_t::time,
                               .time_minimum = epoch_start + 10 * DAY,
                               .time_maximum = epoch_start + 24 * DAY,
                               .time_offset = 9 * 3600,
                               .grid = true,
                               .ticks = {.format = "ddd D.", .names = &GERMAN_NAMES}},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at_time,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "zone"}});
        ui::chart_reference(frame, &state->zone, {.text = "Wartung", .band = true, .time_value = epoch_start + 15 * DAY, .time_to = epoch_start + 17 * DAY});
        ui::chart_line(frame, &state->zone, over_time, {.style = {.label = "value"}});
        ui::end_chart(frame, &state->zone);
        ui::end_box(frame);
        _begin_panel(frame, "p long legend");
        ui::begin_chart(frame, &state->long_legend,
                        {.title = "A legend longer than its room",
                         .subtitle = "ten series, the legend centred, held to 110 points and scrolling, not clickable",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.side = ui::side_t::right, .alignment = ui::alignment_t::center, .no_interaction = true, .maximum_extent = 110.0f},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "long legend"}});
        static const char *LEGEND_NAMES[10] = {"alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta", "iota", "kappa"};
        for (uint32_t series = 0; series < 10; series++)
        {
            ui::series_t line = {.y = ui::channel(data->legend_series[series]), .count = 48};
            ui::chart_line(frame, &state->long_legend, line, {.style = {.label = LEGEND_NAMES[series]}});
        }
        ui::end_chart(frame, &state->long_legend);
        ui::end_box(frame);
        ui::end_box(frame);

        _heading(frame, "Distributions");
        _begin_row(frame, "row distributions");
        _begin_panel(frame, "p histogram");
        ui::begin_chart(frame, &state->histogram,
                        {.title = "Histogram, with a reference band",
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "histogram"}});
        // the band **first**: draw order is declaration order, and an annotation belongs under the
        // data it annotates rather than washed over it
        ui::chart_reference(frame, &state->histogram, {.text = "1 sd", .band = true, .value = 35.0, .to = 65.0});
        ui::chart_histogram(frame, &state->histogram, spread, {});
        ui::end_chart(frame, &state->histogram);
        ui::end_box(frame);
        _begin_panel(frame, "p cumulative");
        ui::begin_chart(frame, &state->cumulative,
                        {.title = "The same, cumulative - an ECDF",
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "cumulative"}});
        ui::chart_histogram(frame, &state->cumulative, spread, {.cumulative = true});
        ui::end_chart(frame, &state->cumulative);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row violin");
        _begin_panel(frame, "p box");
        // The same samples twice, plain and notched: the notch is the median's 95 % interval, and an
        // option nobody draws is an option nobody sees drawn wrong - which is how this one's left
        // side went unfilled.
        ui::begin_chart(frame, &state->box,
                        {.title = "Box plot, plain and notched",
                         .x = {.kind = ui::scale_kind_t::band, .names = BOX_NAMES, .name_count = 2},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "box"}});
        ui::chart_box(frame, &state->box, spread, {});
        ui::chart_box(frame, &state->box, spread, {.notched = true});
        ui::end_chart(frame, &state->box);
        ui::end_box(frame);
        _begin_panel(frame, "p violin");
        ui::begin_chart(frame, &state->violin,
                        {.title = "Violin - a mark the library does not ship",
                         .subtitle = "its legend entry in the color the custom mark asked for",
                         .x = {.kind = ui::scale_kind_t::band, .names = VIOLIN_NAMES, .name_count = VIOLIN_GROUPS},
                         .y = {.minimum = 0.0, .maximum = 100.0, .grid = true},
                         .legend = {.side = ui::side_t::above},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "violin"}});
        ui::chart_custom(frame, &state->violin, _draw_violins, &violin,
                         {.label = "distributions", .color = tokens.text_muted, .has_extent = true, .x_minimum = 0.0, .x_maximum = (float64_t)(VIOLIN_GROUPS - 1), .y_minimum = 0.0, .y_maximum = 100.0});
        ui::end_chart(frame, &state->violin);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row histogram options");
        _begin_panel(frame, "p histogram bins");
        ui::begin_chart(frame, &state->histogram_bins,
                        {.title = "Twelve bins over 0 to 120, as a density",
                         .subtitle = "the bins asked for over a range asked for, the area summing to one",
                         .y = {.grid = true},
                         .legend = {.side = ui::side_t::above},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "histogram bins"}});
        ui::chart_histogram(frame, &state->histogram_bins, spread,
                            {.style = {.label = "spread", .color = ui::chart_series_color(ui::context(frame), 2)}, .bins = 12, .minimum = 0.0, .maximum = 120.0, .density = true});
        ui::end_chart(frame, &state->histogram_bins);
        ui::end_box(frame);
        _begin_panel(frame, "p histogram width");
        ui::begin_chart(frame, &state->histogram_width,
                        {.title = "Bins five wide",
                         .subtitle = "a bin width rather than a count",
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "histogram width"}});
        ui::chart_histogram(frame, &state->histogram_width, spread, {.bin_width = 5.0});
        ui::end_chart(frame, &state->histogram_width);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row box options");
        _begin_panel(frame, "p box whiskers");
        ui::begin_chart(frame, &state->box_whiskers,
                        {.title = "Whiskers at half the IQR",
                         .subtitle = "narrow boxes: the points past the whiskers as crosses, and hidden",
                         .x = {.kind = ui::scale_kind_t::band, .names = WHISKER_NAMES, .name_count = 2},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "box whiskers"}});
        ui::chart_box(frame, &state->box_whiskers, spread, {.style = {.label = "crosses"}, .width = 0.3f, .whisker_factor = 0.5f, .outlier_shape = ui::marker_shape_t::cross});
        ui::chart_box(frame, &state->box_whiskers, spread, {.style = {.label = "none"}, .width = 0.3f, .whisker_factor = 0.5f, .no_outliers = true});
        ui::end_chart(frame, &state->box_whiskers);
        ui::end_box(frame);
        _begin_panel(frame, "p heatmap diverging");
        ui::begin_chart(frame, &state->heatmap_diverging,
                        {.title = "A heatmap diverging around zero",
                         .subtitle = "held to -50..50, every cell's value written in it",
                         .x = {.hidden = true},
                         .y = {.hidden = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "heatmap diverging"}});
        ui::chart_heatmap(frame, &state->heatmap_diverging, change,
                          {.style = {.label = "change"}, .columns = 12, .rows = 9, .diverging = true, .minimum = -50.0, .maximum = 50.0, .gap = 1.0f, .colorbar = true, .values = true});
        ui::end_chart(frame, &state->heatmap_diverging);
        ui::end_box(frame);
        ui::end_box(frame);

        _heading(frame, "Finance, schedules and grids");
        _begin_row(frame, "row finance");
        _begin_panel(frame, "p candles");
        ui::begin_chart(frame, &state->candles,
                        {.title = "Candlestick",
                         .subtitle = "hollow up candles in colors of its own, half a band wide",
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "candles"}});
        ui::chart_candlestick(frame, &state->candles, candles,
                              {.style = {.label = "price"}, .up = {0.25f, 0.75f, 0.55f, 1.0f}, .down = {0.95f, 0.45f, 0.35f, 1.0f}, .width = 0.5f, .hollow_up = true});
        ui::end_chart(frame, &state->candles);
        ui::end_box(frame);
        _begin_panel(frame, "p ohlc");
        ui::begin_chart(frame, &state->ohlc,
                        {.title = "The same as OHLC bars", .y = {.grid = true}, .legend = {.hidden = true}, .crosshair = true, .probe = at, .interactions = ui::CHART_INTERACTIVE, .box = {.id = "ohlc"}});
        ui::chart_candlestick(frame, &state->ohlc, candles, {.bars = true});
        ui::end_chart(frame, &state->ohlc);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row grids");
        _begin_panel(frame, "p heatmap");
        ui::begin_chart(frame, &state->heatmap,
                        {.title = "Heatmap, with its colorbar",
                         .x = {.hidden = true},
                         .y = {.hidden = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "heatmap"}});
        ui::chart_heatmap(frame, &state->heatmap, heat, {.columns = 12, .rows = 9, .gap = 1.0f, .colorbar = true});
        ui::end_chart(frame, &state->heatmap);
        ui::end_box(frame);
        _begin_panel(frame, "p gantt");
        ui::begin_chart(frame, &state->gantt,
                        {.title = "Gantt",
                         .subtitle = "tasks through a callback - bars 0.4 of a row, color channel, rows read down",
                         .x = {.grid = true},
                         .y = {.kind = ui::scale_kind_t::band, .reversed = true, .names = TASK_NAMES, .name_count = 6},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "gantt"}});
        ui::chart_gantt(frame, &state->gantt, tasks, {.style = {.label = "tasks"}, .height = 0.4f, .corner_radius = ui::points(3.0f), .color_channel = true});
        ui::end_chart(frame, &state->gantt);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row parts");
        _begin_panel(frame, "p pie");
        ui::begin_chart(frame, &state->pie,
                        {.title = "Donut", .x = {.hidden = true}, .y = {.hidden = true}, .legend = {.hidden = true}, .crosshair = true, .probe = at, .interactions = ui::CHART_INTERACTIVE, .box = {.id = "pie"}});
        ui::chart_pie(frame, &state->pie, shares, {.hole = 0.55f, .names = SHARE_NAMES, .name_count = 6});
        ui::end_chart(frame, &state->pie);
        ui::end_box(frame);
        _begin_panel(frame, "p errors");
        ui::begin_chart(frame, &state->errors,
                        {.title = "Error bars over bars",
                         .x = {.kind = ui::scale_kind_t::band, .names = WEEKDAY_NAMES, .name_count = BARS},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "errors"}});
        ui::chart_bar(frame, &state->errors, bars, {.style = {.label = "value"}});
        ui::chart_error_bars(frame, &state->errors, errors, {.relative = true});
        ui::end_chart(frame, &state->errors);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row parts b");
        _begin_panel(frame, "p pie options");
        ui::begin_chart(frame, &state->pie_options,
                        {.title = "A pie with its shares written",
                         .subtitle = "from three o'clock, in the given order, padded, the tail past six folded",
                         .x = {.hidden = true},
                         .y = {.hidden = true},
                         .legend = {.side = ui::side_t::right},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "pie options"}});
        ui::chart_pie(frame, &state->pie_options, many_shares,
                      {.style = {.label = "share"},
                       .start_angle = 90.0f,
                       .no_sort = true,
                       .maximum_slices = 6,
                       .other_label = "the rest",
                       .pad_angle = 2.0f,
                       .labels = true,
                       .names = MANY_NAMES,
                       .name_count = 10});
        ui::end_chart(frame, &state->pie_options);
        ui::end_box(frame);
        _begin_panel(frame, "p errors horizontal");
        ui::begin_chart(frame, &state->errors_horizontal,
                        {.title = "Error bars over horizontal bars",
                         .subtitle = "the error on x, caps 10 points across and 2 thick, in a color of their own",
                         .x = {.grid = true},
                         .y = {.kind = ui::scale_kind_t::band, .names = WEEKDAY_NAMES, .name_count = BARS},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "errors horizontal"}});
        ui::chart_bar(frame, &state->errors_horizontal, bars, {.style = {.label = "value"}, .horizontal = true});
        ui::chart_error_bars(frame, &state->errors_horizontal, errors,
                             {.style = {.label = "error", .color = tokens.text}, .width = 10.0f, .thickness = 2.0f, .horizontal = true, .relative = true});
        ui::end_chart(frame, &state->errors_horizontal);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row references");
        _begin_panel(frame, "p references");
        ui::begin_chart(frame, &state->references,
                        {.title = "Reference lines and a band",
                         .subtitle = "the ceiling solid, two points wide, in a color of its own; review dashed",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "references"}});
        ui::chart_reference(frame, &state->references, {.text = "budget", .band = true, .horizontal = true, .value = 45.0, .to = 70.0});
        ui::chart_line(frame, &state->references, drift, {.style = {.label = "actual"}});
        ui::chart_reference(frame, &state->references,
                            {.style = {.color = ui::chart_series_color(ui::context(frame), 3)}, .text = "ceiling", .horizontal = true, .value = 68.0, .solid = true, .width = 2.0f});
        ui::chart_reference(frame, &state->references, {.text = "review", .value = 6.0, .dashed = true});
        ui::end_chart(frame, &state->references);
        ui::end_box(frame);
        _begin_panel(frame, "p sparks");
        _prose(frame, "Sparklines: no axes, no legend, no gestures - one call, sized by the box it is given. The first is 2.5 points wide, "
                      "the second has its baseline at zero, the third is held to 0 to 120.");
        static const char *SPARK_LABELS[4] = {"requests", "change", "errors", "queue"};
        for (uint32_t index = 0; index < 4; index++)
        {
            // a label beside each, which is how a sparkline is actually read: it is a trend in a
            // row of a table, not a chart of its own
            ui::begin_box(frame, {.id = "spark row",
                                  .key = index,
                                  .direction = ui::direction_t::row,
                                  .width = ui::grow(),
                                  .height = ui::fixed(26.0f),
                                  .gap = ui::points(8.0f),
                                  .align_y = ui::alignment_t::center});
            ui::text_muted(frame, SPARK_LABELS[index], {.width = ui::fixed(64.0f)});
            // the second one crosses zero, which is what its baseline is drawn at; the third is held
            // to 0..120, so it sits low in its row rather than filling it
            ui::series_t trend = {.y = ui::channel(index == 1 ? data->centred : data->noisy + index * 50), .count = 60};
            ui::chart_sparkline(frame, trend,
                                {.color = ui::chart_series_color(ui::context(frame), index),
                                 .width = index == 0 ? 2.5f : 0.0f,
                                 .area = index % 2 == 0,
                                 .markers = true,
                                 .baseline = index == 1,
                                 .minimum = 0.0, // with the maximum below it is the third one's range; both {} is a fit
                                 .maximum = index == 2 ? 120.0 : 0.0,
                                 .box = {.id = "spark", .key = index, .width = ui::grow(), .height = ui::fixed(22.0f)}});
            ui::end_box(frame);
        }
        ui::end_box(frame);
        ui::end_box(frame);

        _heading(frame, "The frame's own options");
        _begin_row(frame, "row frame options");
        _begin_panel(frame, "p held");
        ui::begin_chart(frame, &state->held,
                        {.title = "Held to a square, in a frame of its own",
                         .subtitle = "the plot kept at an aspect of 1 inside the room it is given",
                         .x = {.grid = true},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .pick = ui::chart_pick_t::nearest,
                         .crosshair = true,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .aspect = 1.0f,
                         .style = {.fill = ui::solid(tokens.background), .border = ui::solid(tokens.accent), .border_width = ui::pixels(1), .corner_radius = ui::corners(6.0f)},
                         .box = {.id = "held", .padding = ui::edges(10.0f)}});
        ui::chart_scatter(frame, &state->held, cloud, {.style = {.label = "orders"}});
        ui::end_chart(frame, &state->held);
        ui::end_box(frame);
        _begin_panel(frame, "p formatted");
        ui::begin_chart(frame, &state->formatted,
                        {.title = "Tooltip rows the app writes",
                         .subtitle = "the picked bar alone, its row the day's full name and what it counts",
                         .x = {.kind = ui::scale_kind_t::band, .names = WEEKDAY_NAMES, .name_count = BARS},
                         .y = {.grid = true},
                         .legend = {.hidden = true},
                         .crosshair = true,
                         .tooltip = ui::chart_tooltip_t::point,
                         .format = _format_day,
                         .format_user_data = (void *)DAY_NAMES,
                         .probe = at,
                         .interactions = ui::CHART_INTERACTIVE,
                         .box = {.id = "formatted"}});
        ui::chart_bar(frame, &state->formatted, bars, {.style = {.label = "orders"}});
        ui::end_chart(frame, &state->formatted);
        ui::end_box(frame);
        ui::end_box(frame);
    }

    if (space)
    {
        _heading(frame, "In space - projected on the CPU, so it needs no device");
        _begin_row(frame, "row space a");
        _begin_panel(frame, "p surface");
        ui::begin_chart3(frame, &state->surface,
                         {.title = "Surface, its rows unlabelled",
                          .y = {.hidden = true},
                          .camera = {.azimuth = 0.7f, .elevation = 0.45f, .distance = 2.6f},
                          .box = true,
                          .grid_walls = true,
                          .axis_labels = true,
                          .interactions = ui::CHART3_INTERACTIVE,
                          .box_options = {.id = "surface"}});
        ui::chart3_surface(frame, &state->surface, surface, {.columns = 41, .rows = 41, .color_channel = true});
        ui::end_chart3(frame, &state->surface);
        ui::end_box(frame);
        _begin_panel(frame, "p wireframe");
        ui::begin_chart3(frame, &state->wireframe,
                         {.title = "The same, wireframe, from the opposite side",
                          .camera = {.azimuth = 0.7f + 3.14159f, .elevation = 0.5f, .distance = 2.6f},
                          .box = true,
                          .interactions = ui::CHART3_INTERACTIVE,
                          .box_options = {.id = "wireframe"}});
        ui::chart3_surface(frame, &state->wireframe, surface, {.columns = 41, .rows = 41, .wireframe = true, .color_channel = true});
        ui::end_chart3(frame, &state->wireframe);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row space b");
        _begin_panel(frame, "p cloud");
        ui::begin_chart3(frame, &state->cloud,
                         {.title = "A point cloud and a path",
                          .camera = {.azimuth = -0.6f, .elevation = 0.35f, .distance = 2.6f},
                          .box = true,
                          .interactions = ui::CHART3_INTERACTIVE,
                          .box_options = {.id = "cloud"}});
        ui::chart3_scatter(frame, &state->cloud, point_cloud,
                           {.style = {.label = "cloud"},
                            .shape = ui::marker_shape_t::square,
                            .size = 4.0f,
                            .size_channel = true,
                            .color_channel = true,
                            .diverging = true,
                            .minimum_size = 2.0f,
                            .maximum_size = 9.0f});
        ui::chart3_line(frame, &state->cloud, helix, {.style = {.color = ui::chart_series_color(ui::context(frame), 1)}, .width = 2.0f, .markers = true});
        ui::end_chart3(frame, &state->cloud);
        ui::end_box(frame);
        _begin_panel(frame, "p field");
        ui::begin_chart3(frame, &state->field,
                         {.title = "A bar field in thousands, held to 0..9000, folded, four ticks",
                          .z = {.minimum = 0.0, .maximum = 9000.0, .ticks = 4, .si = true},
                          .camera = {.azimuth = 0.9f, .elevation = 0.55f, .distance = 2.6f},
                          .box = true,
                          .grid_walls = true,
                          .axis_labels = true,
                          .interactions = ui::CHART3_INTERACTIVE,
                          .box_options = {.id = "field"}});
        ui::chart3_bar(frame, &state->field, field_thousands, {.columns = 8, .rows = 8, .color_channel = true});
        ui::end_chart3(frame, &state->field);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row space c");
        _begin_panel(frame, "p perspective");
        // Perspective is the one camera that makes equal heights unequal, which is why it is not the
        // default - shown here on a surface's edges, where nothing is being compared by height. The
        // target is off the scene's middle across the line of sight, so the box sits left of the
        // plot's centre: one along the line of sight only moves the eye nearer, which a reader
        // cannot tell from a zoom.
        ui::begin_chart3(frame, &state->perspective,
                         {.title = "Perspective, rolled, off centre, edges alone, diverging",
                          .camera = {.azimuth = 0.9f,
                                     .elevation = 0.5f,
                                     .distance = 2.4f,
                                     .target = {-0.25f, 0.0f, 0.25f},
                                     .perspective = true,
                                     .field_of_view = 0.75f,
                                     .roll = 0.18f},
                          .box = true,
                          .interactions = ui::CHART3_INTERACTIVE,
                          .box_options = {.id = "perspective"}});
        ui::chart3_surface(frame, &state->perspective, surface, {.style = {.label = "ripple"}, .columns = 41, .rows = 41, .no_fill = true, .color_channel = true, .diverging = true});
        ui::end_chart3(frame, &state->perspective);
        ui::end_box(frame);
        _begin_panel(frame, "p flat");
        ui::begin_chart3(frame, &state->flat,
                         {.title = "Flat, with named axes, a legend and a frame",
                          .x = {.label = "column"},
                          .y = {.label = "row"},
                          .z = {.label = "height", .unit = "m", .decimals = 1},
                          .camera = {.azimuth = 0.9f, .elevation = 0.55f, .distance = 2.6f},
                          .box = true,
                          .grid_walls = true,
                          .axis_labels = true,
                          .no_shading = true,
                          .interactions = ui::CHART3_INTERACTIVE,
                          .legend = {.side = ui::side_t::right},
                          .style = {.fill = ui::solid(tokens.background), .border = ui::solid(tokens.accent), .border_width = ui::pixels(1), .corner_radius = ui::corners(6.0f)},
                          .box_options = {.id = "flat", .padding = ui::edges(10.0f)}});
        ui::chart3_bar(frame, &state->flat, signed_field, {.style = {.label = "around zero"}, .columns = 8, .rows = 8, .width = 0.5f, .color_channel = true, .diverging = true});
        ui::end_chart3(frame, &state->flat);
        ui::end_box(frame);
        ui::end_box(frame);

        _begin_row(frame, "row space d");
        _begin_panel(frame, "p mesh");
        ui::begin_chart3(frame, &state->mesh,
                         {.title = "A supplied mesh - an icosahedron, its edges over its faces",
                          .camera = {.azimuth = 0.5f, .elevation = 0.4f, .distance = 2.6f},
                          .box = true,
                          .interactions = ui::CHART3_INTERACTIVE,
                          .box_options = {.id = "mesh"}});
        ui::chart3_mesh(frame, &state->mesh, mesh, {.style = {.label = "icosahedron"}, .z_channel = ui::channel(data->mesh_z), .wireframe = true});
        ui::end_chart3(frame, &state->mesh);
        ui::end_box(frame);
        _begin_panel(frame, "p mesh edges");
        ui::begin_chart3(frame, &state->mesh_edges,
                         {.title = "The same mesh, its edges alone",
                          .camera = {.azimuth = 0.5f, .elevation = 0.4f, .distance = 2.6f},
                          .box = true,
                          .interactions = ui::CHART3_INTERACTIVE,
                          .box_options = {.id = "mesh edges"}});
        ui::chart3_mesh(frame, &state->mesh_edges, mesh, {.style = {.label = "icosahedron"}, .z_channel = ui::channel(data->mesh_z), .no_fill = true});
        ui::end_chart3(frame, &state->mesh_edges);
        ui::end_box(frame);
        ui::end_box(frame);
    }

    ui::end_box(frame);
}

// --rest: the program left alone, which is the check that a tool at rest asks for nothing.
// Its window is hidden and every level held to sixty a second, so its frames come whatever
// it asks; `application::rest_judge` says when it is at rest - a frame with nothing for the
// app, and nothing asked within REST_WINDOW by its context or by the loop, a time further off a
// deadline - and still asking after REST_WINDOW it says what asked and what it was showing, and
// exits 1. Which ui asker asked is the inspector's Timing pane's to say (--inspect, on a shown window).

struct rest_walk_t
{
    bool active;
    bool failed;
    application::rest_t state; // the state judged: one, the program left alone
};

// One frame of the walk, after the frame was drawn: at rest, still asking past the window, or
// neither yet. `showing` is the tool's own word for what it has on screen.
static void _rest_step(rest_walk_t *rest, ui::context_t panel, const char *showing)
{
    if (!rest->active)
    {
        return;
    }
    application::rest_verdict_t verdict = application::rest_judge(&rest->state, ui::next_frame(panel));
    if (verdict == application::rest_verdict_t::waiting)
    {
        return;
    }
    const char *said = application::rest_describe(rest->state, allocator_temporary());
    if (verdict == application::rest_verdict_t::at_rest)
    {
        printf("charts --rest: at rest, %.3f s - %s\n", rest->state.held, said);
    }
    else
    {
        printf("charts --rest: NOT AT REST - still asking after %.1f s: %s, showing %s; --inspect says who asks\n", rest->state.held, said, showing);
        rest->failed = true;
    }
    rest->active = false;
    application::request_quit();
}

// What the frame reads: the frame is a function `run` calls, so what was `main`'s is a struct's.
struct app_t
{
    application::window_t window;
#if !defined(PYCO_NO_GRAPHICS)
    graphics::context_t gpu;
#endif
    ui::context_t panel;
    data_t *data;
    page_state_t *state;
    const char *page;
    float32_t scroll;
    float32_t probe;
    bool benchmark;
    const char *screenshot_path;
    uint64_t screenshot_frame;
    uint64_t close_after;
    float64_t worst, total; // the benchmark's
    uint64_t measured;
    rest_walk_t rest;
};

static void _frame(void *user_data)
{
    app_t *app = (app_t *)user_data;
    ui::context_t panel = app->panel;
    float64_t began = now();
    ui::builder_t frame = ui::begin(panel);
    _draw_page(frame, app->state, app->data, app->page, app->scroll, app->probe);
    ui::end(frame);
    float64_t elapsed = now() - began;
    if (app->benchmark && application::frame_index() > 8)
    {
        app->total += elapsed;
        app->worst = elapsed > app->worst ? elapsed : app->worst;
        app->measured++;
    }

    bool take_screenshot = app->screenshot_path && application::frame_index() == app->screenshot_frame;
    // **A benchmark presents nothing.** What it times is the declaration, the solve and the
    // emission - begin to end, above - and it runs on the software backend, where presenting
    // is rasterising the whole page on the CPU: thirty times the figure it prints, counted
    // nowhere, into a window nobody is shown. A `begin` with no present before it is sound:
    // it gives back the text frame the last one took before it takes its own.
    if (!app->benchmark)
    {
#if !defined(PYCO_NO_GRAPHICS)
        if (ui::backend(panel) == ui::backend_t::gpu)
        {
            graphics::commands_t commands = graphics::begin_frame(app->gpu);
            if (!handle_is_valid(commands.handle))
            {
                return;
            }
            if (graphics::begin_window(commands, app->window))
            {
                graphics::pass_description_t pass = {};
                pass.color_targets[0].clear = color(0.0f, 0.0f, 0.0f);
                graphics::begin_pass(commands, pass);
                graphics::end_pass(commands);
                ui::render(panel, commands);
                if (take_screenshot)
                {
                    graphics::screenshot(app->gpu, app->screenshot_path);
                }
                graphics::end_window(commands);
            }
            graphics::end_frame(commands);
        }
        else
#endif
        {
            if (take_screenshot)
            {
                ui::screenshot(panel, app->screenshot_path);
            }
            ui::present(panel, color(0.0f, 0.0f, 0.0f));
        }
    }
    if (app->screenshot_path && application::frame_index() > app->screenshot_frame)
    {
        application::request_quit();
    }
    if (app->close_after && application::frame_index() >= app->close_after)
    {
        application::request_quit();
    }
    if (app->benchmark && app->measured >= app->screenshot_frame)
    {
        application::request_quit();
    }
    _rest_step(&app->rest, panel, app->rest.active ? string_format(allocator_temporary(), "the page \"%s\" scrolled %.0f points", app->page, (float64_t)app->scroll) : "");
}

int main(int argument_count, char **arguments)
{
    static const char *theme_names[] = {"default", "dark", "light", "one_dark", "tiniri_dark", "tiniri_light"};
    bool rest = false;
    bool software = false;
    bool inspect = false;
    bool track_memory = false;
    bool benchmark = false;
    const char *screenshot_path = nullptr;
    const char *page = "all";
    float32_t scroll = 0.0f;
    float32_t probe = -1.0f;
    uint64_t screenshot_frame = 8;
    uint64_t close_after = 0;
    int32_t width = 1100;
    int32_t height = 760;
    ui::theme_preset_t theme = ui::theme_preset_t::default_theme;
    for (int argument_index = 1; argument_index < argument_count; argument_index++)
    {
        const char *argument = arguments[argument_index];
        bool has_value = argument_index + 1 < argument_count;
        if (strcmp(argument, "--software") == 0)
        {
            software = true;
        }
        else if (strcmp(argument, "--inspect") == 0)
        {
            inspect = true;
        }
        else if (strcmp(argument, "--track-memory") == 0)
        {
            track_memory = true;
        }
        else if (strcmp(argument, "--benchmark") == 0)
        {
            benchmark = true;
            software = true;
        }
        else if (strcmp(argument, "--rest") == 0)
        {
            rest = true;
        }
        else if (strcmp(argument, "--probe") == 0 && has_value)
        {
            probe = (float32_t)atof(arguments[++argument_index]);
        }
        else if (strcmp(argument, "--scroll") == 0 && has_value)
        {
            scroll = (float32_t)atof(arguments[++argument_index]);
        }
        else if (strcmp(argument, "--page") == 0 && has_value)
        {
            page = arguments[++argument_index];
        }
        else if (strcmp(argument, "--screenshot") == 0 && has_value)
        {
            screenshot_path = arguments[++argument_index];
        }
        else if (strcmp(argument, "--frames") == 0 && has_value)
        {
            screenshot_frame = (uint64_t)atoi(arguments[++argument_index]);
        }
        else if (strcmp(argument, "--close-after") == 0 && has_value)
        {
            close_after = (uint64_t)atoi(arguments[++argument_index]);
        }
        else if (strcmp(argument, "--width") == 0 && has_value)
        {
            width = atoi(arguments[++argument_index]);
        }
        else if (strcmp(argument, "--height") == 0 && has_value)
        {
            height = atoi(arguments[++argument_index]);
        }
        else if (strcmp(argument, "--theme") == 0 && has_value)
        {
            const char *name = arguments[++argument_index];
            for (uint32_t index = 0; index < PYCO_COUNT_OF(theme_names); index++)
            {
                if (strcmp(name, theme_names[index]) == 0)
                {
                    theme = (ui::theme_preset_t)index;
                }
            }
        }
    }

    static data_t data;
    _fill(&data);
    static page_state_t state;

    tracking_allocator_t tracking = {};
    allocator_t tracked = {};
    if (track_memory)
    {
        tracking_init(&tracking, {});
        tracked = tracking_allocator(&tracking);
        tracking_set_scope(&tracking, "charts");
    }
    allocator_t *allocator = track_memory ? &tracked : nullptr;

    if (!application::init({.no_gamepads = true})) // a tool takes no gamepad (decision 8)
    {
        log_error("%s", error());
        return 1;
    }
    // A benchmark run is headless: its window is made hidden, so nothing on the screen changes
    // for the run, and nothing is presented into it (below).
    application::window_t window = application::make_window({.title = "pyco base - charts", .width = width, .height = height, .hidden = benchmark || rest});
    if (!application::is_valid(window))
    {
        log_error("%s", error());
        return 1;
    }
#if defined(PYCO_NO_GRAPHICS)
    PYCO_UNUSED(software); // the software backend is the only one in this build
    ui::context_t panel = ui::create({.allocator = allocator, .window = window, .theme = theme});
#else
    graphics::context_t gpu = {};
    if (!software)
    {
        gpu = graphics::create({.allocator = allocator});
        if (!graphics::is_valid(gpu) || !graphics::claim(gpu, window, {}))
        {
            log_error("%s", error());
            return 1;
        }
    }
    ui::context_t panel = ui::create({.allocator = allocator, .graphics = gpu, .window = window, .theme = theme});
#endif
    if (!ui::is_valid(panel))
    {
        log_error("%s", error());
        return 1;
    }
    ui::show_inspector(panel, inspect);

    static app_t app = {};
    app.window = window;
#if !defined(PYCO_NO_GRAPHICS)
    app.gpu = gpu;
#endif
    app.panel = panel;
    app.data = &data;
    app.state = &state;
    app.page = page;
    app.scroll = scroll;
    app.probe = probe;
    app.benchmark = benchmark;
    app.screenshot_path = screenshot_path;
    app.screenshot_frame = screenshot_frame;
    app.close_after = close_after;
    app.rest.active = rest;
    // At rest until there is a reason to draw, at every level. A run that counts
    // frames states none of its own and runs continuously (decision 9); --rest holds every level
    // to sixty a second, so its frames come whatever the program asks and its clock moves.
    if (rest)
    {
        application::set_pacing({.foreground = application::pacing_capped(60.0f), .background = application::pacing_capped(60.0f), .unseen = application::pacing_capped(60.0f)});
        application::rest_begin(&app.rest.state);
    }
    else if (!screenshot_path && !close_after && !benchmark)
    {
        application::set_pacing({.foreground = application::pacing_on_demand(), .background = application::pacing_on_demand(), .unseen = application::pacing_on_demand()});
    }
    application::run(_frame, &app);

    if (benchmark && app.measured)
    {
        log_info("charts benchmark: page \"%s\", %llu frame(s): mean %.3f ms, worst %.3f ms", page, (unsigned long long)app.measured,
                 app.total / (float64_t)app.measured * 1000.0, app.worst * 1000.0);
    }

    ui::destroy(panel);
#if !defined(PYCO_NO_GRAPHICS)
    if (graphics::is_valid(gpu))
    {
        graphics::destroy(gpu);
    }
#endif
    application::destroy(window);
    application::shutdown();
    if (track_memory)
    {
        tracking_stats_t stats = tracking_stats(&tracking);
        tracking_report(&tracking, stats.live_count ? log_level_t::error : log_level_t::info);
        int exit_code = stats.live_count || stats.canary_failures || app.rest.failed ? 1 : 0;
        tracking_free(&tracking);
        return exit_code;
    }
    return app.rest.failed ? 1 : 0;
}
