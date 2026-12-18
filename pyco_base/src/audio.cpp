// audio.cpp - sounds, sound instances, buses and a listener over SDL_mixer.
//
// SDL_mixer's positional API is right-handed (-z forward) with the listener nailed at
// the origin. Instances keep their world position in pyco base's left-handed space; on
// every update they are projected onto the listener basis and z is flipped.

#include "internal.h"
#include <SDL3_mixer/SDL_mixer.h>

namespace pyco
{
    namespace audio
    {

        // ============================================================================
        // state
        // ============================================================================

        struct sound_slot_t
        {
            MIX_Audio *audio;
            uint32_t reference_count; // live instances using it
            bool destroy_pending;     // destroy(state->self)
            float64_t duration_seconds;
        };

        struct instance_slot_t
        {
            MIX_Track *track; // non-null == live
            sound_t sound;
            bus_t bus;
            float32_t volume;
            float32_t pitch;
            float32_t pan;
            bool positional;
            bool looping;
            vector3_t world_position;
            uint8_t priority;
            uint64_t play_serial; // for stealing: lower == older
            // Written on the main thread, read on the audio thread. dsp_user_data is stored
            // first and dsp published after, so a callback that sees the function also sees
            // the pointer it was installed with; SDL_mixer reads its callback slot without
            // taking the track lock, so plain stores let the audio thread pair a new function
            // with a stale user_data on a weakly ordered core.
            atomic_pointer_t dsp; // dsp_function_t
            void *dsp_user_data;
        };

        struct bus_slot_t
        {
            MIX_Group *group;
            float32_t volume;
            bool paused;
            atomic_pointer_t dsp; // dsp_function_t; published after dsp_user_data, see instance_slot_t
            void *dsp_user_data;
            char name[64];
        };

        struct audio_context_t
        {
            bool active;
            context_t self; // this context's handle, for internal calls into the public API
            uint32_t context_id;
            bool headless;
            MIX_Mixer *mixer;
            SDL_AudioSpec format;
            allocator_t *allocator;

            pool_t<sound_slot_t> sounds;
            pool_t<instance_slot_t> instances;
            pool_t<bus_slot_t> buses;
            MIX_Track *tracks[MAXIMUM_INSTANCES]; // tracks[slot_index] pairs with instances.items[slot_index]

            float32_t master_volume;
            float32_t distance_scale;
            vector3_t listener_position;
            vector3_t listener_forward;
            vector3_t listener_up;

            sound_instance_t music_instance;
            uint64_t play_counter;
        };

        static pool_t<audio_context_t> contexts;

        static audio_context_t *_context_slot(context_t context)
        {
            if (!contexts.items)
            {
                return nullptr;
            }
            return pool_get(&contexts, context.handle);
        }

        static sound_slot_t *_sound_slot(audio_context_t *state, sound_t sound) { return pool_get(&state->sounds, sound.handle); }
        static instance_slot_t *_instance_slot(audio_context_t *state, sound_instance_t instance) { return pool_get(&state->instances, instance.handle); }
        static bus_slot_t *_bus_slot(audio_context_t *state, bus_t bus) { return pool_get(&state->buses, bus.handle); }

        static handle_t _instance_handle_at(audio_context_t *state, uint32_t slot_index)
        {
            return handle_make(slot_index, handle_type_t::sound_instance, (uint32_t)atomic_load(&state->instances.generations[slot_index]));
        }

        static MIX_Track *_instance_track(instance_slot_t *instance)
        {
            return instance ? instance->track : nullptr;
        }

        static Sint64 _seconds_to_frames(MIX_Track *track, float32_t seconds)
        {
            return MIX_TrackMSToFrames(track, (Sint64)(seconds * 1000.0f));
        }

        // ============================================================================
        // spatial
        // ============================================================================

        static MIX_Point3D _to_mixer_position(audio_context_t *state, vector3_t world_position)
        {
            vector3_t delta = world_position - state->listener_position;
            vector3_t forward = vector3_normalize(state->listener_forward);
            vector3_t right = vector3_normalize(vector3_cross(state->listener_up, forward));
            vector3_t up = vector3_cross(forward, right);
            float32_t scale = 1.0f / state->distance_scale;
            MIX_Point3D position;
            position.x = vector3_dot(delta, right) * scale;
            position.y = vector3_dot(delta, up) * scale;
            position.z = -vector3_dot(delta, forward) * scale; // SDL_mixer: -z is forward
            return position;
        }

        static void _apply_spatial(audio_context_t *state, instance_slot_t *instance)
        {
            if (instance->positional)
            {
                MIX_Point3D position = _to_mixer_position(state, instance->world_position);
                MIX_SetTrack3DPosition(instance->track, &position);
            }
            else if (instance->pan != 0.0f)
            {
                MIX_StereoGains gains;
                gains.left = clamp(1.0f - instance->pan, 0.0f, 1.0f);
                gains.right = clamp(1.0f + instance->pan, 0.0f, 1.0f);
                MIX_SetTrackStereo(instance->track, &gains);
            }
            else
            {
                MIX_SetTrack3DPosition(instance->track, nullptr); // disables both 3D and forced stereo
            }
        }

        static void _apply_gain(audio_context_t *state, instance_slot_t *instance)
        {
            bus_slot_t *bus = _bus_slot(state, instance->bus);
            float32_t bus_volume = bus ? bus->volume : 1.0f;
            MIX_SetTrackGain(instance->track, instance->volume * bus_volume);
        }

        // ============================================================================
        // instance lifecycle
        // ============================================================================

        static void _release_sound_reference(audio_context_t *state, sound_t sound_handle)
        {
            sound_slot_t *sound = _sound_slot(state, sound_handle);
            if (!sound)
            {
                return;
            }
            if (sound->reference_count)
            {
                sound->reference_count--;
            }
            if (sound->reference_count == 0 && sound->destroy_pending)
            {
                MIX_DestroyAudio(sound->audio);
                pool_release(&state->sounds, sound_handle.handle);
            }
        }

        static void _release_instance(audio_context_t *state, uint32_t slot_index)
        {
            instance_slot_t *instance = &state->instances.items[slot_index];
            if (!instance->track)
            {
                return;
            }
            MIX_StopTrack(instance->track, 0);
            MIX_SetTrackCookedCallback(instance->track, nullptr, nullptr);
            _release_sound_reference(state, instance->sound);
            pool_release(&state->instances, _instance_handle_at(state, slot_index)); // zeroes the slot
        }

        // Picks the instance to sacrifice for a new play of `priority`: lowest priority first,
        // non-looping before looping, oldest first. Returns false if everything outranks it.
        static bool _steal_instance(audio_context_t *state, uint8_t priority)
        {
            int32_t victim = -1;
            for (uint32_t slot_index = 0; slot_index < state->instances.capacity; slot_index++)
            {
                instance_slot_t *candidate = &state->instances.items[slot_index];
                if (!candidate->track || candidate->priority > priority)
                {
                    continue;
                }
                if (victim < 0)
                {
                    victim = (int32_t)slot_index;
                    continue;
                }
                instance_slot_t *current = &state->instances.items[victim];
                bool better = candidate->priority < current->priority || (candidate->priority == current->priority && !candidate->looping && current->looping) || (candidate->priority == current->priority && candidate->looping == current->looping && candidate->play_serial < current->play_serial);
                if (better)
                {
                    victim = (int32_t)slot_index;
                }
            }
            if (victim < 0)
            {
                return false;
            }
            _release_instance(state, (uint32_t)victim);
            return true;
        }

        void update(context_t context)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("update: invalid audio context");
                return;
            }
            if (!state->active)
            {
                return;
            }
            for (uint32_t slot_index = 0; slot_index < state->instances.capacity; slot_index++)
            {
                instance_slot_t *instance = &state->instances.items[slot_index];
                if (!instance->track)
                {
                    continue;
                }
                if (!MIX_TrackPlaying(instance->track) && !MIX_TrackPaused(instance->track))
                {
                    _release_instance(state, slot_index);
                    continue;
                }
                if (instance->positional)
                {
                    _apply_spatial(state, instance);
                }
            }
        }

        // ============================================================================
        // init / shutdown
        // ============================================================================

        void set_master_volume(context_t context, float32_t new_volume)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("set_master_volume: invalid audio context");
                return;
            }
            if (!state->active)
            {
                return;
            }
            state->master_volume = maximum(new_volume, 0.0f);
            MIX_SetMixerGain(state->mixer, state->master_volume);
        }

        float32_t master_volume(context_t context)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("master_volume: invalid audio context");
                return 0;
            }
            return state->master_volume;
        }
        uint32_t sample_rate(context_t context)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("sample_rate: invalid audio context");
                return 0;
            }
            return state->active ? (uint32_t)state->format.freq : 0;
        }
        uint32_t channels(context_t context)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("channels: invalid audio context");
                return 0;
            }
            return state->active ? (uint32_t)state->format.channels : 0;
        }

        // ============================================================================
        // sounds
        // ============================================================================

        static SDL_AudioFormat _sample_format_to_sdl(sample_format_t format)
        {
            switch (format)
            {
            case sample_format_t::int16:
                return SDL_AUDIO_S16;
            case sample_format_t::uint8:
                return SDL_AUDIO_U8;
            default:
                return SDL_AUDIO_F32;
            }
        }

        sound_t make_sound(context_t context, const sound_description_t &description)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("make_sound: invalid audio context");
                return {};
            }
            if (!state->active)
            {
                set_error("audio::make_sound: audio not initialised");
                return {};
            }
            const char *label = description.label ? description.label : (description.path ? description.path : "sound");
            MIX_Audio *audio = nullptr;
            if (description.path)
            {
                audio = MIX_LoadAudio(state->mixer, description.path, !description.stream);
            }
            else if (description.data && description.data_size)
            {
                SDL_IOStream *io = SDL_IOFromConstMem(description.data, description.data_size);
                if (io)
                {
                    audio = MIX_LoadAudio_IO(state->mixer, io, !description.stream, true);
                }
            }
            else if (description.raw.samples && description.raw.size)
            {
                SDL_AudioSpec spec = {};
                spec.format = _sample_format_to_sdl(description.raw.format);
                spec.channels = description.raw.channels ? (int)description.raw.channels : 1;
                spec.freq = description.raw.sample_rate ? (int)description.raw.sample_rate : state->format.freq;
                audio = MIX_LoadRawAudio(state->mixer, description.raw.samples, description.raw.size, &spec);
            }
            else
            {
                set_error("audio::make_sound(%s): no path, data or raw samples given", label);
                return {};
            }
            if (!audio)
            {
                set_error("audio::make_sound(%s): %s", label, SDL_GetError());
                return {};
            }

            handle_t handle = pool_alloc(&state->sounds);
            if (!handle_is_valid(handle))
            {
                set_error("audio::make_sound(%s): pool exhausted (audio::MAXIMUM_SOUNDS = %u)", label, MAXIMUM_SOUNDS);
                MIX_DestroyAudio(audio);
                return {};
            }
            sound_slot_t *slot = pool_get(&state->sounds, handle);
            slot->audio = audio;
            SDL_AudioSpec spec = {};
            Sint64 frames = MIX_GetAudioDuration(audio);
            if (frames > 0 && MIX_GetAudioFormat(audio, &spec) && spec.freq > 0)
            {
                slot->duration_seconds = (float64_t)frames / (float64_t)spec.freq;
            }
            return {handle};
        }

        sound_t load_sound(context_t context, const char *path)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("load_sound: invalid audio context");
                return {};
            }
            sound_description_t description = {};
            description.path = path;
            return make_sound(state->self, description);
        }

        void destroy(context_t context, sound_t sound_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("destroy: invalid audio context");
                return;
            }
            sound_slot_t *sound = _sound_slot(state, sound_handle);
            if (!sound)
            {
                return;
            }
            if (sound->reference_count)
            {
                sound->destroy_pending = true; // finished when the last instance is reclaimed
                return;
            }
            MIX_DestroyAudio(sound->audio);
            pool_release(&state->sounds, sound_handle.handle);
        }

        bool is_valid(context_t context, sound_t sound)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("is_valid: invalid audio context");
                return false;
            }
            return _sound_slot(state, sound) != nullptr;
        }

        float64_t duration(context_t context, sound_t sound_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("duration: invalid audio context");
                return 0;
            }
            sound_slot_t *sound = _sound_slot(state, sound_handle);
            return sound ? sound->duration_seconds : 0.0;
        }

        // ============================================================================
        // decoding
        // ============================================================================

        // Bytes MIX_DecodeAudio is handed at a time: its length is an `int`, and a whole file's
        // worth in one call would be a buffer the size of the sound asked for before its size is
        // known.
        constexpr size_t DECODE_CHUNK = 1u << 20;

        // Raw PCM is samples already, so there is nothing for the decoder to decode: it is converted
        // to float32 by the arithmetic SDL converts with - an int16 over 32768, a uint8 about 128
        // over 128 - which is what the mixer plays it as.
        static bool _decode_raw(const audio_context_t *state, const raw_audio_t &raw, allocator_t *allocator, decoded_audio_t *out, const char *label)
        {
            uint32_t channels = raw.channels ? raw.channels : 1;
            uint32_t width = raw.format == sample_format_t::int16 ? 2u : (raw.format == sample_format_t::uint8 ? 1u : 4u);
            size_t frames = raw.size / ((size_t)width * channels);
            if (frames > UINT32_MAX)
            {
                set_error("audio::decode(%s): %zu frames, and a decoded sound holds at most %u", label, frames, UINT32_MAX);
                return false;
            }
            size_t count = frames * channels;
            float32_t *samples = count ? allocate_array<float32_t>(allocator, count) : nullptr;
            if (count && !samples)
            {
                set_error("audio::decode(%s): out of memory for %zu samples", label, count);
                return false;
            }
            for (size_t index = 0; index < count; index++)
            {
                if (raw.format == sample_format_t::int16)
                {
                    int16_t value = 0;
                    memcpy(&value, (const uint8_t *)raw.samples + index * 2, 2); // the caller's buffer need not be aligned
                    samples[index] = (float32_t)value * (1.0f / 32768.0f);
                }
                else if (raw.format == sample_format_t::uint8)
                {
                    samples[index] = ((float32_t)((const uint8_t *)raw.samples)[index] - 128.0f) * (1.0f / 128.0f);
                }
                else
                {
                    memcpy(&samples[index], (const uint8_t *)raw.samples + index * 4, 4);
                }
            }
            out->samples = samples;
            out->frame_count = (uint32_t)frames;
            out->channels = channels;
            out->sample_rate = raw.sample_rate ? raw.sample_rate : (uint32_t)state->format.freq; // the rate make_sound would play it at
            out->allocator = allocator;
            return true;
        }

        bool decode(context_t context, const sound_description_t &description, allocator_t *allocator, decoded_audio_t *out)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("audio::decode: invalid audio context");
                return false;
            }
            if (!out)
            {
                set_error("audio::decode: nowhere to put the samples");
                return false;
            }
            allocator = allocator ? allocator : allocator_default();
            const char *label = description.label ? description.label : (description.path ? description.path : "sound");
            if (!description.path && !(description.data && description.data_size))
            {
                if (description.raw.samples && description.raw.size)
                {
                    return _decode_raw(state, description.raw, allocator, out, label);
                }
                set_error("audio::decode(%s): no path, data or raw samples given", label);
                return false;
            }
            MIX_AudioDecoder *decoder = nullptr;
            if (description.path)
            {
                decoder = MIX_CreateAudioDecoder(description.path, 0);
            }
            else
            {
                SDL_IOStream *io = SDL_IOFromConstMem(description.data, description.data_size);
                decoder = io ? MIX_CreateAudioDecoder_IO(io, true, 0) : nullptr;
            }
            SDL_AudioSpec spec = {};
            if (!decoder || !MIX_GetAudioDecoderFormat(decoder, &spec) || spec.channels <= 0 || spec.freq <= 0)
            {
                set_error("audio::decode(%s): %s", label, decoder ? "the decoder reports no format" : SDL_GetError());
                MIX_DestroyAudioDecoder(decoder);
                return false;
            }
            // The file's own channels and rate, as float32: nothing is resampled or mixed down.
            spec.format = SDL_AUDIO_F32;
            size_t frame_bytes = (size_t)spec.channels * sizeof(float32_t);
            size_t capacity = frame_bytes * (size_t)spec.freq; // a second, doubled as it fills
            uint8_t *bytes = (uint8_t *)allocate(allocator, capacity, alignof(float32_t));
            size_t length = 0;
            bool failed = !bytes;
            while (!failed)
            {
                if (capacity - length < DECODE_CHUNK)
                {
                    uint8_t *grown = (uint8_t *)reallocate(allocator, bytes, capacity, capacity * 2, alignof(float32_t));
                    if (!grown)
                    {
                        failed = true;
                        break;
                    }
                    bytes = grown;
                    capacity *= 2;
                }
                int decoded = MIX_DecodeAudio(decoder, bytes + length, (int)DECODE_CHUNK, &spec);
                if (decoded < 0)
                {
                    failed = true;
                    break;
                }
                if (decoded == 0)
                {
                    break; // the whole file
                }
                length += (size_t)decoded;
            }
            size_t frames = failed ? 0 : length / frame_bytes;
            if (failed || frames > UINT32_MAX)
            {
                set_error("audio::decode(%s): %s", label, !bytes ? "out of memory" : (frames > UINT32_MAX ? "more frames than a decoded sound holds" : SDL_GetError()));
                if (bytes)
                {
                    pyco::free(allocator, bytes, capacity);
                }
                MIX_DestroyAudioDecoder(decoder);
                return false;
            }
            MIX_DestroyAudioDecoder(decoder);
            // Cut to the frames: free() gives back exactly frame_count * channels samples, which is
            // the size an allocator that keeps sizes is told.
            size_t used = frames * frame_bytes;
            float32_t *samples = nullptr;
            if (used)
            {
                samples = (float32_t *)reallocate(allocator, bytes, capacity, used, alignof(float32_t));
                if (!samples)
                {
                    pyco::free(allocator, bytes, capacity);
                    set_error("audio::decode(%s): out of memory", label);
                    return false;
                }
            }
            else
            {
                pyco::free(allocator, bytes, capacity);
            }
            out->samples = samples;
            out->frame_count = (uint32_t)frames;
            out->channels = (uint32_t)spec.channels;
            out->sample_rate = (uint32_t)spec.freq;
            out->allocator = allocator;
            return true;
        }

        void free(decoded_audio_t *audio)
        {
            if (!audio)
            {
                return;
            }
            if (audio->samples && audio->allocator)
            {
                pyco::free(audio->allocator, audio->samples, (size_t)audio->frame_count * audio->channels * sizeof(float32_t));
            }
            *audio = {};
        }

        // ============================================================================
        // playing
        // ============================================================================

        sound_instance_t play(context_t context, const play_description_t &description)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("play: invalid audio context");
                return {};
            }
            if (!state->active)
            {
                return {};
            }
            sound_slot_t *sound = _sound_slot(state, description.sound);
            if (!sound || sound->destroy_pending)
            {
                set_error("audio::play: invalid sound handle");
                return {};
            }

            handle_t handle = pool_alloc(&state->instances);
            if (!handle_is_valid(handle))
            {
                if (!_steal_instance(state, description.priority))
                {
                    set_error("audio::play: all %u instances busy with higher priority", MAXIMUM_INSTANCES);
                    return {};
                }
                handle = pool_alloc(&state->instances);
                if (!handle_is_valid(handle))
                {
                    set_error("audio::play: an instance was stolen but no slot came free");
                    return {};
                }
            }
            uint32_t slot_index = handle_index(handle);
            instance_slot_t *instance = pool_get(&state->instances, handle);
            PYCO_ASSERT(instance && "pool_alloc handed out a handle its own pool does not know");
            MIX_Track *track = state->tracks[slot_index];

            instance->track = track;
            instance->sound = description.sound;
            instance->bus = _bus_slot(state, description.bus) ? description.bus : bus_t{};
            instance->volume = description.volume > 0.0f ? description.volume : 1.0f;
            instance->pitch = description.pitch > 0.0f ? description.pitch : 1.0f;
            instance->pan = clamp(description.pan, -1.0f, 1.0f);
            instance->positional = description.positional;
            instance->world_position = description.position;
            instance->looping = description.loops != 0;
            instance->priority = description.priority;
            instance->play_serial = ++state->play_counter;
            sound->reference_count++;

            bus_slot_t *bus = _bus_slot(state, instance->bus);
            MIX_SetTrackAudio(track, sound->audio);
            MIX_SetTrackGroup(track, bus ? bus->group : nullptr);
            MIX_SetTrackCookedCallback(track, nullptr, nullptr);
            MIX_SetTrackFrequencyRatio(track, instance->pitch);
            _apply_gain(state, instance);
            _apply_spatial(state, instance);

            SDL_PropertiesID options = SDL_CreateProperties();
            SDL_SetNumberProperty(options, MIX_PROP_PLAY_LOOPS_NUMBER, description.loops);
            if (description.fade_in > 0.0f)
            {
                SDL_SetNumberProperty(options, MIX_PROP_PLAY_FADE_IN_MILLISECONDS_NUMBER, (Sint64)(description.fade_in * 1000.0f));
            }
            if (description.start_at > 0.0f)
            {
                SDL_SetNumberProperty(options, MIX_PROP_PLAY_START_MILLISECOND_NUMBER, (Sint64)(description.start_at * 1000.0f));
            }
            bool started = MIX_PlayTrack(track, options);
            SDL_DestroyProperties(options);
            if (!started)
            {
                set_error("MIX_PlayTrack failed: %s", SDL_GetError());
                _release_instance(state, slot_index);
                return {};
            }
            if (description.paused || (bus && bus->paused))
            {
                MIX_PauseTrack(track);
            }
            return {handle};
        }

        sound_instance_t play(context_t context, sound_t sound)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("play: invalid audio context");
                return {};
            }
            play_description_t description = {};
            description.sound = sound;
            return play(state->self, description);
        }

        sound_instance_t play_at(context_t context, sound_t sound, vector3_t world_position)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("play_at: invalid audio context");
                return {};
            }
            play_description_t description = {};
            description.sound = sound;
            description.positional = true;
            description.position = world_position;
            return play(state->self, description);
        }

        // ============================================================================
        // instances
        // ============================================================================

        void stop(context_t context, sound_instance_t instance_handle, float32_t fade_out)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("stop: invalid audio context");
                return;
            }
            instance_slot_t *instance = _instance_slot(state, instance_handle);
            if (!instance)
            {
                return;
            }
            if (fade_out > 0.0f)
            {
                MIX_StopTrack(instance->track, _seconds_to_frames(instance->track, fade_out)); // reclaimed by update(state->self)
            }
            else
            {
                _release_instance(state, handle_index(instance_handle.handle));
            }
        }

        void pause(context_t context, sound_instance_t instance_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("pause: invalid audio context");
                return;
            }
            MIX_Track *track = _instance_track(_instance_slot(state, instance_handle));
            if (track)
            {
                MIX_PauseTrack(track);
            }
        }

        void resume(context_t context, sound_instance_t instance_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("resume: invalid audio context");
                return;
            }
            MIX_Track *track = _instance_track(_instance_slot(state, instance_handle));
            if (track)
            {
                MIX_ResumeTrack(track);
            }
        }

        void set_volume(context_t context, sound_instance_t instance_handle, float32_t new_volume)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("set_volume: invalid audio context");
                return;
            }
            instance_slot_t *instance = _instance_slot(state, instance_handle);
            if (!instance)
            {
                return;
            }
            instance->volume = maximum(new_volume, 0.0f);
            _apply_gain(state, instance);
        }

        void set_pitch(context_t context, sound_instance_t instance_handle, float32_t ratio)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("set_pitch: invalid audio context");
                return;
            }
            instance_slot_t *instance = _instance_slot(state, instance_handle);
            if (!instance)
            {
                return;
            }
            instance->pitch = ratio > 0.0f ? ratio : 1.0f;
            MIX_SetTrackFrequencyRatio(instance->track, instance->pitch);
        }

        void set_pan(context_t context, sound_instance_t instance_handle, float32_t pan)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("set_pan: invalid audio context");
                return;
            }
            instance_slot_t *instance = _instance_slot(state, instance_handle);
            if (!instance)
            {
                return;
            }
            instance->pan = clamp(pan, -1.0f, 1.0f);
            instance->positional = false;
            _apply_spatial(state, instance);
        }

        void set_position(context_t context, sound_instance_t instance_handle, vector3_t world_position)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("set_position: invalid audio context");
                return;
            }
            instance_slot_t *instance = _instance_slot(state, instance_handle);
            if (!instance)
            {
                return;
            }
            instance->positional = true;
            instance->world_position = world_position;
            _apply_spatial(state, instance);
        }

        void seek(context_t context, sound_instance_t instance_handle, float64_t seconds)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("seek: invalid audio context");
                return;
            }
            MIX_Track *track = _instance_track(_instance_slot(state, instance_handle));
            if (track)
            {
                MIX_SetTrackPlaybackPosition(track, MIX_TrackMSToFrames(track, (Sint64)(seconds * 1000.0)));
            }
        }

        bool is_playing(context_t context, sound_instance_t instance_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("is_playing: invalid audio context");
                return false;
            }
            MIX_Track *track = _instance_track(_instance_slot(state, instance_handle));
            return track && (MIX_TrackPlaying(track) || MIX_TrackPaused(track));
        }

        bool is_paused(context_t context, sound_instance_t instance_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("is_paused: invalid audio context");
                return false;
            }
            MIX_Track *track = _instance_track(_instance_slot(state, instance_handle));
            return track && MIX_TrackPaused(track);
        }

        float64_t elapsed(context_t context, sound_instance_t instance_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("elapsed: invalid audio context");
                return 0;
            }
            MIX_Track *track = _instance_track(_instance_slot(state, instance_handle));
            if (!track)
            {
                return 0.0;
            }
            return (float64_t)MIX_TrackFramesToMS(track, MIX_GetTrackPlaybackPosition(track)) / 1000.0;
        }

        // ============================================================================
        // listener
        // ============================================================================

        void set_listener(context_t context, vector3_t position, vector3_t forward, vector3_t up)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("set_listener: invalid audio context");
                return;
            }
            state->listener_position = position;
            if (vector3_length(forward) > 0.0f)
            {
                state->listener_forward = forward;
            }
            if (vector3_length(up) > 0.0f)
            {
                state->listener_up = up;
            }
        }

        // ============================================================================
        // buses
        // ============================================================================

        bus_t make_bus(context_t context, const char *name)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("make_bus: invalid audio context");
                return {};
            }
            if (!state->active)
            {
                return {};
            }
            MIX_Group *group = MIX_CreateGroup(state->mixer);
            if (!group)
            {
                set_error("MIX_CreateGroup failed: %s", SDL_GetError());
                return {};
            }
            handle_t handle = pool_alloc(&state->buses);
            if (!handle_is_valid(handle))
            {
                set_error("audio::make_bus: pool exhausted (audio::MAXIMUM_BUSES = %u)", MAXIMUM_BUSES);
                MIX_DestroyGroup(group);
                return {};
            }
            bus_slot_t *bus = pool_get(&state->buses, handle);
            bus->group = group;
            bus->volume = 1.0f;
            SDL_strlcpy(bus->name, name ? name : "bus", sizeof(bus->name));
            return {handle};
        }

        // Walks live instances on a bus: returns the next live slot index >= *cursor, or false.
        static bool _next_instance_on_bus(audio_context_t *state, bus_t bus_handle, uint32_t *cursor, instance_slot_t **out_instance)
        {
            while (*cursor < state->instances.capacity)
            {
                instance_slot_t *instance = &state->instances.items[*cursor];
                if (instance->track && handle_equals(instance->bus.handle, bus_handle.handle))
                {
                    *out_instance = instance;
                    return true;
                }
                (*cursor)++;
            }
            return false;
        }

        void destroy(context_t context, bus_t bus_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("destroy: invalid audio context");
                return;
            }
            bus_slot_t *bus = _bus_slot(state, bus_handle);
            if (!bus)
            {
                return;
            }
            instance_slot_t *instance = nullptr;
            for (uint32_t cursor = 0; _next_instance_on_bus(state, bus_handle, &cursor, &instance); cursor++)
            {
                instance->bus = {};
                MIX_SetTrackGroup(instance->track, nullptr);
                _apply_gain(state, instance);
            }
            MIX_DestroyGroup(bus->group);
            pool_release(&state->buses, bus_handle.handle);
        }

        void set_volume(context_t context, bus_t bus_handle, float32_t new_volume)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("set_volume: invalid audio context");
                return;
            }
            bus_slot_t *bus = _bus_slot(state, bus_handle);
            if (!bus)
            {
                return;
            }
            bus->volume = maximum(new_volume, 0.0f);
            instance_slot_t *instance = nullptr;
            for (uint32_t cursor = 0; _next_instance_on_bus(state, bus_handle, &cursor, &instance); cursor++)
            {
                _apply_gain(state, instance);
            }
        }

        float32_t volume(context_t context, bus_t bus_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("volume: invalid audio context");
                return 0;
            }
            bus_slot_t *bus = _bus_slot(state, bus_handle);
            return bus ? bus->volume : 0.0f;
        }

        void pause(context_t context, bus_t bus_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("pause: invalid audio context");
                return;
            }
            bus_slot_t *bus = _bus_slot(state, bus_handle);
            if (!bus)
            {
                return;
            }
            bus->paused = true;
            instance_slot_t *instance = nullptr;
            for (uint32_t cursor = 0; _next_instance_on_bus(state, bus_handle, &cursor, &instance); cursor++)
            {
                MIX_PauseTrack(instance->track);
            }
        }

        void resume(context_t context, bus_t bus_handle)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("resume: invalid audio context");
                return;
            }
            bus_slot_t *bus = _bus_slot(state, bus_handle);
            if (!bus)
            {
                return;
            }
            bus->paused = false;
            instance_slot_t *instance = nullptr;
            for (uint32_t cursor = 0; _next_instance_on_bus(state, bus_handle, &cursor, &instance); cursor++)
            {
                MIX_ResumeTrack(instance->track);
            }
        }

        void stop(context_t context, bus_t bus_handle, float32_t fade_out)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("stop: invalid audio context");
                return;
            }
            if (!_bus_slot(state, bus_handle))
            {
                return;
            }
            instance_slot_t *instance = nullptr;
            for (uint32_t cursor = 0; _next_instance_on_bus(state, bus_handle, &cursor, &instance); cursor++)
            {
                if (fade_out > 0.0f)
                {
                    MIX_StopTrack(instance->track, _seconds_to_frames(instance->track, fade_out));
                }
                else
                {
                    _release_instance(state, cursor);
                }
            }
        }

        // ============================================================================
        // music
        // ============================================================================

        sound_instance_t set_music(context_t context, sound_t sound, float32_t crossfade, bus_t bus)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("set_music: invalid audio context");
                return {};
            }
            if (_instance_slot(state, state->music_instance))
            {
                stop(state->self, state->music_instance, crossfade);
            }
            state->music_instance = {};
            if (!_sound_slot(state, sound))
            {
                return {};
            }
            play_description_t description = {};
            description.sound = sound;
            description.loops = -1;
            description.fade_in = crossfade;
            description.bus = bus;
            description.priority = 255;
            state->music_instance = play(state->self, description);
            return state->music_instance;
        }

        sound_instance_t music(context_t context)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("music: invalid audio context");
                return {};
            }
            return _instance_slot(state, state->music_instance) ? state->music_instance : sound_instance_t{};
        }

        // ============================================================================
        // DSP / headless / escape hatches
        // ============================================================================

        static void SDLCALL _instance_dsp_trampoline(void *userdata, MIX_Track *track, const SDL_AudioSpec *spec, float *pcm, int samples)
        {
            PYCO_UNUSED(track);
            instance_slot_t *instance = (instance_slot_t *)userdata;
            dsp_function_t dsp = (dsp_function_t)atomic_load(&instance->dsp);
            if (dsp && spec->channels > 0)
            {
                dsp(instance->dsp_user_data, pcm, (uint32_t)samples / (uint32_t)spec->channels, (uint32_t)spec->channels, (uint32_t)spec->freq);
            }
        }

        static void SDLCALL _bus_dsp_trampoline(void *userdata, MIX_Group *group, const SDL_AudioSpec *spec, float *pcm, int samples)
        {
            PYCO_UNUSED(group);
            bus_slot_t *bus = (bus_slot_t *)userdata;
            dsp_function_t dsp = (dsp_function_t)atomic_load(&bus->dsp);
            if (dsp && spec->channels > 0)
            {
                dsp(bus->dsp_user_data, pcm, (uint32_t)samples / (uint32_t)spec->channels, (uint32_t)spec->channels, (uint32_t)spec->freq);
            }
        }

        void set_dsp(context_t context, sound_instance_t instance_handle, dsp_function_t function, void *user_data)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("set_dsp: invalid audio context");
                return;
            }
            instance_slot_t *instance = _instance_slot(state, instance_handle);
            if (!instance)
            {
                return;
            }
            if (function)
            {
                instance->dsp_user_data = user_data;
                atomic_store(&instance->dsp, (void *)function); // published last: the callback sees its own user_data
            }
            else
            {
                atomic_store(&instance->dsp, nullptr); // retired first: a callback in flight stops before user_data goes
                instance->dsp_user_data = nullptr;
            }
            MIX_SetTrackCookedCallback(instance->track, function ? _instance_dsp_trampoline : nullptr, instance);
        }

        void set_dsp(context_t context, bus_t bus_handle, dsp_function_t function, void *user_data)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("set_dsp: invalid audio context");
                return;
            }
            bus_slot_t *bus = _bus_slot(state, bus_handle);
            if (!bus)
            {
                return;
            }
            if (function)
            {
                bus->dsp_user_data = user_data;
                atomic_store(&bus->dsp, (void *)function); // published last: the callback sees its own user_data
            }
            else
            {
                atomic_store(&bus->dsp, nullptr); // retired first
                bus->dsp_user_data = nullptr;
            }
            MIX_SetGroupPostMixCallback(bus->group, function ? _bus_dsp_trampoline : nullptr, bus);
        }

        uint32_t render(context_t context, float32_t *out_samples, uint32_t frame_count)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                set_error("render: invalid audio context");
                return 0;
            }
            if (!state->active || !state->headless)
            {
                set_error("audio::render: only available with audio::description_t::headless");
                return 0;
            }
            uint32_t bytes_per_frame = (uint32_t)state->format.channels * sizeof(float32_t);
            int produced = MIX_Generate(state->mixer, out_samples, (int)(frame_count * bytes_per_frame));
            return produced > 0 ? (uint32_t)produced / bytes_per_frame : 0;
        }

        // ============================================================================
        // context
        // ============================================================================

        static void _update_hook(void *user_data)
        {
            audio_context_t *state = (audio_context_t *)user_data;
            update(state->self);
        }

        context_t create(const description_t &description)
        {
            static_assert(MAXIMUM_CONTEXTS <= HANDLE_MAXIMUM_CONTEXTS, "audio::MAXIMUM_CONTEXTS must fit HANDLE_CONTEXT_BITS");
            _sdl_assertions_install(); // before any SDL call: a mixer needs no application - MIX_Init brings no subsystem up, MIX_CreateMixerDevice its own audio (SDL_mixer.c:687-711, :859) - and never shows SDL's box either
            allocator_t *allocator = description.allocator ? description.allocator : allocator_default();
            if (!contexts.items)
            {
                pool_init(&contexts, allocator_default(), handle_type_t::audio_context, MAXIMUM_CONTEXTS);
            }
            handle_t handle = pool_alloc(&contexts);
            if (!handle_is_valid(handle))
            {
                set_error("audio::create: too many contexts (MAXIMUM_CONTEXTS = %u)", MAXIMUM_CONTEXTS);
                return {};
            }
            audio_context_t *state = pool_get(&contexts, handle);
            state->self = {handle};
            state->context_id = handle_index(handle) + 1;
            state->allocator = allocator;

            if (!MIX_Init())
            {
                set_error("MIX_Init failed: %s", SDL_GetError());
                pool_release(&contexts, handle);
                return {};
            }

            SDL_AudioSpec requested = {};
            requested.format = SDL_AUDIO_F32;
            requested.channels = description.channels ? (int)description.channels : 2;
            requested.freq = description.sample_rate ? (int)description.sample_rate : 48000;
            if (description.headless)
            {
                state->mixer = MIX_CreateMixer(&requested);
            }
            else
            {
                bool use_requested = description.channels || description.sample_rate;
                state->mixer = MIX_CreateMixerDevice(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, use_requested ? &requested : nullptr);
            }
            if (!state->mixer)
            {
                set_error("%s failed: %s", description.headless ? "MIX_CreateMixer" : "MIX_CreateMixerDevice", SDL_GetError());
                MIX_Quit();
                pool_release(&contexts, handle);
                return {};
            }
            MIX_GetMixerFormat(state->mixer, &state->format);
            state->headless = description.headless;

            pool_init(&state->sounds, allocator, handle_type_t::sound, MAXIMUM_SOUNDS, state->context_id);
            pool_init(&state->instances, allocator, handle_type_t::sound_instance, MAXIMUM_INSTANCES, state->context_id);
            pool_init(&state->buses, allocator, handle_type_t::audio_bus, MAXIMUM_BUSES, state->context_id);
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_INSTANCES; slot_index++)
            {
                state->tracks[slot_index] = MIX_CreateTrack(state->mixer);
                if (!state->tracks[slot_index])
                {
                    set_error("MIX_CreateTrack failed: %s", SDL_GetError());
                    state->active = true;
                    destroy(state->self);
                    return {};
                }
            }

            state->master_volume = 1.0f;
            state->distance_scale = description.distance_scale > 0.0f ? description.distance_scale : 1.0f;
            state->listener_forward = {0.0f, 0.0f, 1.0f};
            state->listener_up = {0.0f, 1.0f, 0.0f};
            state->active = true;
            if (!application::_add_hook(_update_hook, state))
            {
                log_debug("audio: no application; call audio::update() yourself");
            }

            log_info("audio: context %u, %s, %d Hz, %d channels", state->context_id, state->headless ? "headless mixer" : "default playback device", state->format.freq, state->format.channels);
            return {handle};
        }

        void destroy(context_t context)
        {
            audio_context_t *state = _context_slot(context);
            if (!state)
            {
                return;
            }
            log_debug("audio: destroy context %u begin (%u instance(s), %u sound(s), %u bus(es))", state->context_id, state->instances.count, state->sounds.count, state->buses.count);
            application::_remove_hook(state);
            for (uint32_t slot_index = 0; slot_index < state->instances.capacity; slot_index++)
            {
                if (state->instances.items[slot_index].track)
                {
                    log_debug("audio: destroy release instance %u", slot_index);
                }
                _release_instance(state, slot_index);
            }
            log_debug("audio: destroy %u track(s)", (uint32_t)MAXIMUM_INSTANCES);
            for (uint32_t slot_index = 0; slot_index < MAXIMUM_INSTANCES; slot_index++)
            {
                if (state->tracks[slot_index])
                {
                    MIX_DestroyTrack(state->tracks[slot_index]);
                }
            }
            for (uint32_t slot_index = 0; slot_index < state->sounds.capacity; slot_index++)
            {
                if (state->sounds.items[slot_index].audio)
                {
                    log_debug("audio: destroy sound %u", slot_index);
                    MIX_DestroyAudio(state->sounds.items[slot_index].audio);
                }
            }
            for (uint32_t slot_index = 0; slot_index < state->buses.capacity; slot_index++)
            {
                if (state->buses.items[slot_index].group)
                {
                    log_debug("audio: destroy bus %u", slot_index);
                    MIX_DestroyGroup(state->buses.items[slot_index].group);
                }
            }
            pool_free(&state->sounds);
            pool_free(&state->instances);
            pool_free(&state->buses);
            log_debug("audio: destroy MIX_DestroyMixer");
            MIX_DestroyMixer(state->mixer);
            log_debug("audio: destroy MIX_Quit");
            MIX_Quit();
            pool_release(&contexts, context.handle);
            log_debug("audio: destroy done");
        }

        bool is_valid(context_t context) { return _context_slot(context) != nullptr; }

        MIX_Mixer *sdl_mixer(context_t context)
        {
            audio_context_t *state = _context_slot(context);
            return state ? state->mixer : nullptr;
        }
        MIX_Track *sdl_track(context_t context, sound_instance_t instance)
        {
            audio_context_t *state = _context_slot(context);
            return state ? _instance_track(_instance_slot(state, instance)) : nullptr;
        }
        MIX_Audio *sdl_audio(context_t context, sound_t sound_handle)
        {
            audio_context_t *state = _context_slot(context);
            sound_slot_t *sound = state ? _sound_slot(state, sound_handle) : nullptr;
            return sound ? sound->audio : nullptr;
        }
        MIX_Group *sdl_group(context_t context, bus_t bus_handle)
        {
            audio_context_t *state = _context_slot(context);
            bus_slot_t *bus = state ? _bus_slot(state, bus_handle) : nullptr;
            return bus ? bus->group : nullptr;
        }

    } // namespace audio
} // namespace pyco
