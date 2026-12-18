// surface.cpp - a CPU image presented on a window, without SDL_Renderer.

#include "internal.h"

namespace pyco
{
    namespace application
    {
        // ---- the window surface: a CPU image presented on a window ------------------------
        // The ui core's software backend rasterises a frame and has no device to hand it to.
        // Every platform but Cocoa keeps a framebuffer for its windows and SDL hands it over;
        // Apple's half is in application_apple.mm, where the image is blitted onto a layer.

        bool _window_surface_init(_window_surface_t *surface, SDL_Window *window)
        {
            *surface = {};
            surface->window = window;
#if defined(__APPLE__)
            return _apple_surface_init(window, &surface->platform);
#else
            // SDL would otherwise try to stand a renderer up behind the window surface on the
            // platforms where it thinks that is faster; SDL_Renderer is not built at all here.
            SDL_SetHint(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0");
            if (!SDL_GetWindowSurface(window))
            {
                set_error("application: this window has no framebuffer to present into: %s", SDL_GetError());
                return false;
            }
            SDL_SetWindowSurfaceVSync(window, 1);
            return true;
#endif
        }

        void _window_surface_free(_window_surface_t *surface)
        {
#if defined(__APPLE__)
            if (surface->platform)
            {
                _apple_surface_free(surface->platform);
            }
#else
            if (surface->window)
            {
                SDL_DestroyWindowSurface(surface->window);
            }
#endif
            *surface = {};
        }

        bool _window_surface_present(_window_surface_t *surface, const uint8_t *pixels, uint32_t width, uint32_t height)
        {
            if (!surface->window || !pixels || !width || !height)
            {
                return true;
            }
#if defined(__APPLE__)
            return _apple_surface_present(surface->platform, pixels, width, height);
#else
            SDL_Surface *target = SDL_GetWindowSurface(surface->window);
            if (!target)
            {
                set_error("application: window surface lost: %s", SDL_GetError());
                return false;
            }
            // A resize is one frame ahead of what has been rasterised, so the image and the
            // window disagree for a frame: copy what both have and leave the rest as it was.
            uint32_t rows = height < (uint32_t)target->h ? height : (uint32_t)target->h;
            uint32_t columns = width < (uint32_t)target->w ? width : (uint32_t)target->w;
            if (!SDL_ConvertPixels((int)columns, (int)rows, SDL_PIXELFORMAT_RGBA32, pixels, (int)(width * 4), target->format, target->pixels, target->pitch))
            {
                set_error("application: window surface conversion failed: %s", SDL_GetError());
                return false;
            }
            if (!SDL_UpdateWindowSurface(surface->window))
            {
                set_error("application: window surface present failed: %s", SDL_GetError());
                return false;
            }
            return true;
#endif
        }

    } // namespace application
} // namespace pyco
