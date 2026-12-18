// generated_text.h - how pyco base's tools write outside bytes into the C++ they generate.
//
// A file's name, a path or an argument reaches a generated header, which an app then compiles: an icon's name in
// pyco-svgc's NAMES, a shader's path in pyco-shaderc's label and comment, a namespace made from a shader's file name
// by pyco_add_shaders. Written as it came, a quote ends a literal and a newline ends a comment, and what follows is
// code in the app. So every such byte goes through one of the three rules here, and nowhere else:
// - **a string literal's contents** (`literal_append`): `\"` and `\\`; every byte under 0x20, 0x7f and every byte
//   from 0x80 up as a three-digit octal escape - never `\x`, which takes every hex digit after it; and a `?` after a
//   `?` as `\?`, so no trigraph can form. Read back by the compiler, the literal is the bytes exactly;
// - **a `//` comment's text** (`comment_append`): pyco base's `string_to_comment`, the one rule the library's own
//   generated source keeps too - every byte under 0x20, 0x7f and every backslash written `?`, and no
//   `?` ever after a `?` - only a line's end, or a line splice, can end a `//` comment, and a splice is a backslash
//   before the line's end with or without spaces between (Clang, GCC, C++23) or a `??/` under trigraphs;
// - **an identifier** (`identifier_valid`): `[A-Za-z_][A-Za-z0-9_]*`, no C++ keyword, no `__` anywhere and no `_` and
//   an uppercase letter first (the implementation's names), or refused; a namespace (`namespace_valid`) is such
//   identifiers joined by `::`. A namespace is never mapped: it is the name the app writes. pyco-svgc's icon identifiers are mapped - into `[a-z0-9_]`, a run of `_` one - and two names
//   that map alike are refused.
// And **what a tool prints** (`shown`, `print_lines`): an input's bytes in a message to a terminal or a CI log, its
// control bytes - C0, 0x7f, C1 - and any byte of no well-formed UTF-8 sequence written `\xHH`, as git's words are:
// a file's name from a downloaded pack never colors, moves or clears what the developer reads.
// And two rules for what a tool is handed: **a name inside a folder** (`name_inside`) - what sheetc's
// imagePath and svgc's list lines must be - and **a whole number in a range** (`whole_number`) - every numeric option.
// Header-only: each tool is its own executable.

#pragma once

#include "pyco_base.h"
#include <stdio.h>
#include <string.h>

namespace pyco
{
    namespace tools
    {
        // C++ keywords a generated identifier may collide with. Tabler alone has three icons named so - explicit,
        // switch and template.
        inline constexpr const char *KEYWORDS[] = {
            "alignas",
            "alignof",
            "and",
            "and_eq",
            "asm",
            "auto",
            "bitand",
            "bitor",
            "bool",
            "break",
            "case",
            "catch",
            "char",
            "char8_t",
            "char16_t",
            "char32_t",
            "class",
            "compl",
            "concept",
            "const",
            "consteval",
            "constexpr",
            "constinit",
            "const_cast",
            "continue",
            "co_await",
            "co_return",
            "co_yield",
            "decltype",
            "default",
            "delete",
            "do",
            "double",
            "dynamic_cast",
            "else",
            "enum",
            "explicit",
            "export",
            "extern",
            "false",
            "float",
            "for",
            "friend",
            "goto",
            "if",
            "inline",
            "int",
            "long",
            "mutable",
            "namespace",
            "new",
            "noexcept",
            "not",
            "not_eq",
            "nullptr",
            "operator",
            "or",
            "or_eq",
            "private",
            "protected",
            "public",
            "register",
            "reinterpret_cast",
            "requires",
            "return",
            "short",
            "signed",
            "sizeof",
            "static",
            "static_assert",
            "static_cast",
            "struct",
            "switch",
            "template",
            "this",
            "thread_local",
            "throw",
            "true",
            "try",
            "typedef",
            "typeid",
            "typename",
            "union",
            "unsigned",
            "using",
            "virtual",
            "void",
            "volatile",
            "wchar_t",
            "while",
            "xor",
            "xor_eq",
        };

        inline bool is_keyword(const char *word)
        {
            for (uint32_t index = 0; index < PYCO_COUNT_OF(KEYWORDS); index++)
            {
                if (strcmp(word, KEYWORDS[index]) == 0)
                {
                    return true;
                }
            }
            return false;
        }

        // `length` bytes as a string literal's contents, appended to `out` (the caller writes the quotes). -> false
        // where its room was refused: the caller writes no file. The `??` guard sees the bytes given alone:
        // a caller's own text ending in `?` before them is the caller's to break - every caller here writes a `"`.
        inline bool literal_append(list_t<char> *out, const char *bytes, size_t length)
        {
            if (length > UINT32_MAX / 4 || !list_reserve_more(out, (uint32_t)(4 * length + 1))) // each byte four at most
            {
                return false;
            }
            for (size_t index = 0; index < length; index++)
            {
                uint8_t byte = (uint8_t)bytes[index];
                char *at = out->data + out->length;
                uint32_t written = 0;
                if (byte == '"' || byte == '\\')
                {
                    at[written++] = '\\';
                    at[written++] = (char)byte;
                }
                else if (byte == '?' && index > 0 && bytes[index - 1] == '?')
                {
                    at[written++] = '\\';
                    at[written++] = '?';
                }
                else if (byte < 0x20 || byte >= 0x7f)
                {
                    at[written++] = '\\';
                    at[written++] = (char)('0' + (byte >> 6));
                    at[written++] = (char)('0' + ((byte >> 3) & 7));
                    at[written++] = (char)('0' + (byte & 7));
                }
                else
                {
                    at[written++] = (char)byte;
                }
                out->length += written;
            }
            out->data[out->length] = 0; // reserved: the text stays terminated as the tools' own appends keep it
            return true;
        }

        // `length` bytes as a `//` comment's text, appended to `out`: every control byte and every backslash `?`, and a
        // `?` that would follow a `?` written `_`, so no splice and no trigraph forms whatever follows the text. -> false
        // where its room was refused.
        inline bool comment_append(list_t<char> *out, const char *bytes, size_t length)
        {
            if (length >= UINT32_MAX || !list_reserve_more(out, (uint32_t)length + 1))
            {
                return false;
            }
            char before = out->length > 0 ? out->data[out->length - 1] : 0;
            string_to_comment(bytes, length, before, out->data + out->length, (size_t)(out->capacity - out->length)); // the room just reserved
            out->length += (uint32_t)length;
            return true;
        }

        // Whether `name` may be written as an identifier as it is.
        inline bool identifier_valid(const char *name)
        {
            bool letter = (name[0] >= 'A' && name[0] <= 'Z') || (name[0] >= 'a' && name[0] <= 'z') || name[0] == '_';
            if (!letter)
            {
                return false;
            }
            if (name[0] == '_' && name[1] >= 'A' && name[1] <= 'Z')
            {
                return false; // the implementation's: `_Upper`
            }
            for (const char *at = name + 1; *at; at++)
            {
                bool word = (*at >= 'A' && *at <= 'Z') || (*at >= 'a' && *at <= 'z') || (*at >= '0' && *at <= '9') || *at == '_';
                if (!word || (*at == '_' && at[-1] == '_'))
                {
                    return false; // ... or no word at all, or the implementation's: `__` anywhere
                }
            }
            return !is_keyword(name);
        }

        // Whether `name` may be written as a namespace as it is: identifiers joined by `::` (`pyco::_builtin_icons`,
        // pyco base's own built-in icons), each one `identifier_valid`, none empty.
        inline bool namespace_valid(const char *name)
        {
            char component[256];
            for (const char *at = name;;)
            {
                const char *end = strstr(at, "::");
                size_t length = end ? (size_t)(end - at) : strlen(at);
                if (length == 0 || length >= sizeof(component))
                {
                    return false;
                }
                memcpy(component, at, length);
                component[length] = 0;
                if (!identifier_valid(component))
                {
                    return false;
                }
                if (!end)
                {
                    return true;
                }
                at = end + 2;
            }
        }

        // **A well-formed UTF-8 sequence's length** at `bytes`, `available` of them: 1 to 4 by the Unicode standard's
        // table (3-7) - no overlong form, no surrogate, nothing past U+10FFFF - or 0 for none.
        inline uint32_t utf8_sequence(const uint8_t *bytes, size_t available)
        {
            uint8_t lead = bytes[0];
            if (lead < 0x80)
            {
                return 1;
            }
            uint32_t length = lead >= 0xc2 && lead <= 0xdf ? 2 : lead >= 0xe0 && lead <= 0xef ? 3
                                                             : lead >= 0xf0 && lead <= 0xf4   ? 4
                                                                                              : 0;
            uint8_t second_low = lead == 0xe0 ? 0xa0 : lead == 0xf0 ? 0x90
                                                                    : 0x80;
            uint8_t second_high = lead == 0xed ? 0x9f : lead == 0xf4 ? 0x8f
                                                                     : 0xbf;
            if (length == 0 || available < length || bytes[1] < second_low || bytes[1] > second_high)
            {
                return 0;
            }
            for (uint32_t index = 2; index < length; index++)
            {
                if (bytes[index] < 0x80 || bytes[index] > 0xbf)
                {
                    return 0;
                }
            }
            return length;
        }

        // `length` bytes as a message may print them, into `out` (`capacity` > 0): a well-formed UTF-8 sequence as it is
        // - but U+0080-U+009F's, the C1 controls - a backslash `\\`, and every other byte that is a control or of no
        // well-formed sequence `\xHH`. Cut at `capacity` back to a sequence's start, never inside one or an escape;
        // always terminated. -> `out`.
        inline const char *printable(const char *bytes, size_t length, char *out, size_t capacity)
        {
            static const char HEX[] = "0123456789abcdef";
            const uint8_t *source = (const uint8_t *)bytes;
            size_t written = 0;
            for (size_t index = 0; index < length;)
            {
                uint32_t sequence = utf8_sequence(source + index, length - index);
                bool escaped = sequence == 0 || (sequence == 1 && (source[index] < 0x20 || source[index] == 0x7f)) || (sequence == 2 && source[index] == 0xc2 && source[index + 1] < 0xa0);
                uint32_t taken = sequence ? sequence : 1;
                size_t size = escaped ? 4 * (size_t)taken : source[index] == '\\' ? 2
                                                                                  : taken;
                if (written + size >= capacity)
                {
                    break;
                }
                for (uint32_t byte = 0; byte < taken; byte++)
                {
                    uint8_t value = source[index + byte];
                    if (escaped)
                    {
                        out[written++] = '\\';
                        out[written++] = 'x';
                        out[written++] = HEX[value >> 4];
                        out[written++] = HEX[value & 15];
                    }
                    else
                    {
                        if (value == '\\')
                        {
                            out[written++] = '\\';
                        }
                        out[written++] = (char)value;
                    }
                }
                index += taken;
            }
            out[written] = 0;
            return out;
        }

        // **An input's bytes for a message**, printable: one of eight buffers in turn, so one message may name several
        // (a tool's own thread; each holds a path of MAXIMUM_PATH bytes all escaped).
        inline const char *shown_bytes(const char *bytes, size_t length)
        {
            static thread_local char buffers[8][4 * filesystem::MAXIMUM_PATH + 1];
            static thread_local uint32_t next;
            char *out = buffers[next++ % 8];
            return printable(bytes ? bytes : "", bytes ? length : 0, out, sizeof(buffers[0]));
        }

        inline const char *shown(const char *text) { return shown_bytes(text, text ? strlen(text) : 0); }

        // A reader's messages - a line each, `name:line:column: error: ...` - each line printable and ended by its own
        // newline: the lines stay lines, and a name inside one prints nothing raw.
        inline void print_lines(FILE *file, const char *text)
        {
            for (const char *line = text ? text : ""; *line;)
            {
                size_t length = strcspn(line, "\n");
                fprintf(file, "%s\n", shown_bytes(line, length));
                line += length;
                line += *line == '\n' ? 1 : 0;
            }
        }

        // **A name lexically inside the folder it is joined to**: no drive (`x:`), and no component that
        // is empty or `..` - split at `/` and `\` alike. An empty component is what refuses an empty name, an absolute
        // path and a rooted one (`/x`, `\x`: their first component is empty), so there is no separate test for those.
        // Split at both, a file written on Windows (`sub\..\x`) is read as it was meant, and on macOS and Linux a name
        // holding `\..\` or `x:` is refused rather than read: stricter than the platform needs. It asks the name's bytes
        // alone, and nothing on the disk. sheetc's imagePath and svgc's list lines ask it.
        inline bool name_inside(const char *name)
        {
            if (!name || (name[0] && name[1] == ':'))
            {
                return false;
            }
            for (const char *component = name;;)
            {
                size_t length = strcspn(component, "/\\");
                if (length == 0 || (length == 2 && component[0] == '.' && component[1] == '.'))
                {
                    return false;
                }
                component += length;
                if (!*component)
                {
                    return true;
                }
                component++;
            }
        }

        // **An icon's or a preview cell's side at most, in pixels**: what `--size` may ask of svgc and
        // sheetc - a 4096 x 4096 mask is 16 MB, and an icon is drawn far smaller.
        constexpr uint32_t SIZE_MAXIMUM = 4096;

        // **A sheet's side at most**: the texture side every SDL_GPU backend guarantees, which the
        // software renderer's surface keeps to too. A sheet is made to be one texture, so a side past it is refused -
        // asked in 64 bits before the tile that would pass it is drawn.
        constexpr uint32_t SHEET_SIDE_MAXIMUM = ui::SOFTWARE_SURFACE_MAXIMUM;

        // **A whole number from `minimum` to `maximum`**: decimal digits alone - no sign, no space, no
        // trailing byte - read in 64 bits and refused past `maximum` before it can wrap. `atoi` took `-1` for UINT32_MAX and
        // `12abc` for 12.
        // `length` bytes of `text`, read in place: a part of an argument (`--tile`'s `W` in `WxH`) needs no copy.
        inline bool whole_number(const char *text, size_t length, uint32_t minimum, uint32_t maximum, uint32_t *out)
        {
            if (!text || length == 0)
            {
                return false;
            }
            uint64_t value = 0;
            for (size_t index = 0; index < length; index++)
            {
                if (text[index] < '0' || text[index] > '9')
                {
                    return false;
                }
                value = value * 10 + (uint64_t)(text[index] - '0');
                if (value > maximum)
                {
                    return false;
                }
            }
            if (value < minimum)
            {
                return false;
            }
            *out = (uint32_t)value;
            return true;
        }

        inline bool whole_number(const char *text, uint32_t minimum, uint32_t maximum, uint32_t *out) { return text && whole_number(text, strlen(text), minimum, maximum, out); }
    } // namespace tools
} // namespace pyco
