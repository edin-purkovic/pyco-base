// swapchain.cpp - the windows graphics presents to: claim and release, the backbuffer frames
// render into, the frame and window pair, present mode and composition.

#include "internal.h"

namespace pyco
{
    namespace graphics
    {
        static texture_format_t _pick_depth_format(graphics_context_t *state, texture_format_t requested)
        {
            const texture_format_t with_stencil[] = {texture_format_t::depth32f_stencil8, texture_format_t::depth24_stencil8};
            const texture_format_t plain[] = {texture_format_t::depth32f, texture_format_t::depth24, texture_format_t::depth16};
            if (texture_format_supported(state->self, requested, TEXTURE_USAGE_DEPTH_TARGET))
            {
                return requested;
            }
            bool wants_stencil = requested == texture_format_t::depth24_stencil8 || requested == texture_format_t::depth32f_stencil8;
            if (wants_stencil)
            {
                for (texture_format_t candidate : with_stencil)
                {
                    if (texture_format_supported(state->self, candidate, TEXTURE_USAGE_DEPTH_TARGET))
                    {
                        return candidate;
                    }
                }
            }
            for (texture_format_t candidate : plain)
            {
                if (texture_format_supported(state->self, candidate, TEXTURE_USAGE_DEPTH_TARGET))
                {
                    return candidate;
                }
            }
            return texture_format_t::none;
        }

        static SDL_GPUPresentMode _present_mode_to_sdl(present_mode_t mode)
        {
            return mode == present_mode_t::mailbox ? SDL_GPU_PRESENTMODE_MAILBOX : mode == present_mode_t::immediate ? SDL_GPU_PRESENTMODE_IMMEDIATE
                                                                                                                     : SDL_GPU_PRESENTMODE_VSYNC;
        }

        static SDL_GPUSwapchainComposition _composition_to_sdl(composition_t composition)
        {
            switch (composition)
            {
            case composition_t::sdr_linear:
                return SDL_GPU_SWAPCHAINCOMPOSITION_SDR_LINEAR;
            case composition_t::hdr_extended_linear:
                return SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR;
            case composition_t::hdr10_st2084:
                return SDL_GPU_SWAPCHAINCOMPOSITION_HDR10_ST2084;
            case composition_t::sdr:
                break;
            }
            return SDL_GPU_SWAPCHAINCOMPOSITION_SDR;
        }

        // The requested mode if the window supports it, else mailbox -> immediate -> vsync.
        static present_mode_t _pick_present_mode(graphics_context_t *state, SDL_Window *sdl, present_mode_t requested)
        {
            static const present_mode_t FALLBACK[] = {present_mode_t::mailbox, present_mode_t::immediate, present_mode_t::vsync};
            if (SDL_WindowSupportsGPUPresentMode(state->device, sdl, _present_mode_to_sdl(requested)))
            {
                return requested;
            }
            for (uint32_t fallback_index = 0; fallback_index < PYCO_COUNT_OF(FALLBACK); fallback_index++)
            {
                if (FALLBACK[fallback_index] != requested && SDL_WindowSupportsGPUPresentMode(state->device, sdl, _present_mode_to_sdl(FALLBACK[fallback_index])))
                {
                    return FALLBACK[fallback_index];
                }
            }
            return present_mode_t::vsync;
        }

        bool claim(context_t context, application::window_t window, const swapchain_description_t &description)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("claim: invalid graphics context");
                return false;
            }
            SDL_Window *sdl = application::_sdl_window(window);
            if (!sdl)
            {
                set_error("claim: invalid window handle");
                return false;
            }
            if (_window_state(state, window))
            {
                // Claiming twice is an idempotent guard only when nothing is being asked for:
                // the swapchain exists, so a description here would be silently dropped.
                const swapchain_description_t &wanted = description;
                bool asks_for_nothing = wanted.depth_format == texture_format_t::none && !wanted.no_vertical_sync && wanted.sample_count == 0 && wanted.present_mode == present_mode_t::vsync && wanted.composition == composition_t::sdr;
                if (!asks_for_nothing)
                {
                    set_error("claim: the window is already claimed by this context and the swapchain description cannot be changed in place; use set_present_mode / set_composition, or release(gpu, window) and claim it again");
                    return false;
                }
                return true;
            }
            if (ui::_owns_window(window))
            {
                set_error("claim: the window is presented by a software ui context; a window is either claimed by graphics or presented by ui, never both");
                return false;
            }
            window_state_t *slot = nullptr;
            for (uint32_t window_index = 0; window_index < application::MAXIMUM_WINDOWS && !slot; window_index++)
            {
                if (!state->windows[window_index].sdl)
                {
                    slot = &state->windows[window_index];
                }
            }
            if (!slot)
            {
                set_error("claim: too many windows on this context (MAXIMUM_WINDOWS = %u)", application::MAXIMUM_WINDOWS);
                return false;
            }
            if (!SDL_ClaimWindowForGPUDevice(state->device, sdl))
            {
                set_error("SDL_ClaimWindowForGPUDevice failed: %s", SDL_GetError());
                return false;
            }
            present_mode_t requested = description.present_mode != present_mode_t::vsync ? description.present_mode : description.no_vertical_sync ? present_mode_t::mailbox
                                                                                                                                                   : present_mode_t::vsync;
            present_mode_t present = _pick_present_mode(state, sdl, requested);
            if (present != requested)
            {
                log_warn("graphics: present mode %u unsupported for this window, using %u", (uint32_t)requested, (uint32_t)present);
            }
            composition_t composition = description.composition;
            if (composition != composition_t::sdr && !SDL_WindowSupportsGPUSwapchainComposition(state->device, sdl, _composition_to_sdl(composition)))
            {
                log_warn("graphics: swapchain composition %u unsupported for this window, using sdr", (uint32_t)composition);
                composition = composition_t::sdr;
            }
            SDL_SetGPUSwapchainParameters(state->device, sdl, _composition_to_sdl(composition), _present_mode_to_sdl(present));

            *slot = {};
            slot->window = window;
            slot->sdl = sdl;
            slot->present_mode = present;
            slot->composition = composition;
            slot->swapchain_format_sdl = SDL_GetGPUSwapchainTextureFormat(state->device, sdl);
            slot->swapchain_format = _texture_format_from_sdl(slot->swapchain_format_sdl);
            if (slot->swapchain_format == texture_format_t::none)
            {
                set_error("claim: swapchain format %u is not in the pyco base format table", (uint32_t)slot->swapchain_format_sdl);
                SDL_ReleaseWindowFromGPUDevice(state->device, sdl);
                slot->sdl = nullptr;
                return false;
            }
            if (description.depth_format != texture_format_t::none)
            {
                slot->depth_format = _pick_depth_format(state, description.depth_format);
                if (slot->depth_format != description.depth_format)
                {
                    log_warn("graphics: requested depth format %u unsupported, using %u", (uint32_t)description.depth_format, (uint32_t)slot->depth_format);
                }
            }
            slot->sample_count = 1;
            if (description.sample_count > 1)
            {
                bool supported = sample_count_supported(context, slot->swapchain_format, description.sample_count) && (slot->depth_format == texture_format_t::none || sample_count_supported(context, slot->depth_format, description.sample_count));
                if (supported)
                {
                    slot->sample_count = description.sample_count;
                }
                else
                {
                    log_warn("graphics: %u samples unsupported for the swapchain / depth format, using 1", description.sample_count);
                }
            }
            log_info("graphics: window claimed, swapchain format %u, composition %u, present mode %u%s", (uint32_t)slot->swapchain_format, (uint32_t)slot->composition, (uint32_t)slot->present_mode, slot->sample_count > 1 ? string_format(allocator_temporary(), ", %u samples", slot->sample_count) : "");
            return true;
        }

        void release(context_t context, application::window_t window)
        {
            graphics_context_t *state = _context_slot(context);
            window_state_t *slot = state ? _window_state(state, window) : nullptr;
            if (!slot)
            {
                return;
            }
            SDL_WaitForGPUIdle(state->device);
            if (is_valid(context, slot->backbuffer))
            {
                destroy(context, slot->backbuffer);
            }
            if (is_valid(context, slot->depth))
            {
                destroy(context, slot->depth);
            }
            if (is_valid(context, slot->multisample))
            {
                destroy(context, slot->multisample);
            }
            SDL_ReleaseWindowFromGPUDevice(state->device, slot->sdl);
            *slot = {};
        }

        static bool _ensure_backbuffer(graphics_context_t *state, window_state_t *window)
        {
            if (is_valid(state->self, window->backbuffer) && window->backbuffer_width == window->swapchain_width && window->backbuffer_height == window->swapchain_height)
            {
                return true;
            }
            if (is_valid(state->self, window->backbuffer))
            {
                destroy(state->self, window->backbuffer);
            }
            texture_description_t description = {};
            description.width = window->swapchain_width;
            description.height = window->swapchain_height;
            description.format = window->swapchain_format;
            description.usage = TEXTURE_USAGE_COLOR_TARGET | TEXTURE_USAGE_SAMPLED;
            description.label = "bk backbuffer";
            window->backbuffer = make_texture(state->self, description);
            window->backbuffer_width = window->swapchain_width;
            window->backbuffer_height = window->swapchain_height;
            if (is_valid(state->self, window->multisample))
            {
                destroy(state->self, window->multisample);
            }
            if (window->sample_count > 1)
            {
                description.usage = TEXTURE_USAGE_COLOR_TARGET;
                description.sample_count = window->sample_count;
                description.label = "bk multisample";
                window->multisample = make_texture(state->self, description);
                if (!is_valid(state->self, window->multisample))
                {
                    return false;
                }
            }
            return is_valid(state->self, window->backbuffer);
        }

        static bool _ensure_swapchain_depth(graphics_context_t *state, window_state_t *window)
        {
            if (window->depth_format == texture_format_t::none)
            {
                return true;
            }
            if (is_valid(state->self, window->depth) && window->depth_width == window->swapchain_width && window->depth_height == window->swapchain_height)
            {
                return true;
            }
            if (is_valid(state->self, window->depth))
            {
                destroy(state->self, window->depth);
            }
            texture_description_t description = {};
            description.width = window->swapchain_width;
            description.height = window->swapchain_height;
            description.format = window->depth_format;
            description.usage = TEXTURE_USAGE_DEPTH_TARGET;
            description.sample_count = window->sample_count;
            description.label = "bk swapchain depth";
            window->depth = make_texture(state->self, description);
            window->depth_width = window->swapchain_width;
            window->depth_height = window->swapchain_height;
            return is_valid(state->self, window->depth);
        }

        commands_t begin_frame(context_t context)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("begin_frame: invalid graphics context");
                return {};
            }
            PYCO_ASSERT(atomic_load(&state->frame_thread) == 0 && "begin_frame() while a frame is open");
            flush(context); // resources created before the frame reach the GPU first (submit order)
            commands_t commands = begin_commands(context);
            if (!handle_is_valid(commands.handle))
            {
                return {};
            }
            commands_slot_t *slot = pool_get(&state->commands, commands.handle);
            slot->frame = true;
            state->frame = commands;
            atomic_store(&state->frame_thread, (int64_t)thread_id());
            return commands;
        }

        bool end_frame(commands_t frame)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(frame, &state, "end_frame");
            if (!slot)
            {
                return false;
            }
            if (!slot->frame)
            {
                set_error("end_frame: not the frame's commands (submit() them)");
                return false;
            }
            PYCO_ASSERT(!slot->in_pass && "end_pass() missing");
            PYCO_ASSERT(!slot->in_compute_pass && "end_compute_pass() missing");
            if (slot->current_window >= 0)
            {
                end_window(frame);
            }
            state->frame = {};
            atomic_store(&state->frame_thread, 0);
            // records live one frame: the next upload cycles the buffer the frame just submitted reads
            for (uint32_t slot_index = 0; slot_index < state->records.capacity; slot_index++)
            {
                records_slot_t *records = &state->records.items[slot_index];
                if (records->data)
                {
                    records->count = 0;
                    records->uploaded = 0;
                    records->cycle = true;
                }
            }
            // Screenshots: the backbuffer's download recorded into the frame itself, after everything drawn in it and
            // before its submit, and waited for after - no commands of their own.
            read_request_t screenshots[application::MAXIMUM_WINDOWS] = {};
            for (uint32_t window_index = 0; window_index < application::MAXIMUM_WINDOWS; window_index++)
            {
                window_state_t *window = &state->windows[window_index];
                if (window->sdl && window->screenshot_requested && is_valid(state->self, window->backbuffer))
                {
                    screenshots[window_index] = request_read(frame, window->backbuffer);
                }
            }
            bool submitted = _submit(state, slot, frame);
            _lock(state); // statistics: what was submitted since the frame before ended is this frame's
            state->last = state->pending;
            state->pending = {};
            state->frames++;
            _unlock(state);
            for (uint32_t window_index = 0; window_index < application::MAXIMUM_WINDOWS; window_index++)
            {
                window_state_t *window = &state->windows[window_index];
                read_request_t request = screenshots[window_index];
                if (!handle_is_valid(request.handle))
                {
                    continue;
                }
                if (!submitted)
                {
                    destroy(state->self, request); // a screenshot asked of this frame stays asked: the next frame that reaches the GPU is the one read
                    continue;
                }
                window->screenshot_requested = false;
                image_t image = {};
                if (read_wait(state->self, request) && read_take(state->self, request, allocator_temporary(), &image))
                {
                    if (image_save_png(image, window->screenshot_path))
                    {
                        log_info("graphics: screenshot saved to %s", window->screenshot_path);
                    }
                    image_free(&image);
                }
                else
                {
                    log_error("graphics: screenshot %s: %s", window->screenshot_path, error());
                    destroy(state->self, request);
                }
            }
            return submitted;
        }

        bool begin_window(commands_t frame, application::window_t window_handle)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(frame, &state, "begin_window");
            if (!slot)
            {
                return false;
            }
            PYCO_ASSERT(slot->frame && "begin_window() goes on the frame's commands (begin_frame)");
            PYCO_ASSERT(slot->current_window < 0 && "end_window() missing");
            window_state_t *window = _window_state(state, window_handle);
            if (!window)
            {
                set_error("begin_window: the window is not claimed by this context");
                return false;
            }
            // **A window nobody can see is not acquired** - on show, and minimized or occluded.
            // Asking is not free where there is nobody to draw for: on macOS it is what holds a
            // covered window's loop to a frame a second, by a timeout, and application paces an
            // unseen process itself. The one frame that is drawn for nobody is the one a
            // screenshot was asked of: a picture asked for is made, seen or not.
            if (application::_window_unseen(window_handle) && !window->screenshot_requested)
            {
                ui::_window_not_drawn(window_handle); // nothing renders it this frame: its contexts give their text frame back
                return false;
            }
            SDL_GPUTexture *swapchain = nullptr;
            uint32_t width = 0, height = 0;
            if (!SDL_WaitAndAcquireGPUSwapchainTexture(slot->command_buffer, window->sdl, &swapchain, &width, &height))
            {
                set_error("SDL_WaitAndAcquireGPUSwapchainTexture failed: %s", SDL_GetError());
                return false;
            }
            if (!swapchain)
            {
                return false; // minimised / occluded: nothing to draw this frame
            }
            slot->acquired = true;
            window->swapchain_texture = swapchain;
            window->swapchain_width = width;
            window->swapchain_height = height;
            if (!_ensure_backbuffer(state, window) || !_ensure_swapchain_depth(state, window))
            {
                window->swapchain_texture = nullptr;
                return false;
            }
            slot->current_window = (int32_t)(window - state->windows);
            return true;
        }

        void end_window(commands_t frame)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(frame, &state, "end_window");
            window_state_t *window = _current_window(state, slot);
            if (!window)
            {
                return;
            }
            PYCO_ASSERT(!slot->in_pass && !slot->in_compute_pass && "end_window() with a pass still open");
            _close_copy_pass(slot); // the blit is a pass of its own
            SDL_GPUBlitInfo blit = {};
            blit.source.texture = _texture_slot(state, window->backbuffer)->texture;
            blit.source.w = window->backbuffer_width;
            blit.source.h = window->backbuffer_height;
            blit.destination.texture = window->swapchain_texture;
            blit.destination.w = window->swapchain_width;
            blit.destination.h = window->swapchain_height;
            blit.load_op = SDL_GPU_LOADOP_DONT_CARE;
            blit.filter = SDL_GPU_FILTER_NEAREST;
            SDL_BlitGPUTexture(slot->command_buffer, &blit);
            window->swapchain_texture = nullptr;
            slot->current_window = -1;
        }

        application::window_t current_window(commands_t frame)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(frame, &state, "current_window");
            window_state_t *window = _current_window(state, slot);
            return window ? window->window : application::window_t{};
        }

        void screenshot(context_t context, const char *path)
        {
            graphics_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("screenshot: invalid graphics context");
                return;
            }
            // the frame's current window, or the only claimed one when called outside begin_window / end_window
            window_state_t *window = _current_window(state, _frame_slot(state));
            if (!window)
            {
                for (uint32_t window_index = 0; window_index < application::MAXIMUM_WINDOWS; window_index++)
                {
                    if (!state->windows[window_index].sdl)
                    {
                        continue;
                    }
                    if (window)
                    {
                        set_error("screenshot: several windows are claimed; call inside begin_window / end_window");
                        return;
                    }
                    window = &state->windows[window_index];
                }
            }
            if (!window)
            {
                set_error("screenshot: no window is claimed");
                return;
            }
            window->screenshot_requested = true;
            SDL_strlcpy(window->screenshot_path, path, sizeof(window->screenshot_path));
        }

        texture_format_t swapchain_format(context_t context, application::window_t window_handle)
        {
            graphics_context_t *state = _context_slot(context);
            window_state_t *window = state ? _window_state(state, window_handle) : nullptr;
            return window ? window->swapchain_format : texture_format_t::none;
        }

        void swapchain_size(commands_t frame, uint32_t *width, uint32_t *height)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(frame, &state, "swapchain_size");
            window_state_t *window = _current_window(state, slot);
            *width = window ? window->swapchain_width : 0;
            *height = window ? window->swapchain_height : 0;
        }

        bool present_mode_supported(context_t context, application::window_t window_handle, present_mode_t mode)
        {
            graphics_context_t *state = _context_slot(context);
            window_state_t *window = state ? _window_state(state, window_handle) : nullptr;
            return window && SDL_WindowSupportsGPUPresentMode(state->device, window->sdl, _present_mode_to_sdl(mode));
        }

        present_mode_t present_mode(context_t context, application::window_t window_handle)
        {
            graphics_context_t *state = _context_slot(context);
            window_state_t *window = state ? _window_state(state, window_handle) : nullptr;
            return window ? window->present_mode : present_mode_t::vsync;
        }

        bool set_present_mode(context_t context, application::window_t window_handle, present_mode_t mode)
        {
            graphics_context_t *state = _context_slot(context);
            window_state_t *window = state ? _window_state(state, window_handle) : nullptr;
            if (!window)
            {
                set_error("set_present_mode: the window is not claimed by this context");
                return false;
            }
            PYCO_ASSERT(atomic_load(&state->frame_thread) == 0 && "set_present_mode() goes outside begin_frame() / end_frame()");
            if (mode == window->present_mode)
            {
                return true;
            }
            if (!SDL_WindowSupportsGPUPresentMode(state->device, window->sdl, _present_mode_to_sdl(mode)))
            {
                set_error("set_present_mode: present mode %u is not supported for this window", (uint32_t)mode);
                return false;
            }
            SDL_WaitForGPUIdle(state->device); // SDL waits as well; the hitch is expected
            if (!SDL_SetGPUSwapchainParameters(state->device, window->sdl, _composition_to_sdl(window->composition), _present_mode_to_sdl(mode)))
            {
                set_error("SDL_SetGPUSwapchainParameters failed: %s", SDL_GetError());
                return false;
            }
            window->present_mode = mode;
            log_info("graphics: present mode %u", (uint32_t)mode);
            return true;
        }

        bool set_composition(context_t context, application::window_t window_handle, composition_t composition)
        {
            graphics_context_t *state = _context_slot(context);
            window_state_t *window = state ? _window_state(state, window_handle) : nullptr;
            if (!window)
            {
                set_error("set_composition: the window is not claimed by this context");
                return false;
            }
            PYCO_ASSERT(atomic_load(&state->frame_thread) == 0 && "set_composition() goes outside begin_frame() / end_frame()");
            if (composition == window->composition)
            {
                return true;
            }
            if (!SDL_WindowSupportsGPUSwapchainComposition(state->device, window->sdl, _composition_to_sdl(composition)))
            {
                set_error("set_composition: composition %u is not supported for this window", (uint32_t)composition);
                return false;
            }
            SDL_WaitForGPUIdle(state->device); // frames in flight still draw into the old backbuffer with the old pipelines
            if (!SDL_SetGPUSwapchainParameters(state->device, window->sdl, _composition_to_sdl(composition), _present_mode_to_sdl(window->present_mode)))
            {
                set_error("SDL_SetGPUSwapchainParameters failed: %s", SDL_GetError());
                return false;
            }
            window_state_t previous = *window;
            window->composition = composition;
            window->swapchain_format_sdl = SDL_GetGPUSwapchainTextureFormat(state->device, window->sdl);
            window->swapchain_format = _texture_format_from_sdl(window->swapchain_format_sdl);
            bool ok = window->swapchain_format != texture_format_t::none;
            if (!ok)
            {
                set_error("set_composition: swapchain format %u is not in the pyco base format table", (uint32_t)window->swapchain_format_sdl);
            }
            // Nothing is rebuilt: a pipeline is built for the pass it meets, so the backbuffer's new
            // format is a new shape it builds at its next apply_pipeline there, or ahead of it with prepare().
            if (!ok)
            {
                *window = previous;
                SDL_SetGPUSwapchainParameters(state->device, window->sdl, _composition_to_sdl(previous.composition), _present_mode_to_sdl(previous.present_mode));
                return false;
            }
            // the backbuffer and the multisample texture take the new format at the next begin_window
            if (is_valid(context, window->backbuffer))
            {
                destroy(context, window->backbuffer);
            }
            if (is_valid(context, window->multisample))
            {
                destroy(context, window->multisample);
            }
            window->backbuffer = {};
            window->multisample = {};
            window->backbuffer_width = 0;
            window->backbuffer_height = 0;
            log_info("graphics: swapchain composition %u, format %u", (uint32_t)window->composition, (uint32_t)window->swapchain_format);
            return true;
        }

        composition_t composition(context_t context, application::window_t window_handle)
        {
            graphics_context_t *state = _context_slot(context);
            window_state_t *window = state ? _window_state(state, window_handle) : nullptr;
            return window ? window->composition : composition_t::sdr;
        }

        bool composition_supported(context_t context, application::window_t window_handle, composition_t composition)
        {
            graphics_context_t *state = _context_slot(context);
            window_state_t *window = state ? _window_state(state, window_handle) : nullptr;
            return window && SDL_WindowSupportsGPUSwapchainComposition(state->device, window->sdl, _composition_to_sdl(composition));
        }

        texture_t backbuffer(commands_t frame)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(frame, &state, "backbuffer");
            window_state_t *window = _current_window(state, slot);
            return window ? window->backbuffer : texture_t{};
        }

        texture_t swapchain_depth(commands_t frame)
        {
            graphics_context_t *state = nullptr;
            commands_slot_t *slot = _commands_slot(frame, &state, "swapchain_depth");
            window_state_t *window = _current_window(state, slot);
            return window ? window->depth : texture_t{};
        }

        texture_format_t swapchain_depth_format(context_t context, application::window_t window_handle)
        {
            graphics_context_t *state = _context_slot(context);
            window_state_t *window = state ? _window_state(state, window_handle) : nullptr;
            return window ? window->depth_format : texture_format_t::none;
        }

    } // namespace graphics
} // namespace pyco
