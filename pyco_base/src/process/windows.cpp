// windows.cpp - the process module's Windows half: the seam (internal.h) on an
// I/O completion port, written and not run - the machine this is developed on has no Windows
// headers. The thread sleeps in GetQueuedCompletionStatus until a read or a write on a pipe has
// finished, a child's exit (posted by its wait's callback), a poke, or the earliest deadline (its
// timeout). A child is started by CreateProcessW in a Job Object of its own from its first
// instruction (PROC_THREAD_ATTRIBUTE_JOB_LIST) with only the handles it is given
// (PROC_THREAD_ATTRIBUTE_HANDLE_LIST) - or, a terminal's, attached to a pseudoconsole (ConPTY).
// **Nothing escapes on Windows**: the job allows no breakaway and is killed when it is closed,
// where a POSIX descendant leaves its group with setsid.
//
// **The floor**: Windows 10 1809, build 17763 - ConPTY - refused at create
// with words. ConPTY's functions and RtlGetVersion are looked up, so the library loads below it.
//
// **Memory the kernel may read or write is owned by the operation's record until its completion is
// dequeued.** A read's bytes land in its record's own buffer and are copied into the stream's
// chunks at its completion; a write's are copied out of the queue into its record before it is
// issued. A close cancels what is in flight and forgets it, and the completion, aborted or not,
// frees the record. So the core frees its chunks, queues and slots as it likes, and destroy drains
// the port until no record is left.

#include "internal.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace pyco
{
    namespace process
    {
        static_assert(sizeof(ULONG_PTR) == sizeof(uint64_t), "a completion key carries a 64-bit watch word: 64-bit Windows alone");
        static_assert(ERROR_FILE_NOT_FOUND == 2 && ERROR_ACCESS_DENIED == 5 && ERROR_BROKEN_PIPE == 109 && ERROR_BAD_EXE_FORMAT == 193 && ERROR_DIRECTORY == 267, "rules.cpp's _windows_errno reads Windows' numbers");

        // Named by the SDK only when it targets Windows 10 (the job list) and 1809 (the
        // pseudoconsole): ProcThreadAttributeValue(13 and 22, FALSE, TRUE, FALSE).
        constexpr DWORD_PTR _ATTRIBUTE_JOB_LIST = 0x0002000D;
        constexpr DWORD_PTR _ATTRIBUTE_PSEUDOCONSOLE = 0x00020016;
        constexpr DWORD _FLOOR_BUILD = 17763;         // Windows 10 1809: ConPTY
        constexpr size_t _COMMAND_LINE_BYTES = 32768; // CreateProcessW's 32767 characters, which UTF-8 never has fewer bytes than

        typedef HRESULT(WINAPI *_create_console_t)(COORD size, HANDLE input, HANDLE output, DWORD flags, void **console);
        typedef HRESULT(WINAPI *_resize_console_t)(void *console, COORD size);
        typedef void(WINAPI *_close_console_t)(void *console);
        typedef LONG(WINAPI *_get_version_t)(OSVERSIONINFOW *information);

        // A function of a system DLL every process has loaded, looked up: ConPTY's are not in
        // kernel32 below 1809, and a library that named them would not load there. RtlGetVersion is
        // ntdll's, which answers the true version where GetVersionEx answers what a manifest allows.
        static void *_system_function(const wchar_t *module, const char *name)
        {
            HMODULE loaded = GetModuleHandleW(module);
            return loaded ? (void *)GetProcAddress(loaded, name) : nullptr;
        }

        // ---- text for the system: UTF-16 from UTF-8, and back ----

        struct _wide_t
        {
            wchar_t *text; // zero-terminated; nullptr for none
            size_t bytes;  // allocated
        };

        // `{}` where its room was refused: every caller asks `.text`.
        static _wide_t _wide(allocator_t *allocator, const char *text)
        {
            size_t length = strlen(text);
            size_t bytes = length * 2 + 8 + 2;
            uint8_t *out = (uint8_t *)allocate(allocator, bytes);
            if (!out)
            {
                return {};
            }
            text::utf16_writer_t writer = {};
            uint32_t written = text::utf16_write(&writer, {text, (uint32_t)length}, true, out);
            out[written] = out[written + 1] = 0;
            return {(wchar_t *)out, bytes};
        }

        static void _wide_free(allocator_t *allocator, _wide_t *wide)
        {
            if (wide->text)
            {
                free(allocator, wide->text, wide->bytes);
            }
            *wide = {};
        }

        // The app's environment as UTF-8 entries, for the merge: each entry and the array allocated. Null with `*count`
        // 0 where a room was refused, nothing kept. (Never built here: no
        // Windows host.)
        static char **_own_environment(allocator_t *allocator, uint32_t *count)
        {
            wchar_t *block = GetEnvironmentStringsW();
            uint32_t found = 0;
            for (const wchar_t *entry = block; entry && *entry; entry += wcslen(entry) + 1)
            {
                found++;
            }
            *count = 0;
            char **entries = allocate_array<char *>(allocator, found ? found : 1);
            bool held = entries != nullptr;
            for (const wchar_t *entry = block; held && entry && *entry; entry += wcslen(entry) + 1)
            {
                entries[*count] = (char *)text::utf16_to_utf8(entry, wcslen(entry) * sizeof(wchar_t), false, allocator).data;
                held = entries[*count] != nullptr;
                *count += held ? 1 : 0;
            }
            if (block)
            {
                FreeEnvironmentStringsW(block);
            }
            if (!held)
            {
                for (uint32_t index = 0; entries && index < *count; index++)
                {
                    free(allocator, entries[index], strlen(entries[index]) + 1);
                }
                free(allocator, entries, sizeof(char *) * (found ? found : 1)); // by its own size: `found`
                *count = 0;
                return nullptr;
            }
            return entries;
        }

        static void _own_environment_free(allocator_t *allocator, char **entries, uint32_t count)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                free(allocator, entries[index], strlen(entries[index]) + 1);
            }
            free(allocator, entries, sizeof(char *) * (count ? count : 1));
        }

        // What the search asks the disk with: its allocator, and whether a path's room was refused - which
        // no answer of "not there" may stand for.
        struct _search_t
        {
            allocator_t *allocator;
            bool refused;
        };

        // The search's question of the disk: a file, not a directory.
        static bool _exists(const char *path, void *user_data)
        {
            _search_t *search = (_search_t *)user_data;
            _wide_t wide = _wide(search->allocator, path);
            if (!wide.text)
            {
                search->refused = true;
                return false;
            }
            DWORD attributes = GetFileAttributesW(wide.text);
            _wide_free(search->allocator, &wide);
            return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
        }

        // ---- operations in flight: a record each, owned by the kernel until its completion ----

        enum class _operation_kind_t : uint32_t
        {
            read = 0, // a stream's
            write,    // the input queue's front, copied
            typed,    // a byte typed into a terminal's input (an interrupt): nothing of the queue's
            closed,   // a pseudoconsole's close returned, on its own thread: posted by that thread
        };

        struct _operation_t
        {
            OVERLAPPED overlapped; // first: a completion's pointer is its record's
            handle_t handle;       // the child's
            _operation_kind_t kind;
            uint32_t stream; // a read's: stream_t
            uint32_t size;   // the bytes that follow the record: what it reads at most, or writes
        };

        static uint8_t *_operation_bytes(_operation_t *operation) { return (uint8_t *)(operation + 1); }

        static _operation_t *_operation_make(process_context_t *state, handle_t handle, _operation_kind_t kind, uint32_t stream, uint32_t size)
        {
            _operation_t *operation = (_operation_t *)allocate(state->allocator, sizeof(_operation_t) + size);
            if (!operation)
            {
                return nullptr; // refused: each caller answers
            }
            *operation = {};
            operation->handle = handle;
            operation->kind = kind;
            operation->stream = stream;
            operation->size = size;
            return operation;
        }

        static void _operation_free(process_context_t *state, _operation_t *operation) { free(state->allocator, operation, sizeof(_operation_t) + operation->size); }

        // An operation issued: in flight - and counted - when it is pending or finished at once, as
        // either way its completion is queued; one refused at once never was, and is freed. -> 0, or
        // Windows' code. Under the lock.
        static DWORD _issued(process_context_t *state, _operation_t *operation, BOOL done)
        {
            DWORD code = done ? 0 : GetLastError();
            if (!done && code != ERROR_IO_PENDING)
            {
                _operation_free(state, operation);
                return code;
            }
            state->queue.pending++;
            return 0;
        }

        // **The next read of a stream**, while it is open, has none in flight and is below its bound
        // - no read is issued at the bound, so the child blocks in its write and nothing more is
        // held. Its size is the room under the bound, a chunk's at most. -> true when the stream
        // ended. Under the lock.
        static bool _read_next(process_context_t *state, handle_t handle, _stream_slot_t *stream, stream_t which)
        {
            if (!stream->open || stream->io.pending || stream->waiting.held >= stream->bound)
            {
                return false;
            }
            uint32_t size = minimum(_chunk_size(*stream), stream->bound - stream->waiting.held);
            _operation_t *operation = _operation_make(state, handle, _operation_kind_t::read, (uint32_t)which, size);
            if (!operation)
            {
                _stream_refused(state, stream); // never a read into nothing: closed as refused
                broadcast(state->changed);
                return true;
            }
            DWORD code = _issued(state, operation, ReadFile(stream->io.handle, _operation_bytes(operation), size, nullptr, &operation->overlapped));
            if (code)
            {
                if (code != ERROR_BROKEN_PIPE) // every writer gone: the end
                {
                    log_error("process(%s): reading a child's pipe failed (Windows error %lu)", state->name, code);
                }
                _stream_ended(state, stream);
                broadcast(state->changed);
                return true;
            }
            stream->io.pending = operation;
            return false;
        }

        // A read finished: its bytes into the chunks, then the next read - or none at the bound.
        static bool _read_done(process_context_t *state, _operation_t *operation, DWORD bytes, DWORD code)
        {
            _process_slot_t *slot = _slot(state, operation->handle);
            _stream_slot_t *stream = slot && operation->stream < 2 ? &slot->streams[operation->stream] : nullptr;
            if (!stream || stream->io.pending != operation)
            {
                return false; // closed since: its bytes are nobody's
            }
            stream->io.pending = nullptr;
            bool changed = false;
            for (uint32_t taken = 0; taken < bytes;)
            {
                uint32_t room = 0;
                _chunk_t *chunk = _chunk_room(state, stream, &room);
                if (!chunk)
                {
                    _stream_refused(state, stream); // its room refused: closed, the rest of its bytes nobody's
                    return true;
                }
                uint32_t count = minimum(room, (uint32_t)bytes - taken); // the read asked no more than the bound left
                memcpy(_chunk_bytes(chunk) + chunk->end, _operation_bytes(operation) + taken, count);
                _chunk_landed(stream, chunk, count);
                taken += count;
                changed = true;
            }
            _chunk_drop_empty(state, stream);
            if (code)
            {
                if (code != ERROR_BROKEN_PIPE)
                {
                    log_error("process(%s): reading a child's pipe failed (Windows error %lu)", state->name, code);
                }
                _stream_ended(state, stream);
                return true;
            }
            if (stream->waiting.held >= stream->bound)
            {
                stream->reading = false; // full: the child waits in its write, until read() makes room
                return changed;
            }
            return _read_next(state, operation->handle, stream, (stream_t)operation->stream) || changed;
        }

        // **The input queue's front written**, copied into the record: a chunk's bytes at most, one
        // write in flight. A write the pipe refuses because the child let go of its input
        // (ERROR_BROKEN_PIPE, ERROR_NO_DATA) leaves the input gone. -> true when the input changed.
        // Under the lock.
        static bool _write_next(process_context_t *state, handle_t handle, _input_slot_t *input)
        {
            _chunk_t *first = input->open && !input->io.pending ? _input_front(input) : nullptr;
            if (!first)
            {
                return false;
            }
            uint32_t size = minimum(first->end - first->begin, PIPE_CHUNK_BYTES);
            _operation_t *operation = _operation_make(state, handle, _operation_kind_t::write, 0, size);
            if (!operation)
            {
                log_error("process(%s): the room for a write to a child was refused: its input is let go", state->name);
                _input_refused(state, input); // what is queued never reaches it, and no write after it is taken
                broadcast(state->changed);
                return true;
            }
            memcpy(_operation_bytes(operation), _chunk_bytes(first) + first->begin, size);
            DWORD code = _issued(state, operation, WriteFile(input->io.handle, _operation_bytes(operation), size, nullptr, &operation->overlapped));
            if (code)
            {
                _input_refused(state, input);
                broadcast(state->changed);
                return true;
            }
            input->io.pending = operation;
            return false;
        }

        // A write finished: its bytes taken off the queue, then the next - or the queue written out.
        static bool _write_done(process_context_t *state, _operation_t *operation, DWORD bytes, DWORD code)
        {
            _process_slot_t *slot = _slot(state, operation->handle);
            _input_slot_t *input = slot ? &slot->input : nullptr;
            if (!input || input->io.pending != operation)
            {
                return false; // closed since, its queue let go
            }
            input->io.pending = nullptr;
            if (code)
            {
                _input_refused(state, input);
            }
            else
            {
                _input_took(state, input, (uint32_t)bytes);
                _write_next(state, operation->handle, input);
            }
            if (!input->io.pending && _input_drained(state, input))
            {
                input->watching = false; // nothing queued: no write until something is
            }
            return true;
        }

        // An interrupt typed into a terminal's input, before whatever the queue holds: 0x03, which
        // ConPTY makes CTRL_C_EVENT to its clients. -> true when it was issued. Under the lock.
        static bool _type_interrupt(process_context_t *state, _process_slot_t *slot)
        {
            if (!slot->child.console || !slot->input.open)
            {
                return false;
            }
            _operation_t *operation = _operation_make(state, {}, _operation_kind_t::typed, 0, 1); // its completion only frees it: no child to name
            if (!operation)
            {
                return false; // not issued: its room refused
            }
            _operation_bytes(operation)[0] = 0x03;
            return _issued(state, operation, WriteFile(slot->input.io.handle, _operation_bytes(operation), 1, nullptr, &operation->overlapped)) == 0;
        }

        // A completion with its record: the counted operation done - a read, a write, a byte typed,
        // a close thread's end - and the record freed.
        static bool _completed(process_context_t *state, _operation_t *operation, DWORD bytes, DWORD code)
        {
            lock(state->mutex);
            state->queue.pending--;
            bool changed = false;
            switch (operation->kind)
            {
            case _operation_kind_t::read:
                changed = _read_done(state, operation, bytes, code);
                break;
            case _operation_kind_t::write:
                changed = _write_done(state, operation, bytes, code);
                break;
            case _operation_kind_t::typed:
            case _operation_kind_t::closed:
                break; // nothing waits on it but the count
            }
            _operation_free(state, operation);
            if (changed)
            {
                broadcast(state->changed);
            }
            unlock(state->mutex);
            return changed;
        }

        // ---- the pseudoconsole's close, the group's signals, the reap ----

        static void _close_console_now(void *console)
        {
            _close_console_t close_console = (_close_console_t)_system_function(L"kernel32.dll", "ClosePseudoConsole");
            close_console(console);
        }

        // The close thread: its record's bytes are the pseudoconsole and the port, and once the close
        // returns the record is posted to the port - that completion is the thread's end.
        static DWORD WINAPI _console_closer(void *user_data)
        {
            _operation_t *operation = (_operation_t *)user_data;
            void *carried[2] = {};
            memcpy(carried, _operation_bytes(operation), sizeof(carried));
            _close_console_now(carried[0]);
            PostQueuedCompletionStatus((HANDLE)carried[1], 0, 0, &operation->overlapped);
            return 0;
        }

        // **A pseudoconsole closed on a thread of its own**: CTRL_CLOSE_EVENT to each of its clients,
        // and once they are gone the output's end. Before Windows 11 24H2 ClosePseudoConsole waits
        // until its output is drained or closed, and this context's thread is its reader, so the
        // close is never made on it. Our output end stays open, so what the program says as it ends
        // is still read - Microsoft's "close the output first" is for a close on the reading thread;
        // it also says "continue reading from the pipe until after ClosePseudoConsole has returned".
        // **At the bound no read is issued**, so before 24H2 the close can wait until the app reads,
        // or until release closes our end (_pipes_let_go). The thread holds the pseudoconsole and
        // the port, never the context or a slot, and its end is an operation like a read's -
        // counted, posted to the port - so **destroy joins every close**: it closes our ends first,
        // and its drain of the port waits for each close thread's record. With no thread to be had,
        // our output end is closed first and the close made here, where it then cannot wait. -> true
        // when one was open. Under the lock.
        static bool _console_close(process_context_t *state, _process_slot_t *slot)
        {
            void *console = slot->child.console;
            if (!console)
            {
                return false;
            }
            slot->child.console = nullptr;
            _operation_t *operation = _operation_make(state, {}, _operation_kind_t::closed, 0, 2 * sizeof(void *));
            HANDLE thread = nullptr;
            if (operation) // refused: closed now, as when no thread can be made
            {
                void *carried[2] = {console, state->queue.port};
                memcpy(_operation_bytes(operation), carried, sizeof(carried));
                thread = CreateThread(nullptr, 0, _console_closer, operation, 0, nullptr);
            }
            if (thread)
            {
                state->queue.pending++;
                CloseHandle(thread); // runs on, and its record says when it has ended
                return true;
            }
            if (operation)
            {
                _operation_free(state, operation);
            }
            _stream_slot_t *output = &slot->streams[(uint32_t)stream_t::output];
            if (output->open)
            {
                _stream_ended(state, output);
            }
            _close_console_now(console);
            return true;
        }

        // The job's processes still running: what a signal can reach.
        static DWORD _job_running(HANDLE job)
        {
            JOBOBJECT_BASIC_ACCOUNTING_INFORMATION accounting = {};
            return job && QueryInformationJobObject(job, JobObjectBasicAccountingInformation, &accounting, sizeof(accounting), nullptr) ? accounting.ActiveProcesses : 0;
        }

        struct _closing_t
        {
            DWORD ids[256];
            DWORD count;
            bool posted;
        };

        static BOOL CALLBACK _close_window(HWND window, LPARAM user_data)
        {
            _closing_t *closing = (_closing_t *)user_data;
            DWORD owner = 0;
            GetWindowThreadProcessId(window, &owner);
            for (DWORD index = 0; index < closing->count; index++)
            {
                if (closing->ids[index] == owner)
                {
                    closing->posted = PostMessageW(window, WM_CLOSE, 0, 0) || closing->posted;
                    break;
                }
            }
            return TRUE;
        }

        // WM_CLOSE to every top-level window of the job's processes: a GUI program's polite end. A
        // console program has none. The first 256 of the job's processes; past them none is asked.
        static bool _close_windows(HANDLE job)
        {
            alignas(JOBOBJECT_BASIC_PROCESS_ID_LIST) uint8_t buffer[sizeof(JOBOBJECT_BASIC_PROCESS_ID_LIST) + 255 * sizeof(ULONG_PTR)] = {};
            JOBOBJECT_BASIC_PROCESS_ID_LIST *list = (JOBOBJECT_BASIC_PROCESS_ID_LIST *)buffer;
            BOOL asked = QueryInformationJobObject(job, JobObjectBasicProcessIdList, list, sizeof(buffer), nullptr);
            if (!asked && GetLastError() != ERROR_MORE_DATA) // more than fit: those that did
            {
                return false;
            }
            _closing_t closing = {};
            for (DWORD index = 0; index < list->NumberOfProcessIdsInList && index < 256; index++)
            {
                closing.ids[closing.count++] = (DWORD)list->ProcessIdList[index];
            }
            EnumWindows(_close_window, (LPARAM)&closing);
            return closing.posted;
        }

        // CTRL_BREAK_EVENT to the group the child leads (CREATE_NEW_PROCESS_GROUP): only a child that
        // shares our console can be sent one, and only while it runs - its group is named by its pid.
        static bool _control_break(const _process_slot_t &slot) { return slot.child.shares_console && !slot.exited && GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, (DWORD)slot.pid) != 0; }

        // **To the job** (rules.cpp's _windows_action): kill ends the job;
        // interrupt is 0x03 typed into a terminal, or CTRL_BREAK to a pipe child sharing our console;
        // terminate closes a terminal's pseudoconsole, or asks a pipe child's windows to close and
        // sends it CTRL_BREAK; hang_up closes a pseudoconsole. **A windowless console child of a GUI
        // app has no polite end**: it has a hidden console of its own (CREATE_NO_WINDOW) that no
        // CTRL_BREAK of ours reaches, and no window - terminate answers false, and stop's grace ends
        // it. The job's handle is never reused while held, so no guard is needed: what it reaches is
        // ours. true when a living member took it. Under the lock.
        bool _signal(process_context_t *state, _process_slot_t *slot, signal_t kind)
        {
            bool living = _job_running(slot->child.job) > 0;
            switch (_windows_action(kind, slot->terminal))
            {
            case _windows_action_t::none:
                return false;
            case _windows_action_t::terminate_job:
            {
                // `killed` only for a child that had not ended by itself: one that exited with code 1
                // just before is not reported as signal 9. Between the question and the terminate the
                // kernel may still end it on its own - that race is the kernel's.
                bool running = WaitForSingleObject(slot->child.process, 0) == WAIT_TIMEOUT;
                bool ended = living && TerminateJobObject(slot->child.job, 1) != 0;
                slot->child.killed = slot->child.killed || (ended && running);
                return ended;
            }
            case _windows_action_t::interrupt_typed:
                return living && _type_interrupt(state, slot);
            case _windows_action_t::control_break:
                return living && _control_break(*slot);
            case _windows_action_t::close_console:
                return _console_close(state, slot) && living;
            case _windows_action_t::close_windows_break:
            {
                bool closed = living && _close_windows(slot->child.job);
                bool broken = living && _control_break(*slot);
                return closed || broken;
            }
            }
            return false;
        }

        // What holds the exited child let go: its wait unregistered - INVALID_HANDLE_VALUE waits out
        // a callback in progress, which only posts - its pseudoconsole closed, its process handle,
        // and its job, whose close (KILL_ON_JOB_CLOSE) ends whatever of it still runs.
        void _reap(process_context_t *state, _process_slot_t *slot)
        {
            _child_t *child = &slot->child;
            if (child->wait)
            {
                UnregisterWaitEx(child->wait, INVALID_HANDLE_VALUE);
                child->wait = nullptr;
            }
            _console_close(state, slot);
            if (child->process)
            {
                CloseHandle(child->process);
            }
            if (child->job)
            {
                CloseHandle(child->job);
            }
            child->process = child->job = nullptr;
        }

        void _io_close(process_context_t *state, _io_t *io)
        {
            PYCO_UNUSED(state); // what is in flight completes aborted, and its record frees itself then
            CancelIoEx(io->handle, nullptr);
            CloseHandle(io->handle);
            io->pending = nullptr;
        }

        void _reading_on(process_context_t *state, handle_t handle, _stream_slot_t *stream)
        {
            _process_slot_t *slot = _slot(state, handle);
            stream_t which = slot && stream == &slot->streams[(uint32_t)stream_t::error] ? stream_t::error : stream_t::output;
            _read_next(state, handle, stream, which);
        }

        void _writing_on(process_context_t *state, handle_t handle, _input_slot_t *input) { _write_next(state, handle, input); }

        bool _resize(_process_slot_t *slot, const terminal_size_t &size)
        {
            _resize_console_t resize_console = (_resize_console_t)_system_function(L"kernel32.dll", "ResizePseudoConsole");
            COORD window = {(SHORT)(size.columns ? size.columns : TERMINAL_COLUMNS), (SHORT)(size.rows ? size.rows : TERMINAL_ROWS)};
            return slot->child.console && resize_console && SUCCEEDED(resize_console(slot->child.console, window));
        }

        // ---- the queue and its thread ----

        bool _queue_open(process_context_t *state)
        {
            state->queue = {};
            _get_version_t get_version = (_get_version_t)_system_function(L"ntdll.dll", "RtlGetVersion");
            OSVERSIONINFOW version = {};
            version.dwOSVersionInfoSize = sizeof(version);
            bool known = get_version && get_version(&version) == 0;
            if (!known || !_windows_version_at_least(version.dwMajorVersion, version.dwMinorVersion, version.dwBuildNumber, 10, 0, _FLOOR_BUILD) ||
                !_system_function(L"kernel32.dll", "CreatePseudoConsole"))
            {
                set_error("process::create(%s): Windows %lu.%lu build %lu is older than Windows 10 1809 (build 17763), which the process module needs (ConPTY)", state->name,
                          version.dwMajorVersion, version.dwMinorVersion, version.dwBuildNumber);
                return false;
            }
            state->queue.port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
            if (!state->queue.port)
            {
                set_error("process::create(%s): CreateIoCompletionPort failed (Windows error %lu)", state->name, GetLastError());
                return false;
            }
            return true;
        }

        // The port drained of every record still in flight - each stream is closed by now, so each
        // read and write completes, aborted, and each pseudoconsole's close returns, its thread's
        // record posted: the join of every close thread - and closed.
        void _queue_close(process_context_t *state)
        {
            while (state->queue.pending)
            {
                DWORD bytes = 0;
                ULONG_PTR key = 0;
                OVERLAPPED *overlapped = nullptr;
                BOOL got = GetQueuedCompletionStatus(state->queue.port, &bytes, &key, &overlapped, INFINITE);
                if (overlapped)
                {
                    _operation_free(state, (_operation_t *)overlapped);
                    state->queue.pending--;
                }
                else if (!got)
                {
                    log_error("process(%s): draining the port failed (Windows error %lu): %u operations left", state->name, GetLastError(), state->queue.pending);
                    break; // what is left in flight is lost, not waited for for ever
                }
            }
            CloseHandle(state->queue.port);
            state->queue = {};
        }

        void _queue_poke(process_context_t *state) { PostQueuedCompletionStatus(state->queue.port, 0, (ULONG_PTR)_watch_data({}, _watch_t::poke), nullptr); }

        // The wait's callback, on a thread of the system's pool: it only posts the exit to the port.
        // `child` is the slot's, and stays where it is: a pool's items never move (a fixed capacity,
        // pool_alloc only takes from the free list), and _reap unregisters the wait - waiting out
        // this callback - before the slot is ever released. Its port and key are written before the
        // wait is registered and not changed until it is unregistered.
        static void CALLBACK _exited(void *user_data, BOOLEAN timed_out)
        {
            PYCO_UNUSED(timed_out); // INFINITE: never
            const _child_t *child = (const _child_t *)user_data;
            PostQueuedCompletionStatus(child->port, 0, (ULONG_PTR)child->key, nullptr);
        }

        // The exit: the code read from the process handle - the hold a zombie is elsewhere - and a
        // terminal's pseudoconsole closed, which is what ends its output: ConPTY keeps the output
        // open past its client's exit until it is closed.
        static void _exit_read(process_context_t *state, handle_t handle, _process_slot_t *slot)
        {
            DWORD code = 0;
            bool read = GetExitCodeProcess(slot->child.process, &code) != 0;
            exit_t ending = _windows_ending(code, slot->child.killed);
            if (slot->terminal)
            {
                _console_close(state, slot);
            }
            _record_exit(state, handle, slot, read ? &ending : nullptr);
        }

        static bool _heard_exit(process_context_t *state, handle_t handle)
        {
            lock(state->mutex);
            _process_slot_t *slot = _slot(state, handle);
            bool heard = slot && slot->pid && !slot->exited;
            if (heard)
            {
                _exit_read(state, handle, slot);
            }
            unlock(state->mutex);
            return heard;
        }

        int32_t _thread_main(void *user_data)
        {
            process_context_t *state = (process_context_t *)user_data;
            for (;;)
            {
                lock(state->mutex);
                float64_t earliest = _deadlines_passed(state, now());
                unlock(state->mutex);
                int64_t milliseconds = _wait_milliseconds(earliest, now(), _WAIT_LIMIT_MILLISECONDS);
                bool changed = false;
                // The first completion waited for until the deadline; up to fifteen more taken as
                // they are, so a batch wakes the app once.
                for (uint32_t taken = 0; taken < 16; taken++)
                {
                    DWORD bytes = 0;
                    ULONG_PTR key = 0;
                    OVERLAPPED *overlapped = nullptr;
                    DWORD timeout = taken ? 0 : milliseconds < 0 ? INFINITE
                                                                 : (DWORD)milliseconds;
                    BOOL got = GetQueuedCompletionStatus(state->queue.port, &bytes, &key, &overlapped, timeout);
                    DWORD code = got ? 0 : GetLastError();
                    if (overlapped) // an operation's, finished or failed
                    {
                        changed = _completed(state, (_operation_t *)overlapped, bytes, code) || changed;
                        continue;
                    }
                    if (!got)
                    {
                        if (code != WAIT_TIMEOUT)
                        {
                            log_error("process(%s): GetQueuedCompletionStatus failed (Windows error %lu)", state->name, code);
                            thread_sleep(10); // what failed is the system's: asked again, not spun on
                        }
                        break;
                    }
                    handle_t handle = {};
                    switch (_watch_of((uint64_t)key, &handle))
                    {
                    case _watch_t::exit:
                        changed = _heard_exit(state, handle) || changed;
                        break;
                    case _watch_t::poke:
                    case _watch_t::deadline:
                    case _watch_t::output:
                    case _watch_t::error:
                    case _watch_t::input:
                        break; // a poke only wakes; the rest are posted on Linux alone
                    }
                }
                if (changed)
                {
                    application::wake(); // once a batch: a loop at rest turns and the app finds it all; nothing before init
                }
                if (_thread_done(state))
                {
                    return 0;
                }
            }
        }

        // ---- the spawn ----

        // **A pipe**: a named pipe whose server end is ours - overlapped, on the port - and whose
        // client end is the other side's, synchronous, as a child's stdio and ConPTY take it
        // (CreatePseudoConsole: "currently restricted to synchronous I/O"); each handle's mode is its
        // own. FILE_FLAG_FIRST_PIPE_INSTANCE: a name another process made first fails, so nothing can
        // stand in for our end, and remote clients are refused. `inbound`: we read it. The client end
        // is inheritable only for a child that inherits it through the handle list. -> 0 or errno.
        static int32_t _make_pipe(process_context_t *state, bool inbound, bool inheritable, HANDLE *ours, HANDLE *theirs)
        {
            *ours = *theirs = nullptr;
            // The name the context's own: its id and its count of pipes, no counter of the process's.
            // A context id used again by a later context is safe, as destroy closes every server
            // end - and a name lives no longer than its server end - before the id is free.
            char name[96];
            uint32_t counter = (uint32_t)InterlockedIncrement((volatile LONG *)&state->queue.pipes);
            if (!_windows_pipe_name(GetCurrentProcessId(), state->context_id, counter, name, sizeof(name)))
            {
                return ENAMETOOLONG;
            }
            wchar_t wide[96];
            size_t length = strlen(name);
            for (size_t index = 0; index <= length; index++)
            {
                wide[index] = (wchar_t)name[index]; // ASCII alone
            }
            DWORD access = (inbound ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE;
            HANDLE server = CreateNamedPipeW(wide, access, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS, 1, PIPE_CHUNK_BYTES, PIPE_CHUNK_BYTES, 0, nullptr);
            if (server == INVALID_HANDLE_VALUE)
            {
                return _windows_errno(GetLastError());
            }
            // The other side's access: a reader may set its pipe's state and a writer ask about it,
            // as libuv opens them.
            SECURITY_ATTRIBUTES attributes = {sizeof(attributes), nullptr, inheritable ? TRUE : FALSE};
            DWORD their_access = inbound ? GENERIC_WRITE | FILE_READ_ATTRIBUTES : GENERIC_READ | FILE_WRITE_ATTRIBUTES;
            HANDLE client = CreateFileW(wide, their_access, 0, &attributes, OPEN_EXISTING, 0, nullptr);
            DWORD code = client == INVALID_HANDLE_VALUE ? GetLastError() : 0;
            if (!code && !CreateIoCompletionPort(server, state->queue.port, 0, 0))
            {
                code = GetLastError();
            }
            if (code)
            {
                CloseHandle(server);
                if (client != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(client);
                }
                return _windows_errno(code);
            }
            *ours = server;
            *theirs = client;
            return 0;
        }

        // One of our standard streams for the child, duplicated inheritable for this spawn alone -
        // ours are left as they are. nullptr when we have none (a GUI app's).
        static HANDLE _inherited(DWORD which)
        {
            HANDLE own = GetStdHandle(which);
            HANDLE copy = nullptr;
            if (!own || own == INVALID_HANDLE_VALUE || !DuplicateHandle(GetCurrentProcess(), own, GetCurrentProcess(), &copy, 0, TRUE, DUPLICATE_SAME_ACCESS))
            {
                return nullptr;
            }
            return copy;
        }

        static HANDLE _null_device(bool input)
        {
            SECURITY_ATTRIBUTES attributes = {sizeof(attributes), nullptr, TRUE};
            HANDLE device = CreateFileW(L"NUL", input ? GENERIC_READ : GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes, OPEN_EXISTING, 0, nullptr);
            return device == INVALID_HANDLE_VALUE ? nullptr : device;
        }

        // A path made whole by GetFullPathNameW - against the app's working directory, and its
        // drive's for "C:tool" - and a name searched for on the app's own PATH with PATHEXT, its
        // absolute entries alone. (Never built here: no Windows host.)
        int32_t _find_program(allocator_t *allocator, const char *program, char *resolved, size_t capacity, uint32_t *skipped)
        {
            *skipped = 0;
            uint32_t own_count = 0;
            char **own = _own_environment(allocator, &own_count);
            if (!own)
            {
                return ENOMEM;
            }
            int32_t error = 0;
            const char *asked = program;
            char whole[1024];
            if (strchr(program, '/') || strchr(program, '\\') || program[1] == ':') // program[0] is not 0: find_program asks
            {
                _wide_t wide = _wide(allocator, program);
                constexpr DWORD FULL_UNITS = 1024;
                wchar_t full[FULL_UNITS];
                DWORD length = wide.text ? GetFullPathNameW(wide.text, FULL_UNITS, full, nullptr) : 0; // past it: the units it needs
                error = !wide.text ? ENOMEM : !length || length >= FULL_UNITS ? ENAMETOOLONG
                                                                              : 0;
                _wide_free(allocator, &wide);
                string_t narrow = error ? string_t{} : text::utf16_to_utf8(full, (size_t)length * sizeof(wchar_t), false, allocator);
                error = !error && !narrow.data ? ENOMEM : error;
                if (!error)
                {
                    int written = snprintf(whole, sizeof(whole), "%s", narrow.data);
                    error = written >= 0 && (size_t)written < sizeof(whole) ? 0 : ENAMETOOLONG;
                    free(allocator, (void *)narrow.data, (size_t)narrow.length + 1);
                    asked = whole;
                }
            }
            if (!error)
            {
                _search_t search = {allocator, false};
                error = _windows_search(asked, _windows_environment_find(own, own_count, "PATH"), _windows_environment_find(own, own_count, "PATHEXT"), nullptr, _exists, &search, resolved, capacity, skipped);
                error = search.refused ? ENOMEM : error; // a refused path is no program not found
            }
            _own_environment_free(allocator, own, own_count);
            return error;
        }

        // **A child started**: the program found on the child's PATH with PATHEXT (a batch file
        // refused, CVE-2024-27980), its command line quoted as Microsoft's rules read it back, its
        // environment merged and sorted. A pipe child gets a group of its own
        // (CREATE_NEW_PROCESS_GROUP), so CTRL_BREAK reaches it alone and a ^C typed at our console
        // does not, and no console window when we have no console to share (CREATE_NO_WINDOW). A
        // terminal's child gets neither - a new group has Ctrl+C turned off, and an interrupt typed
        // into its pseudoconsole is Ctrl+C - and no inherited handle at all, its three standard
        // handles NULL (node-pty's), so its console is the pseudoconsole and never our streams.
        int32_t _spawn(process_context_t *state, handle_t handle, _process_slot_t *slot, const spawn_description_t &description, uint32_t *skipped)
        {
            allocator_t *allocator = state->allocator;
            const char *program = description.arguments[0];

            // **Every room asked**: one refused is ENOMEM, nothing started, everything made given back
            // below.
            uint32_t own_count = 0;
            char **own = _own_environment(allocator, &own_count);
            uint32_t entry_capacity = own_count + description.environment_count + 1;
            const char **entries = own ? allocate_array<const char *>(allocator, entry_capacity) : nullptr;
            int32_t error = entries ? 0 : ENOMEM;
            uint32_t entry_count = 0;
            char resolved[1024];
            char *path_made = nullptr; // the child's PATH, its absolute entries alone
            size_t path_bytes = 0;
            if (!error)
            {
                _windows_environment_merge(own, own_count, description, entries, &entry_count);
                const char *path = _windows_environment_find(entries, entry_count, "PATH");
                _search_t search = {allocator, false};
                error = _windows_search(program, path, _windows_environment_find(entries, entry_count, "PATHEXT"), description.directory, _exists, &search, resolved, sizeof(resolved), skipped);
                error = search.refused ? ENOMEM : error; // a refused path is no program not found
                for (uint32_t index = 0; !error && path && !description.path_as_given && index < entry_count; index++)
                {
                    if (path < entries[index] || path > entries[index] + strlen(entries[index])) // the entry `path` is the value of
                    {
                        continue;
                    }
                    if (!_path_absolute_only(allocator, entries[index], true, &path_made, &path_bytes))
                    {
                        error = ENOMEM;
                    }
                    else if (path_made)
                    {
                        entries[index] = path_made;
                    }
                    else
                    {
                        memmove(entries + index, entries + index + 1, sizeof(const char *) * (entry_count - index - 1)); // none left: removed, never empty
                        entry_count--;
                    }
                    break;
                }
            }
            char *line = error ? nullptr : allocate_array<char>(allocator, _COMMAND_LINE_BYTES);
            error = !error && !line ? ENOMEM : error;
            if (!error && !_windows_command_line(description.arguments, description.argument_count, line, _COMMAND_LINE_BYTES))
            {
                error = E2BIG;
            }
            uint32_t block_units = 0;
            uint16_t *block = error ? nullptr : _windows_environment_block(allocator, entries, entry_count, &block_units);
            error = !error && !block ? ENOMEM : error;
            _wide_t resolved_wide = error ? _wide_t{} : _wide(allocator, resolved);
            _wide_t line_wide = error ? _wide_t{} : _wide(allocator, line);
            _wide_t directory_wide = !error && description.directory ? _wide(allocator, description.directory) : _wide_t{};
            error = !error && (!resolved_wide.text || !line_wide.text || (description.directory && !directory_wide.text)) ? ENOMEM : error;

            // The streams: ours[n] is our end of stream n's pipe - the input's to write, the output's
            // and error's to read - and theirs[n] what the child is given as stream n, closed here
            // once it has them. A terminal's are the pseudoconsole's two pipes.
            const stream_mode_t modes[3] = {description.input, description.output, description.error};
            HANDLE ours[3] = {};
            HANDLE theirs[3] = {};
            void *console = nullptr;
            if (description.terminal && !error)
            {
                HANDLE console_input = nullptr, console_output = nullptr;
                error = _make_pipe(state, false, false, &ours[0], &console_input);
                if (!error)
                {
                    error = _make_pipe(state, true, false, &ours[1], &console_output);
                }
                if (!error)
                {
                    _create_console_t create_console = (_create_console_t)_system_function(L"kernel32.dll", "CreatePseudoConsole");
                    COORD size = {(SHORT)(description.terminal_size.columns ? description.terminal_size.columns : TERMINAL_COLUMNS),
                                  (SHORT)(description.terminal_size.rows ? description.terminal_size.rows : TERMINAL_ROWS)};
                    HRESULT made = create_console ? create_console(size, console_input, console_output, 0, &console) : E_NOTIMPL;
                    error = SUCCEEDED(made) ? 0 : _windows_errno((DWORD)HRESULT_CODE(made));
                }
                // The pseudoconsole holds copies of its ends (Microsoft's EchoCon closes them here).
                if (console_input)
                {
                    CloseHandle(console_input);
                }
                if (console_output)
                {
                    CloseHandle(console_output);
                }
            }
            for (uint32_t index = 0; index < 3 && !error && !description.terminal; index++)
            {
                switch (modes[index])
                {
                case stream_mode_t::pipe:
                    error = _make_pipe(state, index != 0, true, &ours[index], &theirs[index]);
                    break;
                case stream_mode_t::null:
                    theirs[index] = _null_device(index == 0);
                    error = theirs[index] ? 0 : _windows_errno(GetLastError());
                    break;
                case stream_mode_t::inherit:
                    theirs[index] = _inherited(index == 0 ? STD_INPUT_HANDLE : index == 1 ? STD_OUTPUT_HANDLE
                                                                                          : STD_ERROR_HANDLE);
                    break;
                case stream_mode_t::merged:
                    break; // the output's, below
                }
            }
            HANDLE given[3] = {theirs[0], theirs[1], modes[2] == stream_mode_t::merged ? theirs[1] : theirs[2]};
            HANDLE inherited[3] = {};
            DWORD inherited_count = 0;
            for (uint32_t index = 0; index < 3 && !description.terminal; index++)
            {
                bool listed = !theirs[index];
                for (DWORD other = 0; other < inherited_count && !listed; other++)
                {
                    listed = inherited[other] == theirs[index];
                }
                if (!listed)
                {
                    inherited[inherited_count++] = theirs[index]; // once each: the list refuses a handle twice
                }
            }

            // The job: the child's from its first instruction, killed when its last handle closes,
            // no breakaway, and no error dialog for a crash - a crashing tool's dialog on the user's
            // screen is worse than its exit code, which is what is reported.
            HANDLE job = nullptr;
            if (!error)
            {
                job = CreateJobObjectW(nullptr, nullptr);
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {};
                limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE | JOB_OBJECT_LIMIT_DIE_ON_UNHANDLED_EXCEPTION;
                if (!job || !SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
                {
                    error = _windows_errno(GetLastError());
                }
            }
            LPPROC_THREAD_ATTRIBUTE_LIST attributes = nullptr;
            SIZE_T attributes_size = 0;
            bool attributes_made = false;
            DWORD attribute_count = description.terminal || inherited_count ? 2 : 1;
            if (!error)
            {
                InitializeProcThreadAttributeList(nullptr, attribute_count, 0, &attributes_size); // asks the size: fails, as it must
                attributes = (LPPROC_THREAD_ATTRIBUTE_LIST)allocate(allocator, attributes_size);
                attributes_made = attributes && InitializeProcThreadAttributeList(attributes, attribute_count, 0, &attributes_size) != 0; // refused: ENOMEM below
                bool listed = attributes_made && UpdateProcThreadAttribute(attributes, 0, _ATTRIBUTE_JOB_LIST, &job, sizeof(job), nullptr, nullptr);
                if (listed && description.terminal)
                {
                    listed = UpdateProcThreadAttribute(attributes, 0, _ATTRIBUTE_PSEUDOCONSOLE, console, sizeof(console), nullptr, nullptr) != 0;
                }
                else if (listed && inherited_count)
                {
                    listed = UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited, inherited_count * sizeof(HANDLE), nullptr, nullptr) != 0;
                }
                error = !attributes ? ENOMEM : listed ? 0
                                                      : _windows_errno(GetLastError());
            }
            bool shares_console = !description.terminal && GetConsoleWindow() != nullptr;
            DWORD flags = CREATE_UNICODE_ENVIRONMENT | EXTENDED_STARTUPINFO_PRESENT;
            if (!description.terminal)
            {
                flags |= CREATE_NEW_PROCESS_GROUP | (shares_console ? 0 : CREATE_NO_WINDOW);
            }
            STARTUPINFOEXW startup = {};
            startup.StartupInfo.cb = sizeof(startup);
            startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
            startup.StartupInfo.hStdInput = description.terminal ? nullptr : given[0];
            startup.StartupInfo.hStdOutput = description.terminal ? nullptr : given[1];
            startup.StartupInfo.hStdError = description.terminal ? nullptr : given[2];
            startup.lpAttributeList = attributes;

            if (!error)
            {
                lock(state->mutex);
                PROCESS_INFORMATION information = {};
                BOOL inherit = !description.terminal && inherited_count ? TRUE : FALSE;
                if (!CreateProcessW(resolved_wide.text, line_wide.text, nullptr, nullptr, inherit, flags, block, directory_wide.text, &startup.StartupInfo, &information))
                {
                    error = _windows_errno(GetLastError());
                }
                else
                {
                    CloseHandle(information.hThread);
                    slot->pid = (int32_t)information.dwProcessId;
                    slot->terminal = description.terminal;
                    _child_t *child = &slot->child;
                    child->process = information.hProcess;
                    child->job = job;
                    child->console = console;
                    child->shares_console = shares_console;
                    child->port = state->queue.port;
                    child->key = _watch_data(handle, _watch_t::exit);
                    job = nullptr;
                    console = nullptr;
                    // Our ends become the slot's: an output's first read issued now, the input's
                    // writing off until something is queued.
                    for (uint32_t index = 0; index < 2; index++)
                    {
                        if (!ours[index + 1])
                        {
                            continue;
                        }
                        _stream_slot_t *stream = &slot->streams[index];
                        stream->io.handle = ours[index + 1];
                        stream->piped = stream->open = stream->reading = true;
                        ours[index + 1] = nullptr;
                        _read_next(state, handle, stream, (stream_t)index);
                    }
                    if (ours[0])
                    {
                        slot->input.io.handle = ours[0];
                        slot->input.piped = slot->input.open = true;
                        ours[0] = nullptr;
                    }
                    // The exit is posted by the wait's callback. A child whose exit cannot be waited
                    // for is killed and its exit read here, held for release, as macOS does when it
                    // cannot watch one: the program did run.
                    if (!RegisterWaitForSingleObject(&child->wait, child->process, _exited, child, INFINITE, WT_EXECUTEINWAITTHREAD | WT_EXECUTEONLYONCE))
                    {
                        child->wait = nullptr;
                        log_error("process::spawn(%s): its exit cannot be watched (Windows error %lu): killed", program, GetLastError());
                        _signal(state, slot, signal_t::kill);
                        WaitForSingleObject(child->process, INFINITE);
                        _exit_read(state, handle, slot);
                    }
                }
                unlock(state->mutex);
            }

            // Everything left here: the child's ends, which it has its own copies of now, and - when
            // the spawn failed - ours, never read or written, so nothing of theirs is on the port's
            // books; our output end closed before a pseudoconsole is, so its close cannot wait.
            for (uint32_t index = 0; index < 3; index++)
            {
                if (theirs[index])
                {
                    CloseHandle(theirs[index]);
                }
                if (ours[index])
                {
                    CloseHandle(ours[index]);
                }
            }
            if (console)
            {
                _close_console_now(console);
            }
            if (job)
            {
                CloseHandle(job);
            }
            if (attributes_made)
            {
                DeleteProcThreadAttributeList(attributes);
            }
            if (attributes)
            {
                free(allocator, attributes, attributes_size);
            }
            _wide_free(allocator, &resolved_wide);
            _wide_free(allocator, &line_wide);
            _wide_free(allocator, &directory_wide);
            if (block)
            {
                _windows_environment_block_free(allocator, block, block_units);
            }
            free(allocator, line, _COMMAND_LINE_BYTES);
            if (path_made)
            {
                free(allocator, path_made, path_bytes);
            }
            free(allocator, entries, sizeof(const char *) * entry_capacity);
            if (own)
            {
                _own_environment_free(allocator, own, own_count);
            }
            return error;
        }
    } // namespace process
} // namespace pyco
#endif
