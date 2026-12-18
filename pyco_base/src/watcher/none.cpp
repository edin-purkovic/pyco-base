// none.cpp - the watcher's seam (internal.h) where the platform has no native source: every watch is polled, and
// nothing is made: a platform none of apple.cpp, linux.cpp and windows.cpp is.

#include "internal.h"

#if !defined(__APPLE__) && !defined(__linux__) && !defined(_WIN32)
namespace pyco
{
    namespace filesystem
    {
        _hearing_t _source_hearing(const char *directory)
        {
            PYCO_UNUSED(directory); // read by the platforms with a native source
            return _hearing_t::none;
        }

        bool _queue_open(watcher_slot_t *watcher)
        {
            watcher->queue = nullptr;
            return true;
        }

        void _queue_close(watcher_slot_t *watcher) { watcher->queue = nullptr; }

        // Never asked: no watch here is native, and these are the core's only through a native watch.
        bool _source_start(watcher_slot_t *watcher, _watch_native_t *native)
        {
            PYCO_UNUSED(watcher);
            PYCO_UNUSED(native);
            return false;
        }

        void _source_stop(watcher_slot_t *watcher, _watch_native_t *native)
        {
            PYCO_UNUSED(watcher);
            PYCO_UNUSED(native);
        }

        bool _source_targets(watcher_slot_t *watcher, _watch_native_t *native, const list_t<const char *> *needed, list_t<const char *> *started, const char **unheard, const char **why)
        {
            PYCO_UNUSED(watcher);
            PYCO_UNUSED(native);
            PYCO_UNUSED(needed);
            PYCO_UNUSED(started);
            PYCO_UNUSED(unheard);
            PYCO_UNUSED(why);
            return true;
        }

        bool _source_entries(watcher_slot_t *watcher, _watch_native_t *native, const list_t<const char *> *needed, list_t<const char *> *started, const char **unheard, const char **why)
        {
            PYCO_UNUSED(watcher);
            PYCO_UNUSED(native);
            PYCO_UNUSED(needed);
            PYCO_UNUSED(started);
            PYCO_UNUSED(unheard);
            PYCO_UNUSED(why);
            return true;
        }

        bool _source_directory(watcher_slot_t *watcher, _watch_native_t *native, string_t relative, const char *full_path, const char **why)
        {
            PYCO_UNUSED(watcher);
            PYCO_UNUSED(native);
            PYCO_UNUSED(relative);
            PYCO_UNUSED(full_path);
            PYCO_UNUSED(why);
            return true;
        }

        void _source_forget(watcher_slot_t *watcher, _watch_native_t *native, string_t relative)
        {
            PYCO_UNUSED(watcher);
            PYCO_UNUSED(native);
            PYCO_UNUSED(relative);
        }

        bool _source_shallow(watcher_slot_t *watcher, _watch_native_t *native, const char *heard, const list_t<const char *> *files, bool *moved, list_t<const char *> *started, const char **why)
        {
            PYCO_UNUSED(watcher);
            PYCO_UNUSED(native);
            PYCO_UNUSED(heard);
            PYCO_UNUSED(files);
            PYCO_UNUSED(moved);
            PYCO_UNUSED(started);
            PYCO_UNUSED(why);
            return true;
        }

        uint32_t _source_count(const _watch_native_t *native)
        {
            PYCO_UNUSED(native);
            return 0;
        }
    } // namespace filesystem
} // namespace pyco
#endif
