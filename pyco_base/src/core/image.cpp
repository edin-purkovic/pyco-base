// image.cpp - loading and saving through stb, the one place core touches a file format.

#include "internal.h"
#include "pyco_sdl.h" // filesystem::sdl_stream: a save's stream, for SDL_SavePNG_IO
#include <stdio.h>    // snprintf: what a decode from memory names in its error

namespace pyco
{
    // A decoded surface as tightly packed RGBA8 from `allocator`: what a load from a path and a decode from memory share.
    // The surface is the caller's, destroyed here either way.
    static bool _image_from_surface(image_t *image, allocator_t *allocator, SDL_Surface *loaded, const char *function, const char *what, bool *refused)
    {
        SDL_Surface *rgba = SDL_ConvertSurface(loaded, SDL_PIXELFORMAT_RGBA32);
        SDL_DestroySurface(loaded);
        if (!rgba)
        {
            set_error("%s(%s): convert failed: %s", function, what, SDL_GetError());
            return false;
        }
        uint8_t *pixels = (uint8_t *)allocate(allocator, (size_t)rgba->w * rgba->h * 4);
        if (!pixels)
        {
            set_error("%s(%s): %d x %d pixels: the allocation was refused", function, what, rgba->w, rgba->h); // the image left empty
            SDL_DestroySurface(rgba);
            if (refused)
            {
                *refused = true;
            }
            return false;
        }
        image->width = (uint32_t)rgba->w;
        image->height = (uint32_t)rgba->h;
        image->allocator = allocator;
        image->pixels = pixels;
        for (uint32_t row = 0; row < image->height; row++)
        {
            memcpy(image->pixels + (size_t)row * image->width * 4, (const uint8_t *)rgba->pixels + (size_t)row * rgba->pitch, (size_t)image->width * 4);
        }
        SDL_DestroySurface(rgba);
        return true;
    }

    bool image_load(image_t *image, allocator_t *allocator, const char *path, bool *refused)
    {
        *image = {};
        if (refused)
        {
            *refused = false;
        }
        SDL_Surface *loaded = SDL_LoadSurface(path);
        if (!loaded)
        {
            set_error("image_load(%s): %s", path, SDL_GetError());
            return false;
        }
        return _image_from_surface(image, allocator, loaded, "image_load", path, refused);
    }

    bool image_decode(image_t *image, allocator_t *allocator, const void *bytes, size_t size, bool *refused)
    {
        *image = {};
        if (refused)
        {
            *refused = false;
        }
        char what[32];
        snprintf(what, sizeof(what), "%zu bytes", size);
        SDL_IOStream *stream = SDL_IOFromConstMem(bytes, size);
        SDL_Surface *loaded = stream ? SDL_LoadSurface_IO(stream, true) : nullptr; // closes the stream either way
        if (!loaded)
        {
            set_error("image_decode(%s): %s", what, SDL_GetError());
            return false;
        }
        return _image_from_surface(image, allocator, loaded, "image_decode", what, refused);
    }

    bool image_save_png(const image_t &image, const char *path)
    {
        if (!image.pixels || !image.width || !image.height)
        {
            set_error("image_save_png(%s): empty image", path);
            return false;
        }
        SDL_Surface *surface = SDL_CreateSurfaceFrom((int)image.width, (int)image.height, SDL_PIXELFORMAT_RGBA32, image.pixels, (int)image.width * 4);
        if (!surface)
        {
            set_error("image_save_png(%s): %s", path, SDL_GetError());
            return false;
        }
        // A save (filesystem's `replace`): SDL_SavePNG truncates the file it is given, so
        // a failed encode left half a picture where the person's was.
        filesystem::file_t file = filesystem::open(path, filesystem::file_mode_t::replace);
        if (!filesystem::is_open(file))
        {
            SDL_DestroySurface(surface);
            return false; // filesystem set the error
        }
        bool encoded = SDL_SavePNG_IO(surface, filesystem::sdl_stream(file), false);
        SDL_DestroySurface(surface);
        if (!encoded)
        {
            set_error("image_save_png(%s): %s", path, SDL_GetError());
            filesystem::close(file);
            return false;
        }
        return filesystem::commit(file);
    }

    void image_free(image_t *image)
    {
        if (image->pixels && image->allocator)
        {
            free(image->allocator, image->pixels, (size_t)image->width * image->height * 4);
        }
        *image = {};
    }

    // The area of one source pixel a thumbnail's pixel covers along one axis: the overlap of
    // [index, index + 1) with the footprint [begin, end), in source pixels.
    static float32_t _covered(uint32_t index, float64_t begin, float64_t end)
    {
        float64_t low = maximum((float64_t)index, begin);
        float64_t high = minimum((float64_t)index + 1.0, end);
        return high > low ? (float32_t)(high - low) : 0.0f;
    }

    bool image_thumbnail(const image_t &source, uint32_t size, allocator_t *allocator, image_t *out)
    {
        *out = {};
        if (!source.pixels || !source.width || !source.height || !size)
        {
            return false;
        }
        uint32_t longer = maximum(source.width, source.height);
        image_t scaled = {};
        scaled.allocator = allocator;
        if (longer <= size)
        {
            // Already inside the square: the picture as it is. A thumbnail is never an enlargement -
            // sixteen pixels blown up to fill a tile are a picture of nothing.
            scaled.width = source.width;
            scaled.height = source.height;
            size_t bytes = (size_t)scaled.width * scaled.height * 4;
            scaled.pixels = (uint8_t *)allocate(allocator, bytes);
            if (!scaled.pixels)
            {
                set_error("image_thumbnail: %u x %u pixels: the allocation was refused", scaled.width, scaled.height); // `out` left empty
                return false;
            }
            memcpy(scaled.pixels, source.pixels, bytes);
            *out = scaled;
            return true;
        }
        // The longer side is exactly `size`; the shorter follows the aspect, and is at least one
        // pixel however thin the picture.
        scaled.width = source.width == longer ? size : maximum(1u, (uint32_t)((float64_t)source.width * (float64_t)size / (float64_t)longer + 0.5));
        scaled.height = source.height == longer ? size : maximum(1u, (uint32_t)((float64_t)source.height * (float64_t)size / (float64_t)longer + 0.5));
        scaled.pixels = (uint8_t *)allocate(allocator, (size_t)scaled.width * scaled.height * 4);
        if (!scaled.pixels)
        {
            set_error("image_thumbnail: %u x %u pixels: the allocation was refused", scaled.width, scaled.height); // `out` left empty
            return false;
        }

        // The sRGB curve once, for the 256 values a channel has: the average is of light, and a
        // stored value is not light until it has been through the curve.
        float32_t light[256];
        for (uint32_t value = 0; value < 256; value++)
        {
            light[value] = color_to_linear({(float32_t)value / 255.0f, 0.0f, 0.0f, 1.0f}).r;
        }
        float64_t step_x = (float64_t)source.width / (float64_t)scaled.width;
        float64_t step_y = (float64_t)source.height / (float64_t)scaled.height;
        for (uint32_t row = 0; row < scaled.height; row++)
        {
            float64_t top = (float64_t)row * step_y;
            float64_t bottom = minimum(top + step_y, (float64_t)source.height);
            uint32_t first_row = (uint32_t)top;
            uint32_t last_row = minimum((uint32_t)ceil(bottom), source.height);
            for (uint32_t column = 0; column < scaled.width; column++)
            {
                float64_t left = (float64_t)column * step_x;
                float64_t right = minimum(left + step_x, (float64_t)source.width);
                uint32_t first_column = (uint32_t)left;
                uint32_t last_column = minimum((uint32_t)ceil(right), source.width);
                // Premultiplied: each pixel's light counts by how much of it is there, so one
                // that is transparent adds nothing to the color and only thins the cover.
                float64_t red = 0.0;
                float64_t green = 0.0;
                float64_t blue = 0.0;
                float64_t cover = 0.0;
                float64_t area = 0.0;
                for (uint32_t source_row = first_row; source_row < last_row; source_row++)
                {
                    float32_t weight_y = _covered(source_row, top, bottom);
                    const uint8_t *pixel = source.pixels + ((size_t)source_row * source.width + first_column) * 4;
                    for (uint32_t source_column = first_column; source_column < last_column; source_column++, pixel += 4)
                    {
                        float64_t weight = (float64_t)(weight_y * _covered(source_column, left, right));
                        float64_t opaque = weight * ((float64_t)pixel[3] / 255.0);
                        red += opaque * (float64_t)light[pixel[0]];
                        green += opaque * (float64_t)light[pixel[1]];
                        blue += opaque * (float64_t)light[pixel[2]];
                        cover += opaque;
                        area += weight;
                    }
                }
                uint8_t *written = scaled.pixels + ((size_t)row * scaled.width + column) * 4;
                color_t average = {};
                if (cover > 0.0)
                {
                    average = color_from_linear({(float32_t)(red / cover), (float32_t)(green / cover), (float32_t)(blue / cover), 1.0f});
                }
                written[0] = (uint8_t)(clamp(average.r, 0.0f, 1.0f) * 255.0f + 0.5f);
                written[1] = (uint8_t)(clamp(average.g, 0.0f, 1.0f) * 255.0f + 0.5f);
                written[2] = (uint8_t)(clamp(average.b, 0.0f, 1.0f) * 255.0f + 0.5f);
                written[3] = area > 0.0 ? (uint8_t)(clamp(cover / area, 0.0, 1.0) * 255.0 + 0.5) : (uint8_t)0;
            }
        }
        *out = scaled;
        return true;
    }

} // namespace pyco
