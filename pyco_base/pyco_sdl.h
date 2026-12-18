#pragma once
// pyco_sdl.h - escape hatches. Include this when a tool needs something the
// thin layer doesn't expose; reach through instead of forking pyco base.

#include "pyco_base.h"
#include <SDL3/SDL.h>
#include <SDL3_mixer/SDL_mixer.h>

namespace pyco
{

    namespace application
    {
        SDL_Window *sdl_window(window_t window);

        // **What reaching SDL directly owes the loop.** pyco base's loop waits in a wait of its own
        // and not in SDL's (`pacing_t::on_demand`, and under a cap), so SDL's own wake - which
        // SDL posts only into SDL's own wait - does not reach it. Two things follow for a thread
        // that is not the main one:
        //   - `SDL_PushEvent` from a thread is followed by `application::wake()`. After the push
        //     returns the event is queued, so that wake is never answered by a turn that finds
        //     nothing; without it the event is told when the loop next turns for another reason.
        //     And `wake()` asks for a frame as well as for the turn - which an event of a kind
        //     pyco base tells nobody of would not be by itself, a turn being a frame only where it
        //     told something.
        //   - `SDL_RunOnMainThread` from a thread is not woken for: the callback runs when the
        //     loop next pumps, and with `wait_complete` true the caller waits until then. It is
        //     not pyco base's door - `jobs::run_on_main` is, and wakes. (SDL's one caller of its
        //     own on a desktop tells of a disconnected audio device, which it has by then
        //     marked dead on the calling thread; nothing heard waits for it.)
        // There is no ceiling on how long a loop at rest waits: one would be a poll with a long
        // period standing in for this contract.
        //
        // **Three kinds of SDL event are off**, turned off by `application::init`:
        // SDL_EVENT_GAMEPAD_AXIS_MOTION, SDL_EVENT_GAMEPAD_UPDATE_COMPLETE and
        // SDL_EVENT_JOYSTICK_UPDATE_COMPLETE. SDL makes them at a pad's own rate, pyco base tells
        // nobody of them - a stick is read (`gamepad_axis`), never told - and a loop that turns
        // for what SDL's queue holds would turn for each. An app that reads them through SDL
        // turns them on after init: `SDL_SetEventEnabled(SDL_EVENT_GAMEPAD_AXIS_MOTION, true)` -
        // and each is then a turn and no frame, as every SDL event is that pyco base tells nobody
        // of: an app that draws from them asks for its frames (`application::request_frame`).
        //
        // **A window shown through SDL is on show**: `SDL_ShowWindow` of a window made hidden,
        // or hidden with `application::hide`, is heard as it happens and the window counts as
        // one the app has on show. One hidden through SDL (`SDL_HideWindow`) still counts as on
        // show and reads as one nobody can see - hide through `application::hide`. What says a
        // window is shown is SDL's own event, for `application::show` too, so
        // `SDL_EVENT_WINDOW_SHOWN` stays enabled: turned off, a window hidden and shown again
        // is never on show.
    } // namespace application

#if !defined(PYCO_NO_GRAPHICS)
    namespace graphics
    {
        SDL_GPUDevice *sdl_device(context_t context);
        SDL_GPUCommandBuffer *sdl_command_buffer(commands_t commands); // until submit / end_frame
        SDL_GPURenderPass *sdl_render_pass(commands_t commands);       // valid between begin_pass / end_pass
        SDL_GPUComputePass *sdl_compute_pass(commands_t commands);     // valid between begin_compute_pass / end_compute_pass
        SDL_GPUTexture *sdl_texture(context_t context, texture_t texture);
        SDL_GPUBuffer *sdl_buffer(context_t context, buffer_t buffer);
        SDL_GPUTextureFormat sdl_texture_format(texture_format_t format);
    } // namespace graphics
#endif

    namespace filesystem
    {
        SDL_IOStream *sdl_stream(file_t file); // null for a closed / invalid handle
    }

    namespace audio
    {
        MIX_Mixer *sdl_mixer(context_t context);
        MIX_Track *sdl_track(context_t context, sound_instance_t instance);
        MIX_Audio *sdl_audio(context_t context, sound_t sound);
        MIX_Group *sdl_group(context_t context, bus_t bus);
    } // namespace audio

} // namespace pyco
