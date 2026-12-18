// hashing.cpp - xxHash64, wyhash, CRC-32, SHA-256, the digests and the streaming hasher.

#include "internal.h"

namespace pyco
{
    uint64_t hash_fnv1a_64(const void *data, size_t size) { return hash_fnv1a_64((const char *)data, size); }
    uint32_t hash_fnv1a_32(const void *data, size_t size) { return hash_fnv1a_32((const char *)data, size); }

    static uint64_t _read_uint64_le(const uint8_t *bytes)
    {
        uint64_t value;
        memcpy(&value, bytes, 8);
#if defined(__BIG_ENDIAN__) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
        value = __builtin_bswap64(value);
#endif
        return value;
    }

    static uint32_t _read_uint32_le(const uint8_t *bytes)
    {
        uint32_t value;
        memcpy(&value, bytes, 4);
#if defined(__BIG_ENDIAN__) || (defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
        value = __builtin_bswap32(value);
#endif
        return value;
    }

    static uint32_t _read_uint32_be(const uint8_t *bytes) { return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) | ((uint32_t)bytes[2] << 8) | (uint32_t)bytes[3]; }

    static uint64_t _rotate_left_64(uint64_t value, uint32_t bits) { return (value << bits) | (value >> (64 - bits)); }
    static uint32_t _rotate_right_32(uint32_t value, uint32_t bits) { return (value >> bits) | (value << (32 - bits)); }

    // ---- xxHash64 --------------------------------------------------------------------------

    constexpr uint64_t XXHASH_PRIME_1 = 0x9E3779B185EBCA87ull;
    constexpr uint64_t XXHASH_PRIME_2 = 0xC2B2AE3D27D4EB4Full;
    constexpr uint64_t XXHASH_PRIME_3 = 0x165667B19E3779F9ull;
    constexpr uint64_t XXHASH_PRIME_4 = 0x85EBCA77C2B2AE63ull;
    constexpr uint64_t XXHASH_PRIME_5 = 0x27D4EB2F165667C5ull;

    static uint64_t _xxhash_round(uint64_t accumulator, uint64_t input)
    {
        accumulator += input * XXHASH_PRIME_2;
        accumulator = _rotate_left_64(accumulator, 31);
        return accumulator * XXHASH_PRIME_1;
    }

    static uint64_t _xxhash_merge(uint64_t hash, uint64_t lane)
    {
        hash ^= _xxhash_round(0, lane);
        return hash * XXHASH_PRIME_1 + XXHASH_PRIME_4;
    }

    static void _xxhash_begin(uint64_t *lanes, uint64_t seed)
    {
        lanes[0] = seed + XXHASH_PRIME_1 + XXHASH_PRIME_2;
        lanes[1] = seed + XXHASH_PRIME_2;
        lanes[2] = seed;
        lanes[3] = seed - XXHASH_PRIME_1;
    }

    static void _xxhash_stripe(uint64_t *lanes, const uint8_t *bytes) // 32 bytes
    {
        lanes[0] = _xxhash_round(lanes[0], _read_uint64_le(bytes));
        lanes[1] = _xxhash_round(lanes[1], _read_uint64_le(bytes + 8));
        lanes[2] = _xxhash_round(lanes[2], _read_uint64_le(bytes + 16));
        lanes[3] = _xxhash_round(lanes[3], _read_uint64_le(bytes + 24));
    }

    // The tail (fewer than 32 bytes) and the avalanche; `total` is the whole input's length.
    static uint64_t _xxhash_end(const uint64_t *lanes, uint64_t seed, uint64_t total, const uint8_t *bytes, size_t remaining)
    {
        uint64_t hash;
        if (total >= 32)
        {
            hash = _rotate_left_64(lanes[0], 1) + _rotate_left_64(lanes[1], 7) + _rotate_left_64(lanes[2], 12) + _rotate_left_64(lanes[3], 18);
            hash = _xxhash_merge(hash, lanes[0]);
            hash = _xxhash_merge(hash, lanes[1]);
            hash = _xxhash_merge(hash, lanes[2]);
            hash = _xxhash_merge(hash, lanes[3]);
        }
        else
        {
            hash = seed + XXHASH_PRIME_5;
        }
        hash += total;
        while (remaining >= 8)
        {
            hash ^= _xxhash_round(0, _read_uint64_le(bytes));
            hash = _rotate_left_64(hash, 27) * XXHASH_PRIME_1 + XXHASH_PRIME_4;
            bytes += 8;
            remaining -= 8;
        }
        if (remaining >= 4)
        {
            hash ^= (uint64_t)_read_uint32_le(bytes) * XXHASH_PRIME_1;
            hash = _rotate_left_64(hash, 23) * XXHASH_PRIME_2 + XXHASH_PRIME_3;
            bytes += 4;
            remaining -= 4;
        }
        while (remaining > 0)
        {
            hash ^= (uint64_t)*bytes * XXHASH_PRIME_5;
            hash = _rotate_left_64(hash, 11) * XXHASH_PRIME_1;
            bytes++;
            remaining--;
        }
        hash ^= hash >> 33;
        hash *= XXHASH_PRIME_2;
        hash ^= hash >> 29;
        hash *= XXHASH_PRIME_3;
        hash ^= hash >> 32;
        return hash;
    }

    uint64_t hash_xxhash_64(const void *data, size_t size, uint64_t seed)
    {
        const uint8_t *bytes = (const uint8_t *)data;
        uint64_t lanes[4];
        _xxhash_begin(lanes, seed);
        size_t remaining = size;
        while (remaining >= 32)
        {
            _xxhash_stripe(lanes, bytes);
            bytes += 32;
            remaining -= 32;
        }
        return _xxhash_end(lanes, seed, size, bytes, remaining);
    }

    // ---- wyhash (final v4.3, public domain, default secret) --------------------------------

    constexpr uint64_t WYHASH_SECRET[4] = {0x2d358dccaa6c78a5ull, 0x8bb84b93962eacc9ull, 0x4b33a62ed433d4a3ull, 0x4d5a2da51de1aa47ull};

    static uint64_t _wyhash_mix(uint64_t first, uint64_t second)
    {
        first = _multiply_128(first, second, &second);
        return first ^ second;
    }

    static uint64_t _wyhash_read_3(const uint8_t *bytes, size_t length) { return ((uint64_t)bytes[0] << 16) | ((uint64_t)bytes[length >> 1] << 8) | bytes[length - 1]; }

    static void _wyhash_block(uint64_t *state, const uint8_t *bytes) // 48 bytes; state: seed, see1, see2
    {
        state[0] = _wyhash_mix(_read_uint64_le(bytes) ^ WYHASH_SECRET[1], _read_uint64_le(bytes + 8) ^ state[0]);
        state[1] = _wyhash_mix(_read_uint64_le(bytes + 16) ^ WYHASH_SECRET[2], _read_uint64_le(bytes + 24) ^ state[1]);
        state[2] = _wyhash_mix(_read_uint64_le(bytes + 32) ^ WYHASH_SECRET[3], _read_uint64_le(bytes + 40) ^ state[2]);
    }

    static uint64_t _wyhash_seed(uint64_t seed) { return seed ^ _wyhash_mix(seed ^ WYHASH_SECRET[0], WYHASH_SECRET[1]); }

    // The end of the algorithm. `seed` has absorbed every 48-byte block (and see1 / see2 when
    // there were any), `bytes` / `remaining` are what is left after them (fewer than 48),
    // `last_16` the input's final 16 bytes, `total` its length. For total <= 16 `bytes` is the
    // whole input.
    static uint64_t _wyhash_end(uint64_t seed, const uint8_t *bytes, size_t remaining, const uint8_t *last_16, uint64_t total)
    {
        uint64_t a;
        uint64_t b;
        if (total <= 16)
        {
            if (total >= 4)
            {
                a = ((uint64_t)_read_uint32_le(bytes) << 32) | _read_uint32_le(bytes + ((total >> 3) << 2));
                b = ((uint64_t)_read_uint32_le(bytes + total - 4) << 32) | _read_uint32_le(bytes + total - 4 - ((total >> 3) << 2));
            }
            else if (total > 0)
            {
                a = _wyhash_read_3(bytes, total);
                b = 0;
            }
            else
            {
                a = 0;
                b = 0;
            }
        }
        else
        {
            while (remaining > 16)
            {
                seed = _wyhash_mix(_read_uint64_le(bytes) ^ WYHASH_SECRET[1], _read_uint64_le(bytes + 8) ^ seed);
                bytes += 16;
                remaining -= 16;
            }
            a = _read_uint64_le(last_16);
            b = _read_uint64_le(last_16 + 8);
        }
        a ^= WYHASH_SECRET[1];
        b ^= seed;
        a = _multiply_128(a, b, &b);
        return _wyhash_mix(a ^ WYHASH_SECRET[0] ^ total, b ^ WYHASH_SECRET[1]);
    }

    uint64_t hash_wyhash_64(const void *data, size_t size, uint64_t seed)
    {
        const uint8_t *bytes = (const uint8_t *)data;
        uint64_t state[3] = {_wyhash_seed(seed), 0, 0};
        size_t remaining = size;
        if (remaining >= 48)
        {
            state[1] = state[0];
            state[2] = state[0];
            while (remaining >= 48)
            {
                _wyhash_block(state, bytes);
                bytes += 48;
                remaining -= 48;
            }
            state[0] ^= state[1] ^ state[2];
        }
        const uint8_t *last_16 = size >= 16 ? (const uint8_t *)data + size - 16 : bytes;
        return _wyhash_end(state[0], bytes, remaining, last_16, size);
    }

    // ---- CRC-32 (IEEE 802.3, reflected, polynomial 0xEDB88320) -------------------------------

    struct crc32_table_t
    {
        uint32_t entries[256];
    };

    static constexpr crc32_table_t _crc32_make_table()
    {
        crc32_table_t table = {};
        for (uint32_t entry_index = 0; entry_index < 256; entry_index++)
        {
            uint32_t value = entry_index;
            for (uint32_t bit = 0; bit < 8; bit++)
            {
                value = (value & 1) ? (value >> 1) ^ 0xEDB88320u : value >> 1;
            }
            table.entries[entry_index] = value;
        }
        return table;
    }

    constexpr crc32_table_t CRC32_TABLE = _crc32_make_table();

    uint32_t hash_crc32(const void *data, size_t size, uint32_t previous)
    {
        const uint8_t *bytes = (const uint8_t *)data;
        uint32_t crc = ~previous;
        for (size_t byte_index = 0; byte_index < size; byte_index++)
        {
            crc = CRC32_TABLE.entries[(crc ^ bytes[byte_index]) & 0xFF] ^ (crc >> 8);
        }
        return ~crc;
    }

    // ---- SHA-256 (FIPS 180-4) --------------------------------------------------------------

    constexpr uint32_t SHA256_ROUND_CONSTANTS[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

    static void _sha256_begin(uint32_t *state)
    {
        state[0] = 0x6a09e667;
        state[1] = 0xbb67ae85;
        state[2] = 0x3c6ef372;
        state[3] = 0xa54ff53a;
        state[4] = 0x510e527f;
        state[5] = 0x9b05688c;
        state[6] = 0x1f83d9ab;
        state[7] = 0x5be0cd19;
    }

    static void _sha256_block(uint32_t *state, const uint8_t *block) // 64 bytes
    {
        uint32_t schedule[64];
        for (uint32_t word_index = 0; word_index < 16; word_index++)
        {
            schedule[word_index] = _read_uint32_be(block + word_index * 4);
        }
        for (uint32_t word_index = 16; word_index < 64; word_index++)
        {
            uint32_t small_0 = _rotate_right_32(schedule[word_index - 15], 7) ^ _rotate_right_32(schedule[word_index - 15], 18) ^ (schedule[word_index - 15] >> 3);
            uint32_t small_1 = _rotate_right_32(schedule[word_index - 2], 17) ^ _rotate_right_32(schedule[word_index - 2], 19) ^ (schedule[word_index - 2] >> 10);
            schedule[word_index] = schedule[word_index - 16] + small_0 + schedule[word_index - 7] + small_1;
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3], e = state[4], f = state[5], g = state[6], h = state[7];
        for (uint32_t round = 0; round < 64; round++)
        {
            uint32_t big_1 = _rotate_right_32(e, 6) ^ _rotate_right_32(e, 11) ^ _rotate_right_32(e, 25);
            uint32_t choose = (e & f) ^ (~e & g);
            uint32_t temporary_1 = h + big_1 + choose + SHA256_ROUND_CONSTANTS[round] + schedule[round];
            uint32_t big_0 = _rotate_right_32(a, 2) ^ _rotate_right_32(a, 13) ^ _rotate_right_32(a, 22);
            uint32_t majority = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temporary_2 = big_0 + majority;
            h = g;
            g = f;
            f = e;
            e = d + temporary_1;
            d = c;
            c = b;
            b = a;
            a = temporary_1 + temporary_2;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
        state[5] += f;
        state[6] += g;
        state[7] += h;
    }

    // Pads the pending bytes (fewer than 64) with the total bit length and writes the digest.
    static void _sha256_end(uint32_t *state, uint8_t *pending, size_t pending_size, uint64_t total, uint8_t *out_bytes)
    {
        uint8_t block[128] = {};
        memcpy(block, pending, pending_size);
        block[pending_size] = 0x80;
        size_t block_count = pending_size + 1 + 8 <= 64 ? 1 : 2;
        uint64_t bit_length = total * 8;
        for (uint32_t byte_index = 0; byte_index < 8; byte_index++)
        {
            block[block_count * 64 - 1 - byte_index] = (uint8_t)(bit_length >> (byte_index * 8));
        }
        _sha256_block(state, block);
        if (block_count == 2)
        {
            _sha256_block(state, block + 64);
        }
        for (uint32_t word_index = 0; word_index < 8; word_index++)
        {
            out_bytes[word_index * 4 + 0] = (uint8_t)(state[word_index] >> 24);
            out_bytes[word_index * 4 + 1] = (uint8_t)(state[word_index] >> 16);
            out_bytes[word_index * 4 + 2] = (uint8_t)(state[word_index] >> 8);
            out_bytes[word_index * 4 + 3] = (uint8_t)state[word_index];
        }
    }

    sha256_t hash_sha256(const void *data, size_t size)
    {
        const uint8_t *bytes = (const uint8_t *)data;
        uint32_t state[8];
        _sha256_begin(state);
        size_t remaining = size;
        while (remaining >= 64)
        {
            _sha256_block(state, bytes);
            bytes += 64;
            remaining -= 64;
        }
        sha256_t digest;
        uint8_t pending[64];
        memcpy(pending, bytes, remaining);
        _sha256_end(state, pending, remaining, size, digest.bytes);
        return digest;
    }

    // ---- digests ---------------------------------------------------------------------------

    static digest_t _digest_from_uint32(uint32_t value)
    {
        digest_t digest = {};
        digest.size = 4;
        digest.bytes[0] = (uint8_t)(value >> 24);
        digest.bytes[1] = (uint8_t)(value >> 16);
        digest.bytes[2] = (uint8_t)(value >> 8);
        digest.bytes[3] = (uint8_t)value;
        return digest;
    }

    static digest_t _digest_from_uint64(uint64_t value)
    {
        digest_t digest = {};
        digest.size = 8;
        for (uint32_t byte_index = 0; byte_index < 8; byte_index++)
        {
            digest.bytes[byte_index] = (uint8_t)(value >> (56 - byte_index * 8));
        }
        return digest;
    }

    uint32_t digest_uint32(const digest_t &digest)
    {
        uint32_t value = 0;
        for (uint32_t byte_index = 0; byte_index < digest.size && byte_index < 4; byte_index++)
        {
            value = (value << 8) | digest.bytes[byte_index];
        }
        return value;
    }

    uint64_t digest_uint64(const digest_t &digest)
    {
        uint64_t value = 0;
        for (uint32_t byte_index = 0; byte_index < digest.size && byte_index < 8; byte_index++)
        {
            value = (value << 8) | digest.bytes[byte_index];
        }
        return value;
    }

    bool digest_equals(const digest_t &first, const digest_t &second) { return first.size == second.size && memcmp(first.bytes, second.bytes, first.size) == 0; }

    void digest_hex(const digest_t &digest, char *out, size_t out_size)
    {
        static const char DIGITS[] = "0123456789abcdef";
        size_t written = 0;
        for (uint32_t byte_index = 0; byte_index < digest.size && written + 2 < out_size; byte_index++)
        {
            out[written++] = DIGITS[digest.bytes[byte_index] >> 4];
            out[written++] = DIGITS[digest.bytes[byte_index] & 15];
        }
        if (out_size > 0)
        {
            out[written] = 0;
        }
    }

    // ---- streaming -------------------------------------------------------------------------

    static uint32_t _hasher_block_size(hash_function_t function)
    {
        switch (function)
        {
        case hash_function_t::xxhash_64:
            return 32;
        case hash_function_t::wyhash_64:
            return 48;
        case hash_function_t::sha256:
            return 64;
        case hash_function_t::fnv1a_64:
        case hash_function_t::fnv1a_32:
        case hash_function_t::crc32:
            break;
        }
        return 0; // byte-at-a-time: nothing pends
    }

    hasher_t hash_begin(hash_function_t function, uint64_t seed)
    {
        hasher_t hasher = {};
        hasher.function = function;
        hasher.begun = true;
        hasher.seed = seed;
        switch (function)
        {
        case hash_function_t::fnv1a_64:
            hasher.state[0] = 14695981039346656037ull;
            break;
        case hash_function_t::fnv1a_32:
            hasher.state[0] = 2166136261u;
            break;
        case hash_function_t::xxhash_64:
            _xxhash_begin(hasher.state, seed);
            break;
        case hash_function_t::wyhash_64:
            hasher.state[0] = _wyhash_seed(seed);
            break;
        case hash_function_t::crc32:
            hasher.state[0] = seed; // the previous value
            break;
        case hash_function_t::sha256:
        {
            uint32_t state[8];
            _sha256_begin(state);
            for (uint32_t word_index = 0; word_index < 8; word_index++)
            {
                hasher.state[word_index] = state[word_index];
            }
            break;
        }
        }
        return hasher;
    }

    static void _hasher_consume_block(hasher_t *hasher, const uint8_t *block)
    {
        switch (hasher->function)
        {
        case hash_function_t::xxhash_64:
            _xxhash_stripe(hasher->state, block);
            break;
        case hash_function_t::wyhash_64:
            if (hasher->state[3] == 0) // the first 48-byte block: see1 / see2 start from the seed
            {
                hasher->state[1] = hasher->state[0];
                hasher->state[2] = hasher->state[0];
                hasher->state[3] = 1;
            }
            _wyhash_block(hasher->state, block);
            break;
        case hash_function_t::sha256:
        {
            uint32_t state[8];
            for (uint32_t word_index = 0; word_index < 8; word_index++)
            {
                state[word_index] = (uint32_t)hasher->state[word_index];
            }
            _sha256_block(state, block);
            for (uint32_t word_index = 0; word_index < 8; word_index++)
            {
                hasher->state[word_index] = state[word_index];
            }
            break;
        }
        case hash_function_t::fnv1a_64:
        case hash_function_t::fnv1a_32:
        case hash_function_t::crc32:
            break;
        }
    }

    void hash_update(hasher_t *hasher, const void *data, size_t size)
    {
        if (!hasher->begun)
        {
            *hasher = hash_begin(hasher->function, hasher->seed);
        }
        const uint8_t *bytes = (const uint8_t *)data;
        switch (hasher->function)
        {
        case hash_function_t::fnv1a_64:
        {
            uint64_t hash = hasher->state[0];
            for (size_t byte_index = 0; byte_index < size; byte_index++)
            {
                hash ^= bytes[byte_index];
                hash *= 1099511628211ull;
            }
            hasher->state[0] = hash;
            break;
        }
        case hash_function_t::fnv1a_32:
        {
            uint32_t hash = (uint32_t)hasher->state[0];
            for (size_t byte_index = 0; byte_index < size; byte_index++)
            {
                hash ^= bytes[byte_index];
                hash *= 16777619u;
            }
            hasher->state[0] = hash;
            break;
        }
        case hash_function_t::crc32:
            hasher->state[0] = hash_crc32(bytes, size, (uint32_t)hasher->state[0]);
            break;
        case hash_function_t::xxhash_64:
        case hash_function_t::wyhash_64:
        case hash_function_t::sha256:
        {
            uint32_t block_size = _hasher_block_size(hasher->function);
            size_t remaining = size;
            while (remaining > 0)
            {
                size_t take = minimum((size_t)(block_size - hasher->block_size), remaining);
                memcpy(hasher->block + hasher->block_size, bytes, take);
                hasher->block_size += (uint32_t)take;
                bytes += take;
                remaining -= take;
                if (hasher->block_size == block_size)
                {
                    _hasher_consume_block(hasher, hasher->block);
                    hasher->block_size = 0;
                }
            }
            break;
        }
        }
        // wyhash reads the input's last 16 bytes back at the end
        if (hasher->function == hash_function_t::wyhash_64 && size > 0)
        {
            const uint8_t *input = (const uint8_t *)data;
            if (size >= 16)
            {
                memcpy(hasher->tail, input + size - 16, 16);
            }
            else
            {
                memmove(hasher->tail, hasher->tail + size, 16 - size);
                memcpy(hasher->tail + 16 - size, input, size);
            }
        }
        hasher->total += size;
    }

    digest_t hash_end(hasher_t *hasher)
    {
        if (!hasher->begun)
        {
            *hasher = hash_begin(hasher->function, hasher->seed);
        }
        digest_t digest = {};
        switch (hasher->function)
        {
        case hash_function_t::fnv1a_64:
            digest = _digest_from_uint64(hasher->state[0]);
            break;
        case hash_function_t::fnv1a_32:
            digest = _digest_from_uint32((uint32_t)hasher->state[0]);
            break;
        case hash_function_t::crc32:
            digest = _digest_from_uint32((uint32_t)hasher->state[0]);
            break;
        case hash_function_t::xxhash_64:
            digest = _digest_from_uint64(_xxhash_end(hasher->state, hasher->seed, hasher->total, hasher->block, hasher->block_size));
            break;
        case hash_function_t::wyhash_64:
        {
            uint64_t seed = hasher->state[0];
            if (hasher->state[3] != 0)
            {
                seed ^= hasher->state[1] ^ hasher->state[2];
            }
            digest = _digest_from_uint64(_wyhash_end(seed, hasher->block, hasher->block_size, hasher->tail, hasher->total));
            break;
        }
        case hash_function_t::sha256:
        {
            uint32_t state[8];
            for (uint32_t word_index = 0; word_index < 8; word_index++)
            {
                state[word_index] = (uint32_t)hasher->state[word_index];
            }
            digest.size = 32;
            _sha256_end(state, hasher->block, hasher->block_size, hasher->total, digest.bytes);
            break;
        }
        }
        hasher->begun = false;
        return digest;
    }

    // ============================================================================
    // math
    // ============================================================================

} // namespace pyco
