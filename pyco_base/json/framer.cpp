// framer.cpp - a stream of messages cut into messages, and a message framed going out, with no
// JSON parsed: a raw newline cannot occur in JSON text (RFC 8259 section 7), so in `lines` a line
// is a message, and in `content_length` LSP's header says how long the body is.
//
// The bytes fed wait in one buffer; a take hands out a span of it and marks what it handed out or
// passed over as consumed, and the next feed or take moves what is left to the front - which is the
// span's lifetime. A message past the bound is never held: once the framer knows it is one, its
// bytes are passed over as they come, in take for what is already here and in feed for the rest.

#include "internal.h"

namespace pyco
{
    namespace json
    {
        static uint32_t _bound(const framer_t &framer)
        {
            return framer.maximum_message_bytes ? framer.maximum_message_bytes : MAXIMUM_MESSAGE_BYTES;
        }

        static taken_t _fail(framer_t *framer, const char *failure)
        {
            if (!framer->failed)
            {
                framer->failed = true;
                framer->failure = failure;
            }
            return taken_t::failed;
        }

        // What was handed out or passed over leaves the buffer; what is left moves to its front.
        static void _compact(framer_t *framer)
        {
            if (framer->_consumed == 0)
            {
                return;
            }
            uint32_t left = framer->_bytes.length - framer->_consumed;
            memmove(framer->_bytes.data, framer->_bytes.data + framer->_consumed, left);
            framer->_bytes.length = left;
            framer->_consumed = 0;
        }

        void init(allocator_t *allocator, framer_t *framer, const framer_options_t &options)
        {
            destroy(framer);
            list_init(&framer->_bytes, allocator ? allocator : allocator_default());
            framer->framing = options.framing;
            framer->maximum_message_bytes = options.maximum_message_bytes ? options.maximum_message_bytes : MAXIMUM_MESSAGE_BYTES;
        }

        void destroy(framer_t *framer)
        {
            list_free(&framer->_bytes);
            *framer = {};
        }

        bool feed(framer_t *framer, const void *bytes, size_t length)
        {
            if (framer->failed)
            {
                return false;
            }
            if (framer->_ended)
            {
                _fail(framer, "fed after end_input");
                return false;
            }
            _compact(framer);
            const char *piece = (const char *)bytes;
            // The rest of a message past the bound, dropped as it comes rather than held.
            if (framer->_skipping)
            {
                size_t passed = (size_t)minimum<uint64_t>(framer->_skipping, length);
                piece += passed;
                length -= passed;
                framer->_skipping -= passed;
            }
            if (framer->_dropping && length > 0)
            {
                const char *newline = (const char *)memchr(piece, '\n', length);
                if (!newline)
                {
                    return true;
                }
                length -= (size_t)(newline + 1 - piece);
                piece = newline + 1;
                framer->_dropping = false;
            }
            if (length == 0)
            {
                return true;
            }
            if ((uint64_t)framer->_bytes.length + length > (uint64_t)UINT32_MAX - 1)
            {
                _fail(framer, "fed past what a framer holds: take after every feed");
                return false;
            }
            if (!list_reserve_more(&framer->_bytes, (uint32_t)length))
            {
                _fail(framer, "the room for what was fed was refused"); // the framer's latch, the app's to log, as every failure here
                return false;
            }
            memcpy(framer->_bytes.data + framer->_bytes.length, piece, length);
            framer->_bytes.length += (uint32_t)length;
            return true;
        }

        // ---- lines ---------------------------------------------------------------------------------

        static taken_t _take_line(framer_t *framer, string_t *message)
        {
            uint32_t bound = _bound(*framer);
            for (;;)
            {
                char *start = framer->_bytes.data + framer->_consumed;
                uint32_t available = framer->_bytes.length - framer->_consumed;
                if (framer->_dropping)
                {
                    return taken_t::none; // the line's rest is passed over by feed
                }
                const char *newline = available > framer->_searched ? (const char *)memchr(start + framer->_searched, '\n', available - framer->_searched) : nullptr;
                uint32_t end = 0;
                if (newline)
                {
                    end = (uint32_t)(newline - start);
                }
                else if (framer->_ended && available > 0)
                {
                    end = available; // the last line, with no newline after it
                }
                else
                {
                    // Past the bound with its end not here: passed over, and its rest never held. One
                    // byte of slack, for the '\r' that may still come before the newline.
                    if ((uint64_t)available > (uint64_t)bound + 1)
                    {
                        framer->dropped++;
                        framer->_dropping = true;
                        framer->_consumed += available;
                        framer->_searched = 0;
                        return taken_t::dropped;
                    }
                    framer->_searched = available; // so a long line is searched once, not once a feed
                    return taken_t::none;
                }
                uint32_t length = end;
                if (length > 0 && start[length - 1] == '\r')
                {
                    length--;
                }
                framer->_consumed += minimum(end + 1, available);
                framer->_searched = 0;
                if (length == 0)
                {
                    continue; // an empty line is no message
                }
                if (length > bound)
                {
                    framer->dropped++;
                    return taken_t::dropped;
                }
                *message = {start, length};
                return taken_t::message;
            }
        }

        // ---- content_length ------------------------------------------------------------------------

        // An HTTP field name, compared without case: "Content-Length" is "content-length".
        static bool _name_is(const char *name, uint32_t length, const char *wanted)
        {
            uint32_t wanted_length = (uint32_t)strlen(wanted);
            if (length != wanted_length)
            {
                return false;
            }
            for (uint32_t index = 0; index < length; index++)
            {
                char character = name[index];
                if (character >= 'A' && character <= 'Z')
                {
                    character = (char)(character - 'A' + 'a');
                }
                if (character != wanted[index])
                {
                    return false;
                }
            }
            return true;
        }

        // The value of a Content-Length line: digits, with spaces or tabs about them. False when it
        // is anything else or past 64 bits.
        static bool _length_value(const char *value, const char *end, uint64_t *length)
        {
            while (value < end && (*value == ' ' || *value == '\t'))
            {
                value++;
            }
            while (end > value && (end[-1] == ' ' || end[-1] == '\t'))
            {
                end--;
            }
            if (value == end)
            {
                return false;
            }
            uint64_t result = 0;
            for (; value < end; value++)
            {
                if (*value < '0' || *value > '9')
                {
                    return false;
                }
                uint64_t digit = (uint64_t)(*value - '0');
                if (result > (UINT64_MAX - digit) / 10)
                {
                    return false;
                }
                result = result * 10 + digit;
            }
            *length = result;
            return true;
        }

        static taken_t _take_framed(framer_t *framer, string_t *message)
        {
            uint32_t bound = _bound(*framer);
            for (;;)
            {
                char *start = framer->_bytes.data + framer->_consumed;
                uint32_t available = framer->_bytes.length - framer->_consumed;
                if (framer->_skipping)
                {
                    uint32_t passed = (uint32_t)minimum<uint64_t>(framer->_skipping, available);
                    framer->_consumed += passed;
                    framer->_skipping -= passed;
                    if (framer->_skipping)
                    {
                        return framer->_ended ? _fail(framer, "the input ended inside a message") : taken_t::none;
                    }
                    continue;
                }
                if (framer->_in_body)
                {
                    if (available < framer->_length)
                    {
                        return framer->_ended ? _fail(framer, "the input ended inside a message") : taken_t::none;
                    }
                    *message = {start, (uint32_t)framer->_length};
                    framer->_consumed += (uint32_t)framer->_length;
                    framer->_in_body = false;
                    framer->_has_length = false;
                    framer->_length = 0;
                    return taken_t::message;
                }
                // A header line.
                const char *newline = (const char *)memchr(start, '\n', minimum(available, MAXIMUM_HEADER_BYTES + 1));
                if (!newline)
                {
                    if (available > MAXIMUM_HEADER_BYTES)
                    {
                        return _fail(framer, "an LSP header line longer than MAXIMUM_HEADER_BYTES");
                    }
                    if (framer->_ended && (available > 0 || framer->_has_length))
                    {
                        return _fail(framer, "the input ended inside a message");
                    }
                    return taken_t::none;
                }
                uint32_t end = (uint32_t)(newline - start);
                uint32_t length = end;
                if (length > 0 && start[length - 1] == '\r')
                {
                    length--;
                }
                framer->_consumed += end + 1;
                if (length == 0)
                {
                    // The header's end: the body follows, or, past the bound, is passed over.
                    if (!framer->_has_length)
                    {
                        return _fail(framer, "an LSP header with no Content-Length");
                    }
                    if (framer->_length > bound)
                    {
                        framer->dropped++;
                        framer->_skipping = framer->_length;
                        framer->_has_length = false;
                        framer->_length = 0;
                        return taken_t::dropped;
                    }
                    framer->_in_body = true;
                    continue;
                }
                const char *colon = (const char *)memchr(start, ':', length);
                if (!colon)
                {
                    return _fail(framer, "an LSP header line with no ':'");
                }
                if (_name_is(start, (uint32_t)(colon - start), "content-length"))
                {
                    if (framer->_has_length)
                    {
                        return _fail(framer, "an LSP header with Content-Length twice");
                    }
                    if (!_length_value(colon + 1, start + length, &framer->_length))
                    {
                        return _fail(framer, "an LSP header whose Content-Length is not a length");
                    }
                    framer->_has_length = true;
                }
                // Every other header line - Content-Type, the only other LSP names - is passed over.
            }
        }

        taken_t take(framer_t *framer, string_t *message)
        {
            if (framer->failed)
            {
                return taken_t::failed;
            }
            _compact(framer);
            switch (framer->framing)
            {
            case framing_t::lines:
                return _take_line(framer, message);
            case framing_t::content_length:
                return _take_framed(framer, message);
            }
            return taken_t::none;
        }

        void end_input(framer_t *framer)
        {
            framer->_ended = true;
        }

        // ---- going out -----------------------------------------------------------------------------

        bool frame(framing_t framing, string_t message, frame_t *out)
        {
            *out = {};
            out->after = "";
            switch (framing)
            {
            case framing_t::lines:
                if (message.length == 0 || memchr(message.data, '\n', message.length))
                {
                    return false; // a line would end inside it, or be empty, which is no message
                }
                out->after = "\n";
                out->after_length = 1;
                return true;
            case framing_t::content_length:
                out->before_length = (uint32_t)snprintf(out->before, sizeof(out->before), "Content-Length: %u\r\n\r\n", message.length);
                return true;
            }
            return false;
        }
    } // namespace json
} // namespace pyco
