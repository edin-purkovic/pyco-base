# audio

Sounds, sound instances, buses and a listener over SDL3_mixer, in `namespace pyco::audio`.
Optional module: `audio::context_t mixer = audio::create()` after `application::init()`,
`audio::destroy(mixer)` before `application::shutdown()`. Every call takes the mixer first;
a second mixer is a second context (`MAXIMUM_CONTEXTS`). Examples assume
`using namespace pyco;` and a `mixer` in scope.

## Nouns

| pyco base            | SDL_mixer   | what it is |
|--------------------|-------------|------------|
| `sound_t`          | `MIX_Audio` | a loaded clip: predecoded (effects) or streamed (`stream = true`, music) |
| `sound_instance_t` | `MIX_Track` | one playing copy of a sound; pooled, recycled, stealable |
| `bus_t`            | `MIX_Group` | a group of instances with its own volume / pause (effects, music, ui ...) |
| listener           | -           | where "you" are; positional instances are placed relative to it |

Formats: WAV, AIFF, VOC, AU, MP3, FLAC, OGG Vorbis - all decoded by single-header
decoders inside SDL_mixer, no external libraries. Raw PCM (`raw_audio_t`,
`sample_format_t::float32 / int16 / uint8`) is accepted too; the data is copied.

## Playing

```cpp
audio::sound_t beep = audio::load_sound(mixer, "beep.wav");
audio::play(mixer, beep);                                     // fire and forget
audio::play_at(mixer, beep, enemy_position);                  // positional, fire and forget

audio::sound_instance_t engine = audio::play(mixer, {
    .sound = engine_loop, .volume = 0.6f, .loops = -1, .fade_in = 0.5f,
    .positional = true, .position = car_position, .bus = effects_bus, .priority = 10,
});
audio::set_position(mixer, engine, car_position);             // every frame
audio::stop(mixer, engine, 0.3f);                             // fade out
```

`play_description_t` fields left at zero mean: volume 1, pitch 1, centred, play once, no
fade, start at 0, not positional, master bus, priority 0, not paused.

Instance and bus operations are overloads on the handle type: `audio::stop(mixer, instance)` and
`audio::stop(mixer, bus)`, `audio::set_volume(mixer, instance, v)` and `audio::set_volume(mixer, bus, v)`,
`audio::pause`, `audio::resume`, `audio::set_dsp`, `audio::destroy`.

## Why instance handles are safe

- `audio::MAXIMUM_INSTANCES` tracks are created with the context. Every play takes one; finished
  ones are reclaimed by `audio::update(mixer)` (called from every iteration of application's loop through a
  hook the context registers), which bumps
  the slot generation. A handle to a finished instance reads `is_playing(mixer, instance) == false` and
  every setter is a no-op - there is no way to accidentally control the sound that reused
  the slot.
- When all tracks are busy, `play(mixer, ...)` steals one: lowest `priority` first, then non-looping
  before looping, then the oldest. It fails only when everything playing outranks the
  request.
- `destroy(mixer, sound)` while instances still play it is deferred until the last instance is
  reclaimed.

## Listener and positional audio

`set_listener(mixer, position, forward, up)` - typically the camera. Positional instances keep
their **world** position (pyco base's left-handed coordinates); on every update they are
projected onto the listener basis and handed to SDL_mixer, whose own convention
(right-handed, -z forward, listener fixed at the origin) never leaks out.

SDL_mixer's model is deliberately simple: distance attenuation plus panning across the
available speakers (stereo or surround). `description_t::distance_scale` says how many
world units are one "meter" of attenuation. There is no doppler, no cones, no occlusion,
no reverb; that is middleware territory whichever mixer sits underneath.

`pan` is for non-positional sounds (UI, music): -1 left, 1 right.

## Buses

`make_bus(mixer, "effects")` returns a `bus_t` you pass in `play_description_t::bus`.
`set_volume(mixer, bus, v)` multiplies with each instance's own volume (SDL_mixer groups have no
gain; pyco base applies `instance × bus` on every change). `pause(mixer, bus)` /
`resume(mixer, bus)` / `stop(mixer, bus, fade)` act on all its instances; `set_master_volume(mixer, v)`
on everything.

## Music

`set_music(mixer, sound, crossfade)` keeps one looping instance: the previous music fades out over
`crossfade` seconds while the new one fades in. An invalid sound fades the music out. Load
music with `stream = true` so it is decoded while playing.

## Decoding

A sound as samples the app reads - to draw it (`ui::waveform_view`), measure it or edit it - rather
than a handle the mixer plays:

```cpp
audio::decoded_audio_t clip = {};
if (audio::decode(mixer, {.path = "voice.ogg"}, allocator, &clip)) // the samples come from `allocator`
{
    // clip.samples: clip.frame_count * clip.channels interleaved float32, at clip.sample_rate
    audio::free(&clip); // back to the allocator they came from, and `= {}` after
}
```

The file, the encoded buffer or the raw PCM a `sound_description_t` names is decoded **whole**
through SDL_mixer's own decoder - the one `make_sound` plays it with, so what is drawn is what is
heard - at the file's own rate and channel count: nothing is resampled or mixed down. Raw PCM is
converted by the arithmetic the mixer converts with (an int16 over 32768, a uint8 about 128 over
128), at the mixer's rate when the raw sound names none, which is the rate `make_sound` would play it
at. A sound marked `stream` is decoded like any other, and `label` only names it in an error. A
buffer that is no sound fails with one logged error and leaves `out` untouched. A mixer has to
exist, since the mixer library is initialised by it, and nothing else of it is touched: **`decode`
is safe on a jobs worker**, which is where a long file belongs - ten minutes of 48 kHz stereo is
230 MB of float32. A long sound that is to be drawn is summarised in the same job
(`ui::waveform_summarize`, docs/ui.md "The waveform"), so the view's first frame draws it rather than
building what it draws from on the main thread.

`examples/audio` decodes the very `sound_description_t` it plays its hum from - raw PCM it generated -
and draws it with `ui::waveform_view`, the playhead at `audio::elapsed` while the hum plays: a click
seeks the playing hum (`audio::seek`) and on a stopped one sets where the next start begins
(`play_description_t::start_at`). `--playhead <seconds>` pins the playhead for a screenshot, and
`--selftest` clicks the strip through real SDL events and reads the mixer's position back.

## DSP and headless use

`set_dsp(mixer, instance, function, user_data)` / `set_dsp(mixer, bus, function, user_data)` get a callback - a
`dsp_function_t`, handed the samples, the frame count, the channels and the sample rate - with
interleaved float32 samples after the instance (or bus) has been mixed. **It runs on the
audio thread**: no pyco base calls, no allocation, no blocking.

With `description_t::headless = true` no device is opened; `render(mixer, out_samples, frame_count)` pulls mixed frames
into memory instead. The cube example's `--audio-selftest` uses this to prove the chain
works without a device or ears: play a beep to the right of the listener, render 100 ms,
assert the right channel is louder than the left.

## Escape hatches

`pyco_sdl.h`: `audio::sdl_mixer(mixer)`, `sdl_track(mixer, instance)`, `sdl_audio(mixer, sound)`,
`sdl_group(mixer, bus)` - for anything SDL_mixer can do that the layer does not expose (tags, raw
callbacks, `MIX_SetTrackOutputChannelMap`, ...).
