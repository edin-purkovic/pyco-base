// base64.cpp - the codec a bytes attribute is carried in: an encoder that writes straight into
// the caller's buffer, and a decoder that takes the rows of a block one at a time.

#include "internal.h"

namespace pyco
{
    namespace document
    {
        // ---- base64 -----------------------------------------------------------------------

        static const char BASE64_ALPHABET[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

        size_t _base64_encoded_length(size_t size) { return (size + 2) / 3 * 4; }

        void _base64_encode(const uint8_t *data, size_t size, char *out)
        {
            size_t written = 0;
            for (size_t byte_index = 0; byte_index < size; byte_index += 3)
            {
                uint32_t triple = (uint32_t)data[byte_index] << 16;
                if (byte_index + 1 < size)
                {
                    triple |= (uint32_t)data[byte_index + 1] << 8;
                }
                if (byte_index + 2 < size)
                {
                    triple |= (uint32_t)data[byte_index + 2];
                }
                out[written++] = BASE64_ALPHABET[(triple >> 18) & 63];
                out[written++] = BASE64_ALPHABET[(triple >> 12) & 63];
                out[written++] = byte_index + 1 < size ? BASE64_ALPHABET[(triple >> 6) & 63] : '=';
                out[written++] = byte_index + 2 < size ? BASE64_ALPHABET[triple & 63] : '=';
            }
        }

        static int32_t _base64_value(char character)
        {
            if (character >= 'A' && character <= 'Z')
            {
                return character - 'A';
            }
            if (character >= 'a' && character <= 'z')
            {
                return character - 'a' + 26;
            }
            if (character >= '0' && character <= '9')
            {
                return character - '0' + 52;
            }
            if (character == '+')
            {
                return 62;
            }
            if (character == '/')
            {
                return 63;
            }
            return -1;
        }

        void _base64_decode_chunk(_base64_decoder_t *decoder, const char *text, size_t length)
        {
            for (size_t character_index = 0; character_index < length; character_index++)
            {
                char character = text[character_index];
                if (character == ' ' || character == '\t' || character == '\r' || character == '\n')
                {
                    continue;
                }
                if (character == '=')
                {
                    decoder->padded = true;
                    continue;
                }
                int32_t value = _base64_value(character);
                if (value < 0 || decoder->padded)
                {
                    decoder->invalid = true;
                    return;
                }
                decoder->accumulator = (decoder->accumulator << 6) | (uint32_t)value;
                decoder->bits += 6;
                if (decoder->bits >= 8)
                {
                    decoder->bits -= 8;
                    if (decoder->out)
                    {
                        decoder->out[decoder->written] = (uint8_t)((decoder->accumulator >> decoder->bits) & 0xff);
                    }
                    decoder->written++;
                }
            }
        }
    } // namespace document
} // namespace pyco
