#pragma once
// pyco_svg.h - the SVG front end for pyco base shapes (libpyco-svg.a).
//
// Parses a strict subset of SVG into a shapes::figure_t: paths with per-path paint, in the
// source's own viewBox units, ready to rasterise at any size. This is the library
// pyco-svgc bakes icon headers with, and the one to link if an app loads .svg files at
// run time. A baked header needs neither - it is already path data.
//
// The subset is deliberate. Anything outside it is a hard error naming a line and column,
// in the same spirit as the shader language: an SVG feature that is quietly ignored is one
// that quietly changes what you see.
//
//   elements    svg, g, path, rect, circle, ellipse, line, polyline, polygon.
//               title, desc and metadata are skipped - they draw nothing. Every other
//               element (defs, use, text, image, clipPath, mask, filter, gradients, ...)
//               is an error, because ignoring it would change the picture.
//   attributes  d, x, y, width, height, rx, ry, cx, cy, r, x1, y1, x2, y2, points,
//               viewBox, preserveAspectRatio (the default only), transform, style, and the
//               presentation attributes fill, stroke, fill-rule, stroke-width,
//               stroke-linecap, stroke-linejoin, stroke-miterlimit, opacity, fill-opacity,
//               stroke-opacity. id and class are accepted and ignored; xmlns and anything
//               in a namespace pyco does not know are ignored.
//   colors     none, currentColor, #rgb, #rgba, #rrggbb, #rrggbbaa, rgb()/rgba() with
//               numbers or percentages, and the 148 CSS named colors.
//   transforms  matrix, translate, scale, rotate, skewX, skewY.
//
// Follows pyco_base.h's conventions: structs only, zero is valid, allocators explicit.

#include "pyco_base.h"

namespace pyco
{
    namespace svg
    {
        struct description_t
        {
            const char *source;     // SVG text; need not be null-terminated when length is set
            size_t length;          // 0 -> strlen(source)
            const char *name;       // for diagnostics, e.g. "home.svg"; 0 -> "<source>"
            allocator_t *allocator; // backs the figure and the messages; 0 -> allocator_default()
        };

        struct result_t
        {
            bool ok;
            shapes::figure_t figure; // paths in viewBox units, figure.size is the viewBox; only when ok
            const char *messages;    // "name:line:column: error: ..." one per line; never null
            arena_t _arena;          // owns messages
        };

        // A figure is produced whole or not at all: on failure `figure` is empty and every
        // problem found is in `messages`, rather than a half-parsed drawing.
        result_t parse(const description_t &description);
        result_t load(const char *path, allocator_t *allocator = nullptr); // reads the file, then parse()
        void free(result_t *result);
    } // namespace svg
} // namespace pyco
