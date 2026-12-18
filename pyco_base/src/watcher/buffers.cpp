// buffers.cpp - what the watcher's Linux and Windows sources read that needs no kernel: the records of
// an inotify read and of a ReadDirectoryChangesW buffer, the volumes inotify cannot hear, and a name that may be
// Windows' short form. Compiled on every platform and cased on the one the suite runs on, so a source written and not
// yet built rots only where it calls its system. **A buffer is untrusted**: a record that runs past its end, a length
// that cannot be, a step that does not move on, a name that does not decode - each is refused, and nothing past the
// buffer is ever read. A source that meets one has lost events, and walks the watch whole.

#include "internal.h"
#include <stddef.h>

#if defined(__linux__)
#include <sys/inotify.h>
#endif

namespace pyco
{
    namespace filesystem
    {
        // `struct inotify_event` (inotify(7)): its fields, then `length` bytes of name, NUL-padded. The kernel's own
        // struct is the one compared where it exists.
        struct _inotify_header_t
        {
            int32_t descriptor;
            uint32_t mask;
            uint32_t cookie;
            uint32_t length;
        };
        static_assert(sizeof(_inotify_header_t) == 16, "inotify_event's fixed part");
#if defined(__linux__)
        static_assert(sizeof(inotify_event) == sizeof(_inotify_header_t) && offsetof(inotify_event, wd) == offsetof(_inotify_header_t, descriptor) && offsetof(inotify_event, mask) == offsetof(_inotify_header_t, mask) &&
                          offsetof(inotify_event, cookie) == offsetof(_inotify_header_t, cookie) && offsetof(inotify_event, len) == offsetof(_inotify_header_t, length),
                      "the mirror of inotify_event is the kernel's");
#endif

        _buffer_read_t _inotify_next(const uint8_t *buffer, size_t length, size_t *offset, _inotify_record_t *record)
        {
            if (*offset == length)
            {
                return _buffer_read_t::end;
            }
            if (*offset > length || length - *offset < sizeof(_inotify_header_t))
            {
                return _buffer_read_t::malformed;
            }
            _inotify_header_t header;
            memcpy(&header, buffer + *offset, sizeof(header)); // the kernel's alignment, never assumed of a buffer
            size_t rest = length - *offset - sizeof(header);
            if (header.length > rest)
            {
                return _buffer_read_t::malformed;
            }
            const char *name = (const char *)buffer + *offset + sizeof(header);
            size_t name_length = 0;
            while (name_length < header.length && name[name_length])
            {
                name_length++; // the padding is NULs, and a name never holds one
            }
            record->descriptor = header.descriptor;
            record->mask = header.mask;
            record->cookie = header.cookie;
            record->name = {name, (uint32_t)name_length};
            *offset += sizeof(header) + header.length;
            return _buffer_read_t::record;
        }

        // FILE_NOTIFY_INFORMATION's fixed part: NextEntryOffset, Action, FileNameLength (bytes), then the name in
        // UTF-16, not terminated. Read byte by byte, little-endian, as Windows writes it.
        constexpr size_t _NOTIFY_HEADER = 12;

        static uint32_t _little_endian(const uint8_t *bytes) { return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) | ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24); }

        // A code point as UTF-8 at `out[*written]`: false when it does not fit with the terminator after it.
        static bool _put_utf8(uint32_t code_point, char *out, size_t capacity, size_t *written)
        {
            uint8_t bytes[4];
            size_t count = 0;
            if (code_point < 0x80)
            {
                bytes[count++] = (uint8_t)code_point;
            }
            else if (code_point < 0x800)
            {
                bytes[count++] = (uint8_t)(0xC0 | (code_point >> 6));
                bytes[count++] = (uint8_t)(0x80 | (code_point & 0x3F));
            }
            else if (code_point < 0x10000)
            {
                bytes[count++] = (uint8_t)(0xE0 | (code_point >> 12));
                bytes[count++] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
                bytes[count++] = (uint8_t)(0x80 | (code_point & 0x3F));
            }
            else
            {
                bytes[count++] = (uint8_t)(0xF0 | (code_point >> 18));
                bytes[count++] = (uint8_t)(0x80 | ((code_point >> 12) & 0x3F));
                bytes[count++] = (uint8_t)(0x80 | ((code_point >> 6) & 0x3F));
                bytes[count++] = (uint8_t)(0x80 | (code_point & 0x3F));
            }
            if (capacity - *written < count + 1)
            {
                return false;
            }
            memcpy(out + *written, bytes, count);
            *written += count;
            return true;
        }

        // Not `utf16_to_utf8`: it puts U+FFFD for an unpaired surrogate, and a name with it in names no file - here the
        // record is refused instead. (Allocating would be fine: the watcher's allocator is one any thread may use.)
        _buffer_read_t _notify_next(const uint8_t *buffer, size_t length, size_t *offset, uint32_t *action, char *name, size_t capacity, size_t *name_length)
        {
            if (*offset == length)
            {
                return _buffer_read_t::end;
            }
            if (*offset > length || length - *offset < _NOTIFY_HEADER || *offset % 4 != 0 || capacity == 0)
            {
                return _buffer_read_t::malformed;
            }
            const uint8_t *record = buffer + *offset;
            uint32_t next = _little_endian(record);
            uint32_t bytes = _little_endian(record + 8);
            size_t rest = length - *offset - _NOTIFY_HEADER;
            if (bytes % 2 != 0 || bytes > rest)
            {
                return _buffer_read_t::malformed;
            }
            // A step past this record's own bytes, inside the buffer, on a DWORD; or 0, the last record.
            if (next != 0 && (next < _NOTIFY_HEADER + bytes || next > length - *offset || next % 4 != 0))
            {
                return _buffer_read_t::malformed;
            }
            size_t written = 0;
            const uint8_t *units = record + _NOTIFY_HEADER;
            for (uint32_t at = 0; at < bytes; at += 2)
            {
                uint32_t unit = (uint32_t)units[at] | ((uint32_t)units[at + 1] << 8);
                uint32_t code_point = unit;
                if (unit >= 0xD800 && unit <= 0xDBFF)
                {
                    uint32_t low = at + 3 < bytes ? ((uint32_t)units[at + 2] | ((uint32_t)units[at + 3] << 8)) : 0;
                    if (low < 0xDC00 || low > 0xDFFF)
                    {
                        return _buffer_read_t::malformed; // a high surrogate alone
                    }
                    code_point = 0x10000 + ((unit - 0xD800) << 10) + (low - 0xDC00);
                    at += 2;
                }
                else if ((unit >= 0xDC00 && unit <= 0xDFFF) || unit == 0)
                {
                    return _buffer_read_t::malformed; // a low surrogate alone, or a NUL, which no name holds
                }
                if (code_point == '\\')
                {
                    code_point = '/'; // a name in a subdirectory, as pyco's paths are written
                }
                if (!_put_utf8(code_point, name, capacity, &written))
                {
                    return _buffer_read_t::malformed;
                }
            }
            name[written] = 0;
            *action = _little_endian(record + 4);
            *name_length = written;
            *offset = next ? *offset + next : length;
            return _buffer_read_t::record;
        }

        // include/uapi/linux/magic.h, each typed by hand and checked against it. Network filesystems,
        // where inotify(7) says it "does not catch remote events"; FUSE, whose daemon may be one; a cluster's
        // filesystem, whose other nodes' changes are remote; and the pseudo-filesystems inotify(7) says "are not
        // monitorable". Only what magic.h holds: GFS2, Lustre and IBM's GPFS (Storage Scale) are cluster filesystems too,
        // but out of mainline's magic.h (GFS2's is in its own header, the others out of tree), so not listed - on one,
        // a change made on another node is not heard. Compared as the 32 bits a filesystem's magic is: `f_type` is a
        // signed word on a 32-bit system, and CIFS's 0xFF534D42 would come sign-extended.
        static const uint32_t _UNHEARD_VOLUMES[] = {
            0x6969,     // NFS_SUPER_MAGIC
            0x517B,     // SMB_SUPER_MAGIC
            0xFF534D42, // CIFS_SUPER_MAGIC
            0xFE534D42, // SMB2_SUPER_MAGIC
            0x65735546, // FUSE_SUPER_MAGIC
            0x01021997, // V9FS_MAGIC
            0x00C36400, // CEPH_SUPER_MAGIC
            0x5346414F, // AFS_SUPER_MAGIC
            0x6B414653, // AFS_FS_MAGIC
            0x73757245, // CODA_SUPER_MAGIC
            0x7461636F, // OCFS2_SUPER_MAGIC
            0x9FA0,     // PROC_SUPER_MAGIC
            0x62656572, // SYSFS_MAGIC
            0x1CD1,     // DEVPTS_SUPER_MAGIC
            0x64626720, // DEBUGFS_MAGIC
            0x74726163, // TRACEFS_MAGIC
            0x27E0EB,   // CGROUP_SUPER_MAGIC
            0x63677270, // CGROUP2_SUPER_MAGIC
            0x73636673, // SECURITYFS_MAGIC
            0xCAFE4A11, // BPF_FS_MAGIC
        };

        bool _inotify_hears_volume(uint32_t type)
        {
            for (uint32_t index = 0; index < PYCO_COUNT_OF(_UNHEARD_VOLUMES); index++)
            {
                if (_UNHEARD_VOLUMES[index] == type)
                {
                    return false;
                }
            }
            return true;
        }

        bool _short_name_like(string_t component)
        {
            // 8.3: a base of at most eight, a tilde and digits ending it, and an extension of at most three.
            uint32_t dot = component.length;
            for (uint32_t index = 0; index < component.length; index++)
            {
                if (component.data[index] == '.')
                {
                    dot = index;
                    break;
                }
            }
            if (dot == 0 || dot > 8 || (dot < component.length && component.length - dot - 1 > 3))
            {
                return false;
            }
            uint32_t digits = 0;
            while (digits < dot && component.data[dot - 1 - digits] >= '0' && component.data[dot - 1 - digits] <= '9')
            {
                digits++;
            }
            return digits > 0 && digits + 1 < dot && component.data[dot - 1 - digits] == '~'; // a base before the tilde
        }
    } // namespace filesystem
} // namespace pyco
