// buffer.cpp - the editing core's text store: a piece table over two
// immutable sources - the original text and an append-only add buffer - whose pieces live in a
// red-black tree of array nodes keyed by byte offset and augmented with the line feeds under
// each node. An edit copies only the bytes it inserts and touches O(log pieces) nodes; a line
// lookup walks the same path. One type serves a field's twenty characters and a code editor's
// fifty megabytes, so caret and undo maths exist once.

#include "internal.h"
#include <stdlib.h> // qsort
#include <string.h> // memcpy, memmove

namespace pyco
{
    namespace text
    {
        // ---- nodes -------------------------------------------------------------------------
        // Node 0 is the nil: zero bytes, zero feeds, black, and its links are never followed.
        // Free nodes are chained through `parent`.

        static piece_node_t *_node(buffer_t *buffer, uint32_t index) { return &buffer->nodes.data[index]; }
        static const piece_node_t *_node(const buffer_t &buffer, uint32_t index) { return &buffer.nodes.data[index]; }

        static const char *_source_bytes(const buffer_t &buffer, const piece_t &piece) { return piece.added ? buffer.add.data : buffer.original.data; }
        static const uint32_t *_source_feeds(const buffer_t &buffer, const piece_t &piece) { return piece.added ? buffer.add_feeds.data : buffer.original_feeds.data; }

        // Into room already had - the set's build or `_buffer_reserve` - so neither push is refused.
        static void _nodes_ready(buffer_t *buffer)
        {
            if (buffer->nodes.length)
            {
                return;
            }
            list_push_reserved(&buffer->nodes); // the nil
        }

        static uint32_t _new_node(buffer_t *buffer, const piece_t &piece)
        {
            _nodes_ready(buffer);
            uint32_t index = buffer->free_node;
            if (index)
            {
                buffer->free_node = buffer->nodes.data[index].parent;
            }
            else
            {
                index = buffer->nodes.length;
                list_push_reserved(&buffer->nodes);
            }
            piece_node_t *node = _node(buffer, index);
            *node = {};
            node->piece = piece;
            node->bytes = piece.length;
            node->feeds = piece.feeds;
            node->red = true;
            return index;
        }

        static void _free_node(buffer_t *buffer, uint32_t index)
        {
            piece_node_t *node = _node(buffer, index);
            *node = {};
            node->parent = buffer->free_node;
            buffer->free_node = index;
        }

        // The node's own totals from its children's: what every structural change restores.
        static void _update(buffer_t *buffer, uint32_t index)
        {
            piece_node_t *node = _node(buffer, index);
            const piece_node_t *left = _node(buffer, node->left);
            const piece_node_t *right = _node(buffer, node->right);
            node->bytes = node->piece.length + left->bytes + right->bytes;
            node->feeds = node->piece.feeds + left->feeds + right->feeds;
        }

        static void _update_upward(buffer_t *buffer, uint32_t index)
        {
            for (uint32_t node = index; node; node = _node(buffer, node)->parent)
            {
                _update(buffer, node);
            }
        }

        static void _left_rotate(buffer_t *buffer, uint32_t x)
        {
            uint32_t y = _node(buffer, x)->right;
            uint32_t moved = _node(buffer, y)->left;
            _node(buffer, x)->right = moved;
            if (moved)
            {
                _node(buffer, moved)->parent = x;
            }
            uint32_t parent = _node(buffer, x)->parent;
            _node(buffer, y)->parent = parent;
            if (!parent)
            {
                buffer->root = y;
            }
            else if (_node(buffer, parent)->left == x)
            {
                _node(buffer, parent)->left = y;
            }
            else
            {
                _node(buffer, parent)->right = y;
            }
            _node(buffer, y)->left = x;
            _node(buffer, x)->parent = y;
            _update(buffer, x);
            _update(buffer, y);
        }

        static void _right_rotate(buffer_t *buffer, uint32_t x)
        {
            uint32_t y = _node(buffer, x)->left;
            uint32_t moved = _node(buffer, y)->right;
            _node(buffer, x)->left = moved;
            if (moved)
            {
                _node(buffer, moved)->parent = x;
            }
            uint32_t parent = _node(buffer, x)->parent;
            _node(buffer, y)->parent = parent;
            if (!parent)
            {
                buffer->root = y;
            }
            else if (_node(buffer, parent)->right == x)
            {
                _node(buffer, parent)->right = y;
            }
            else
            {
                _node(buffer, parent)->left = y;
            }
            _node(buffer, y)->right = x;
            _node(buffer, x)->parent = y;
            _update(buffer, x);
            _update(buffer, y);
        }

        static uint32_t _minimum(const buffer_t &buffer, uint32_t node)
        {
            uint32_t index = node;
            while (_node(buffer, index)->left)
            {
                index = _node(buffer, index)->left;
            }
            return index;
        }

        static uint32_t _maximum(const buffer_t &buffer, uint32_t node)
        {
            uint32_t index = node;
            while (_node(buffer, index)->right)
            {
                index = _node(buffer, index)->right;
            }
            return index;
        }

        static uint32_t _successor(const buffer_t &buffer, uint32_t node)
        {
            if (_node(buffer, node)->right)
            {
                return _minimum(buffer, _node(buffer, node)->right);
            }
            uint32_t index = node;
            uint32_t parent = _node(buffer, index)->parent;
            while (parent && _node(buffer, parent)->right == index)
            {
                index = parent;
                parent = _node(buffer, index)->parent;
            }
            return parent;
        }

        static void _insert_fixup(buffer_t *buffer, uint32_t node)
        {
            uint32_t index = node;
            while (index != buffer->root && _node(buffer, _node(buffer, index)->parent)->red)
            {
                uint32_t parent = _node(buffer, index)->parent;
                uint32_t grandparent = _node(buffer, parent)->parent;
                if (parent == _node(buffer, grandparent)->left)
                {
                    uint32_t uncle = _node(buffer, grandparent)->right;
                    if (uncle && _node(buffer, uncle)->red)
                    {
                        _node(buffer, parent)->red = false;
                        _node(buffer, uncle)->red = false;
                        _node(buffer, grandparent)->red = true;
                        index = grandparent;
                        continue;
                    }
                    if (index == _node(buffer, parent)->right)
                    {
                        index = parent;
                        _left_rotate(buffer, index);
                        parent = _node(buffer, index)->parent;
                        grandparent = _node(buffer, parent)->parent;
                    }
                    _node(buffer, parent)->red = false;
                    _node(buffer, grandparent)->red = true;
                    _right_rotate(buffer, grandparent);
                    continue;
                }
                uint32_t uncle = _node(buffer, grandparent)->left;
                if (uncle && _node(buffer, uncle)->red)
                {
                    _node(buffer, parent)->red = false;
                    _node(buffer, uncle)->red = false;
                    _node(buffer, grandparent)->red = true;
                    index = grandparent;
                    continue;
                }
                if (index == _node(buffer, parent)->left)
                {
                    index = parent;
                    _right_rotate(buffer, index);
                    parent = _node(buffer, index)->parent;
                    grandparent = _node(buffer, parent)->parent;
                }
                _node(buffer, parent)->red = false;
                _node(buffer, grandparent)->red = true;
                _left_rotate(buffer, grandparent);
            }
            _node(buffer, buffer->root)->red = false;
        }

        static void _insert_after(buffer_t *buffer, uint32_t existing, uint32_t node)
        {
            if (!buffer->root)
            {
                buffer->root = node;
                _node(buffer, node)->red = false;
                return;
            }
            if (!_node(buffer, existing)->right)
            {
                _node(buffer, existing)->right = node;
                _node(buffer, node)->parent = existing;
            }
            else
            {
                uint32_t next = _minimum(*buffer, _node(buffer, existing)->right);
                _node(buffer, next)->left = node;
                _node(buffer, node)->parent = next;
            }
            _update_upward(buffer, _node(buffer, node)->parent);
            _insert_fixup(buffer, node);
        }

        static void _insert_before(buffer_t *buffer, uint32_t existing, uint32_t node)
        {
            if (!buffer->root)
            {
                buffer->root = node;
                _node(buffer, node)->red = false;
                return;
            }
            if (!_node(buffer, existing)->left)
            {
                _node(buffer, existing)->left = node;
                _node(buffer, node)->parent = existing;
            }
            else
            {
                uint32_t previous = _maximum(*buffer, _node(buffer, existing)->left);
                _node(buffer, previous)->right = node;
                _node(buffer, node)->parent = previous;
            }
            _update_upward(buffer, _node(buffer, node)->parent);
            _insert_fixup(buffer, node);
        }

        // The nil is a real node here, so a double black can be pointed at: `parent` names whose
        // child the hole is when the hole is the nil itself.
        static void _delete_fixup(buffer_t *buffer, uint32_t node, uint32_t parent)
        {
            uint32_t index = node;
            uint32_t owner = parent;
            while (index != buffer->root && (!index || !_node(buffer, index)->red))
            {
                if (index == _node(buffer, owner)->left)
                {
                    uint32_t sibling = _node(buffer, owner)->right;
                    if (sibling && _node(buffer, sibling)->red)
                    {
                        _node(buffer, sibling)->red = false;
                        _node(buffer, owner)->red = true;
                        _left_rotate(buffer, owner);
                        sibling = _node(buffer, owner)->right;
                    }
                    if (!sibling)
                    {
                        index = owner;
                        owner = _node(buffer, index)->parent;
                        continue;
                    }
                    uint32_t sibling_left = _node(buffer, sibling)->left;
                    uint32_t sibling_right = _node(buffer, sibling)->right;
                    bool left_black = !sibling_left || !_node(buffer, sibling_left)->red;
                    bool right_black = !sibling_right || !_node(buffer, sibling_right)->red;
                    if (left_black && right_black)
                    {
                        _node(buffer, sibling)->red = true;
                        index = owner;
                        owner = _node(buffer, index)->parent;
                        continue;
                    }
                    if (right_black)
                    {
                        if (sibling_left)
                        {
                            _node(buffer, sibling_left)->red = false;
                        }
                        _node(buffer, sibling)->red = true;
                        _right_rotate(buffer, sibling);
                        sibling = _node(buffer, owner)->right;
                    }
                    _node(buffer, sibling)->red = _node(buffer, owner)->red;
                    _node(buffer, owner)->red = false;
                    if (_node(buffer, sibling)->right)
                    {
                        _node(buffer, _node(buffer, sibling)->right)->red = false;
                    }
                    _left_rotate(buffer, owner);
                    index = buffer->root;
                    owner = 0;
                    continue;
                }
                uint32_t sibling = _node(buffer, owner)->left;
                if (sibling && _node(buffer, sibling)->red)
                {
                    _node(buffer, sibling)->red = false;
                    _node(buffer, owner)->red = true;
                    _right_rotate(buffer, owner);
                    sibling = _node(buffer, owner)->left;
                }
                if (!sibling)
                {
                    index = owner;
                    owner = _node(buffer, index)->parent;
                    continue;
                }
                uint32_t sibling_left = _node(buffer, sibling)->left;
                uint32_t sibling_right = _node(buffer, sibling)->right;
                bool left_black = !sibling_left || !_node(buffer, sibling_left)->red;
                bool right_black = !sibling_right || !_node(buffer, sibling_right)->red;
                if (left_black && right_black)
                {
                    _node(buffer, sibling)->red = true;
                    index = owner;
                    owner = _node(buffer, index)->parent;
                    continue;
                }
                if (left_black)
                {
                    if (sibling_right)
                    {
                        _node(buffer, sibling_right)->red = false;
                    }
                    _node(buffer, sibling)->red = true;
                    _left_rotate(buffer, sibling);
                    sibling = _node(buffer, owner)->left;
                }
                _node(buffer, sibling)->red = _node(buffer, owner)->red;
                _node(buffer, owner)->red = false;
                if (_node(buffer, sibling)->left)
                {
                    _node(buffer, _node(buffer, sibling)->left)->red = false;
                }
                _right_rotate(buffer, owner);
                index = buffer->root;
                owner = 0;
            }
            if (index)
            {
                _node(buffer, index)->red = false;
            }
        }

        static void _transplant(buffer_t *buffer, uint32_t target, uint32_t replacement)
        {
            uint32_t parent = _node(buffer, target)->parent;
            if (!parent)
            {
                buffer->root = replacement;
            }
            else if (_node(buffer, parent)->left == target)
            {
                _node(buffer, parent)->left = replacement;
            }
            else
            {
                _node(buffer, parent)->right = replacement;
            }
            if (replacement)
            {
                _node(buffer, replacement)->parent = parent;
            }
        }

        static void _remove_node(buffer_t *buffer, uint32_t node)
        {
            uint32_t removed = node;
            bool removed_red = _node(buffer, removed)->red;
            uint32_t hole = 0;
            uint32_t hole_parent = 0;
            if (!_node(buffer, node)->left)
            {
                hole = _node(buffer, node)->right;
                hole_parent = _node(buffer, node)->parent;
                _transplant(buffer, node, hole);
            }
            else if (!_node(buffer, node)->right)
            {
                hole = _node(buffer, node)->left;
                hole_parent = _node(buffer, node)->parent;
                _transplant(buffer, node, hole);
            }
            else
            {
                removed = _minimum(*buffer, _node(buffer, node)->right);
                removed_red = _node(buffer, removed)->red;
                hole = _node(buffer, removed)->right;
                if (_node(buffer, removed)->parent == node)
                {
                    hole_parent = removed;
                    if (hole)
                    {
                        _node(buffer, hole)->parent = removed;
                    }
                }
                else
                {
                    hole_parent = _node(buffer, removed)->parent;
                    _transplant(buffer, removed, _node(buffer, removed)->right);
                    _node(buffer, removed)->right = _node(buffer, node)->right;
                    _node(buffer, _node(buffer, removed)->right)->parent = removed;
                }
                _transplant(buffer, node, removed);
                _node(buffer, removed)->left = _node(buffer, node)->left;
                _node(buffer, _node(buffer, removed)->left)->parent = removed;
                _node(buffer, removed)->red = _node(buffer, node)->red;
            }
            _update_upward(buffer, hole_parent);
            if (!removed_red)
            {
                _delete_fixup(buffer, hole, hole_parent);
            }
            _free_node(buffer, node);
        }

        // ---- the feed tables -----------------------------------------------------------------

        // How many of a piece's line feeds sit before `offset` (a source offset). Short slices are
        // scanned; a long one - the original of a whole file is one piece with a million feeds -
        // bisects.
        static uint32_t _feeds_before(const buffer_t &buffer, const piece_t &piece, uint32_t offset)
        {
            const uint32_t *feeds = _source_feeds(buffer, piece);
            if (!piece.feeds)
            {
                return 0;
            }
            if (piece.feeds <= BUFFER_FEED_SCAN_LIMIT)
            {
                uint32_t count = 0;
                while (count < piece.feeds && feeds[piece.first_feed + count] < offset)
                {
                    count++;
                }
                return count;
            }
            uint32_t low = 0;
            uint32_t high = piece.feeds;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (feeds[piece.first_feed + middle] < offset)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            return low;
        }

        // memchr, not a byte at a time: a file a code editor opens goes through here whole, and the
        // line breaks in it are few beside its bytes. Counted first, so the table's room is had
        // before a feed is written; collected into room already had.
        uint32_t _count_feeds(string_t text)
        {
            uint32_t count = 0;
            const char *end = text.data + text.length;
            for (const char *at = text.length ? (const char *)memchr(text.data, '\n', text.length) : nullptr; at; at = (const char *)memchr(at + 1, '\n', (size_t)(end - at - 1)))
            {
                count++;
            }
            return count;
        }

        static void _collect_feeds(list_t<uint32_t> *feeds, string_t text, uint32_t base)
        {
            const char *end = text.data + text.length;
            for (const char *at = text.length ? (const char *)memchr(text.data, '\n', text.length) : nullptr; at; at = (const char *)memchr(at + 1, '\n', (size_t)(end - at - 1)))
            {
                list_push(feeds, base + (uint32_t)(at - text.data));
            }
        }

        // ---- locating --------------------------------------------------------------------

        struct _position_t
        {
            uint32_t node;   // the piece the offset falls in; 0 = the buffer is empty
            uint32_t within; // bytes into that piece
            uint32_t start;  // the piece's own offset in the buffer
            uint32_t feeds;  // line feeds in every piece before it
        };

        static _position_t _locate(const buffer_t &buffer, uint32_t offset)
        {
            _position_t position = {};
            uint32_t node = buffer.root;
            uint32_t bytes = 0;
            uint32_t feeds = 0;
            while (node)
            {
                const piece_node_t *record = _node(buffer, node);
                const piece_node_t *left = _node(buffer, record->left);
                if (offset < bytes + left->bytes)
                {
                    node = record->left;
                    continue;
                }
                bytes += left->bytes;
                feeds += left->feeds;
                if (offset < bytes + record->piece.length)
                {
                    position.node = node;
                    position.within = offset - bytes;
                    position.start = bytes;
                    position.feeds = feeds;
                    return position;
                }
                bytes += record->piece.length;
                feeds += record->piece.feeds;
                node = record->right;
            }
            if (!buffer.root)
            {
                return position;
            }
            // the offset is at or past the end: the last piece, fully consumed. Read from the tree
            // and not from `length`, which an edit in progress has not written back yet.
            uint32_t last = _maximum(buffer, buffer.root);
            const piece_node_t *root = _node(buffer, buffer.root);
            position.node = last;
            position.within = _node(buffer, last)->piece.length;
            position.start = root->bytes - position.within;
            position.feeds = root->feeds - _node(buffer, last)->piece.feeds;
            return position;
        }

        // ---- the buffer ------------------------------------------------------------------

        static void _totals(buffer_t *buffer)
        {
            const piece_node_t *root = _node(buffer, buffer->root);
            buffer->length = root->bytes;
            buffer->lines = root->feeds + 1;
        }

        // ---- the edit journal ----------------------------------------------------------------
        // Every insert, every erase and every replacement leaves one record - and undo and redo edit through those
        // two functions, so an undo moves a consumer's positions back without knowing it exists.
        // The list is bounded: at capacity the oldest half goes in one memmove, which is amortised
        // nothing per edit and keeps the tail a consumer reads one contiguous run. Its room is
        // `_buffer_reserve`'s, so the record pushed here is never refused.

        static void _journal(buffer_t *buffer, uint32_t offset, uint32_t removed_length, uint32_t inserted_length, uint32_t line, uint32_t removed_lines, uint32_t inserted_lines)
        {
            if (buffer->journal.length >= EDIT_JOURNAL_ENTRIES)
            {
                uint32_t dropped = buffer->journal.length / 2;
                buffer->journal_first = buffer->journal.data[dropped - 1].version;
                memmove(buffer->journal.data, buffer->journal.data + dropped, (buffer->journal.length - dropped) * sizeof(edit_record_t));
                buffer->journal.length -= dropped;
            }
            edit_record_t record = {};
            record.offset = offset;
            record.removed_length = removed_length;
            record.inserted_length = inserted_length;
            record.line = line;
            record.removed_lines = removed_lines;
            record.inserted_lines = inserted_lines;
            record.version = buffer->version;
            list_push(&buffer->journal, record);
        }

        bool buffer_edits_since(const buffer_t &buffer, uint64_t watermark, const edit_record_t **records, uint32_t *count)
        {
            *records = nullptr;
            *count = 0;
            if (watermark < buffer.journal_first || watermark > buffer.version)
            {
                return false; // older than what is kept, or from another buffer entirely
            }
            // The records' versions climb, so the first one past the watermark is a bisection: a
            // consumer asking once per frame against a full journal pays a dozen comparisons.
            uint32_t low = 0;
            uint32_t high = buffer.journal.length;
            while (low < high)
            {
                uint32_t middle = low + (high - low) / 2;
                if (buffer.journal.data[middle].version <= watermark)
                {
                    low = middle + 1;
                }
                else
                {
                    high = middle;
                }
            }
            uint32_t first = low;
            *records = buffer.journal.data + first;
            *count = buffer.journal.length - first;
            return true;
        }

        bool edit_span(const edit_record_t *records, uint32_t count, uint32_t old_length, uint32_t new_length, edit_span_t *out)
        {
            *out = {};
            const char *reason = count && !records ? "records counted and none given" : nullptr;
            // The span in the current text's coordinates, [low, high), and where it ends in the old text: before `low`
            // nothing changed (so `low` is the old text's too), and after `high` everything is the old text's, moved by
            // high - old_high.
            int64_t current_length = old_length;
            int64_t low = 0;
            int64_t high = 0;
            int64_t old_high = 0;
            for (uint32_t index = 0; !reason && index < count; index++)
            {
                const edit_record_t &record = records[index];
                int64_t begin = record.offset;
                int64_t end = begin + (int64_t)record.removed_length;
                if (index && record.version != records[index - 1].version + 1)
                {
                    reason = "a record whose version is not one past the one before: they do not chain";
                    break;
                }
                if (end > current_length)
                {
                    reason = "a record past the text the ones before it left: they do not chain";
                    break;
                }
                if (index == 0)
                {
                    low = begin;
                    high = begin + (int64_t)record.inserted_length;
                    old_high = end;
                }
                else
                {
                    int64_t covered_high = end > high ? end : high;             // the union, in the text before this edit
                    old_high = end > high ? old_high + (end - high) : old_high; // past the span: the old text's, moved back
                    low = begin < low ? begin : low;                            // before the span: the old text's own bytes
                    high = covered_high + (int64_t)record.inserted_length - (int64_t)record.removed_length;
                }
                current_length += (int64_t)record.inserted_length - (int64_t)record.removed_length;
            }
            if (!reason && current_length != (int64_t)new_length)
            {
                reason = "records that do not lead from the old length to the new: another text's";
            }
            if (reason)
            {
                set_error("text: edit_span: %s", reason);
                return false;
            }
            out->old_begin = (uint32_t)low;
            out->old_end = (uint32_t)old_high;
            out->new_begin = (uint32_t)low;
            out->new_end = (uint32_t)high;
            return true;
        }

        uint32_t map_offset(const edit_record_t *records, uint32_t count, uint32_t offset, map_side_t side)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                const edit_record_t &record = records[index];
                uint32_t removed_end = record.offset + record.removed_length;
                if (offset < record.offset)
                {
                    continue; // in front of the edit
                }
                if (offset == record.offset)
                {
                    offset = side == map_side_t::after ? record.offset + record.inserted_length : record.offset;
                }
                else if (offset >= removed_end)
                {
                    offset = offset - record.removed_length + record.inserted_length; // behind it: shifted by what it added and took
                }
                else
                {
                    offset = side == map_side_t::before ? record.offset : record.offset + record.inserted_length; // the text it sat in is gone
                }
            }
            return offset;
        }

        uint32_t unmap_offset(const edit_record_t *records, uint32_t count, uint32_t offset, bool *exact)
        {
            bool preimage = true;
            for (uint32_t index = count; index; index--)
            {
                const edit_record_t &record = records[index - 1];
                uint32_t inserted_end = record.offset + record.inserted_length;
                if (offset < record.offset)
                {
                    continue; // in front of the edit: it was where it is
                }
                if (offset >= inserted_end)
                {
                    offset = offset - record.inserted_length + record.removed_length; // behind it: shifted back by what it added and took
                }
                else
                {
                    // Inside what the edit inserted. There is no byte before the edit that this
                    // one is, so the honest answer is "no preimage" plus the nearest place that
                    // does exist - which is where the edit began.
                    offset = record.offset;
                    preimage = false;
                }
            }
            if (exact)
            {
                *exact = preimage;
            }
            return offset;
        }

        uint32_t map_line(const edit_record_t *records, uint32_t count, uint32_t line)
        {
            for (uint32_t index = 0; index < count; index++)
            {
                const edit_record_t &record = records[index];
                if (line <= record.line)
                {
                    continue;
                }
                if (line >= record.line + record.removed_lines)
                {
                    line = line - record.removed_lines + record.inserted_lines;
                }
                else
                {
                    line = record.line; // inside the block the edit took out: the line it began on answers for it
                }
            }
            return line;
        }

        bool map_range(const edit_record_t *records, uint32_t count, uint32_t *begin, uint32_t *end)
        {
            // The ends map on opposite sides so that an insertion *at* either end leaves the range
            // as it was and one strictly inside it grows it - the stickiness a decoration has.
            uint32_t from = map_offset(records, count, *begin, _range_begin_side(*begin, *end));
            uint32_t to = map_offset(records, count, *end, map_side_t::before);
            return _range_mapped(*begin >= *end, from, to, begin, end);
        }

        // ---- a text's lines as bytes, for a provider ---------------------------

        // Counted, then written: the table's room is had before a start is pushed, so a refusal leaves
        // `out` empty and said, never a table cut short that offsets would be read against.
        bool line_starts(string_t text, list_t<uint32_t> *out)
        {
            list_clear(out);
            if (!list_reserve(out, (uint32_t)minimum<uint64_t>((uint64_t)_count_feeds(text) + 1, UINT32_MAX)))
            {
                set_error("line_starts: the room for the lines of %u bytes was refused", text.length);
                return false;
            }
            list_push(out, 0u);
            const char *at = text.data;
            const char *end = text.data + text.length;
            while (at < end)
            {
                const char *feed = (const char *)memchr(at, '\n', (size_t)(end - at)); // memchr's pace: a provider builds this for every text it is handed
                if (!feed)
                {
                    break;
                }
                list_push(out, (uint32_t)(feed - text.data) + 1);
                at = feed + 1;
            }
            return true;
        }

        // A line's bytes, before its break - "\n", or "\r\n" - so a column past the line's length lands on the line, as
        // LSP clamps a character, and never past its line feed. False past the last line.
        static bool _line_bytes(string_t text, const list_t<uint32_t> &starts, uint32_t line, uint32_t *begin, uint32_t *end)
        {
            if (!starts.length || line >= starts.length)
            {
                return false;
            }
            *begin = starts.data[line];
            *end = line + 1 < starts.length ? starts.data[line + 1] - 1 : text.length;
            if (*end > *begin && *end <= text.length && text.data[*end - 1] == '\r' && line + 1 < starts.length)
            {
                (*end)--;
            }
            return true;
        }

        uint32_t offset_at(string_t text, const list_t<uint32_t> &starts, position_t at)
        {
            uint32_t begin = 0, end = 0;
            if (!_line_bytes(text, starts, at.line, &begin, &end))
            {
                return text.length; // past the last line: the end of the text
            }
            return begin + minimum(at.column, end - begin);
        }

        // The UTF-16 units of the codepoint at `offset`, and where it ends: two past U+FFFF, one otherwise - a byte that is
        // not UTF-8 among them, which decode passes alone as U+FFFD.
        static uint32_t _utf16_units(string_t text, uint32_t offset, uint32_t *next)
        {
            if ((uint8_t)text.data[offset] < 0x80)
            {
                *next = offset + 1;
                return 1;
            }
            uint32_t codepoint = 0;
            *next = decode(text, offset, &codepoint);
            return codepoint > 0xffff ? 2 : 1;
        }

        uint32_t offset_at_utf16(string_t text, const list_t<uint32_t> &starts, position_t at)
        {
            uint32_t begin = 0, end = 0;
            if (!_line_bytes(text, starts, at.line, &begin, &end))
            {
                return text.length;
            }
            uint32_t offset = begin;
            uint32_t units = 0;
            while (offset < end)
            {
                uint32_t next = 0;
                uint32_t width = _utf16_units(text, offset, &next);
                if (units + width > at.column)
                {
                    break; // the column is this codepoint's start, or between its two units: its start either way
                }
                units += width;
                offset = next;
            }
            return offset;
        }

        position_t position_at_utf16(string_t text, const list_t<uint32_t> &starts, uint32_t offset)
        {
            position_t at = position_at(text, starts, offset);
            uint32_t begin = minimum(offset, text.length) - at.column;
            uint32_t was = begin + at.column;
            uint32_t units = 0;
            for (uint32_t walked = begin; walked < was;)
            {
                uint32_t next = 0;
                uint32_t width = _utf16_units(text, walked, &next);
                if (next > was)
                {
                    break; // the offset is inside this sequence: the units before it
                }
                units += width;
                walked = next;
            }
            return {at.line, units};
        }

        position_t position_at(string_t text, const list_t<uint32_t> &starts, uint32_t offset)
        {
            uint32_t was = minimum(offset, text.length);
            if (!starts.length)
            {
                return {0, was};
            }
            uint32_t low = 0;
            uint32_t high = starts.length;
            while (low + 1 < high) // the last start at or before it
            {
                uint32_t middle = low + (high - low) / 2;
                if (starts.data[middle] <= was)
                {
                    low = middle;
                }
                else
                {
                    high = middle;
                }
            }
            return {low, was - starts.data[low]};
        }

        line_ending_t detect_line_ending(string_t text)
        {
            const char *feed = text.length ? (const char *)memchr(text.data, '\n', text.length) : nullptr; // the first line break, at memchr's pace: a whole file can come before it
            if (!feed)
            {
                return line_ending_t::line_feed;
            }
            return feed > text.data && feed[-1] == '\r' ? line_ending_t::carriage_return_line_feed : line_ending_t::line_feed;
        }

        void buffer_free(buffer_t *buffer)
        {
            if (!buffer)
            {
                return;
            }
            if (buffer->owns_original && buffer->original.data)
            {
                free(buffer->allocator, (void *)buffer->original.data, buffer->original.length + 1);
            }
            list_free(&buffer->add);
            list_free(&buffer->original_feeds);
            list_free(&buffer->add_feeds);
            list_free(&buffer->nodes);
            list_free(&buffer->journal);
            allocator_t *allocator = buffer->allocator;
            line_ending_t ending = buffer->line_ending;
            uint64_t version = buffer->version; // the version never goes backwards, not even through a set: it is what the line cache keys on and what a journal watermark is compared against
            *buffer = {};
            buffer->allocator = allocator;
            buffer->line_ending = ending;
            buffer->version = version;
        }

        // **A set is built whole before the buffer lets go of what it holds**: `fresh`,
        // over its original - copied or borrowed - gets its feed table and its one node, each asked
        // for before any of it is written, and only then does the old text go. A refusal frees what
        // the build had and leaves the buffer as it was. An empty text allocates nothing: a buffer
        // with no root needs no nil until its first edit, which `_buffer_reserve` makes room for.
        static bool _buffer_build(buffer_t *fresh, const char *operation)
        {
            list_init(&fresh->add, fresh->allocator);
            list_init(&fresh->original_feeds, fresh->allocator);
            list_init(&fresh->add_feeds, fresh->allocator);
            list_init(&fresh->nodes, fresh->allocator);
            list_init(&fresh->journal, fresh->allocator);
            fresh->lines = 1;
            if (!fresh->original.length)
            {
                return true;
            }
            if (!list_reserve(&fresh->original_feeds, _count_feeds(fresh->original)) || !list_reserve(&fresh->nodes, 2))
            {
                set_error("%s: the room for a text of %u bytes was refused", operation, fresh->original.length);
                list_free(&fresh->original_feeds);
                list_free(&fresh->nodes);
                return false;
            }
            _collect_feeds(&fresh->original_feeds, fresh->original, 0);
            piece_t piece = {};
            piece.length = fresh->original.length;
            piece.feeds = fresh->original_feeds.length;
            uint32_t node = _new_node(fresh, piece);
            fresh->root = node;
            _node(fresh, node)->red = false;
            _totals(fresh);
            return true;
        }

        // The built buffer in place of the old one: the old storage freed, the version on past
        // the old one's - it never goes backwards, not even through a set - and the journal empty,
        // answering from it. A replacement is not something to map through: every consumer
        // resynchronises from the text that is there now, and the watermark it held is older than
        // the journal answers for.
        static void _buffer_take(buffer_t *buffer, buffer_t *fresh, line_ending_t ending)
        {
            uint64_t version = buffer->version + 1;
            buffer_free(buffer);
            *buffer = *fresh;
            *fresh = {};
            buffer->line_ending = ending;
            buffer->version = version;
            buffer->journal_first = version;
        }

        // A text past the limit is refused before the buffer lets go of what it holds: the copy of
        // it below is allocated `length + 1`, which wraps for a string_t of UINT32_MAX bytes. The
        // copy is made before the old text is freed, so a text read out of this buffer can be set
        // back into it.
        bool buffer_set(buffer_t *buffer, string_t text, allocator_t *allocator, bool copy)
        {
            if (!buffer)
            {
                return true;
            }
            if (text.length > BUFFER_MAXIMUM_LENGTH)
            {
                set_error("buffer_set: %u bytes is past BUFFER_MAXIMUM_LENGTH", text.length);
                return false;
            }
            buffer_t fresh = {};
            fresh.allocator = allocator ? allocator : (buffer->allocator ? buffer->allocator : allocator_default());
            if (copy && text.length)
            {
                char *bytes = allocate_array<char>(fresh.allocator, text.length + 1);
                if (!bytes)
                {
                    set_error("buffer_set: the copy of a text of %u bytes was refused", text.length);
                    return false;
                }
                memcpy(bytes, text.data, text.length);
                bytes[text.length] = 0;
                fresh.original = {bytes, text.length};
                fresh.owns_original = true;
            }
            else if (!copy)
            {
                fresh.original = text;
            }
            if (!_buffer_build(&fresh, "buffer_set"))
            {
                if (fresh.owns_original)
                {
                    free(fresh.allocator, (void *)fresh.original.data, fresh.original.length + 1);
                }
                return false;
            }
            _buffer_take(buffer, &fresh, detect_line_ending(text));
            return true;
        }

        // An empty set, which allocates nothing and so is never refused.
        void buffer_clear(buffer_t *buffer)
        {
            if (!buffer)
            {
                return;
            }
            line_ending_t ending = buffer->line_ending;
            buffer_set(buffer, {}, buffer->allocator, false);
            buffer->line_ending = ending;
        }

        // The tree half of an insertion: the piece for `text`, already appended to the add
        // buffer, put at `at`. The totals, the version and the journal record are the caller's,
        // so there is one place they happen however the pieces fell out.
        static void _insert_piece(buffer_t *buffer, uint32_t at, uint32_t add_start, uint32_t length, uint32_t feed_start, uint32_t feeds)
        {
            _position_t position = _locate(*buffer, at);
            if (position.node)
            {
                piece_node_t *record = _node(buffer, position.node);
                // Typing: the caret sits at the end of a piece that is itself the end of the add
                // buffer, so the run simply grows and no node is made. Ten thousand keystrokes
                // are one piece.
                if (position.within == record->piece.length && record->piece.added && record->piece.start + record->piece.length == add_start &&
                    record->piece.first_feed + record->piece.feeds == feed_start)
                {
                    record->piece.length += length;
                    record->piece.feeds += feeds;
                    _update_upward(buffer, position.node);
                    return;
                }
            }

            piece_t piece = {};
            piece.start = add_start;
            piece.length = length;
            piece.first_feed = feed_start;
            piece.feeds = feeds;
            piece.added = true;
            if (!position.node)
            {
                uint32_t node = _new_node(buffer, piece);
                buffer->root = node;
                _node(buffer, node)->red = false;
                return;
            }
            if (position.within == 0)
            {
                uint32_t node = _new_node(buffer, piece);
                _insert_before(buffer, position.node, node);
                return;
            }
            if (position.within == _node(buffer, position.node)->piece.length)
            {
                uint32_t node = _new_node(buffer, piece);
                _insert_after(buffer, position.node, node);
                return;
            }
            piece_t original = _node(buffer, position.node)->piece;
            uint32_t split = _feeds_before(*buffer, original, original.start + position.within);
            piece_t tail = {};
            tail.start = original.start + position.within;
            tail.length = original.length - position.within;
            tail.first_feed = original.first_feed + split;
            tail.feeds = original.feeds - split;
            tail.added = original.added;
            piece_node_t *record = _node(buffer, position.node);
            record->piece.length = position.within;
            record->piece.feeds = split;
            _update_upward(buffer, position.node);
            uint32_t inserted = _new_node(buffer, piece);
            _insert_after(buffer, position.node, inserted);
            uint32_t rest = _new_node(buffer, tail);
            _insert_after(buffer, inserted, rest);
        }

        bool _text_room(uint64_t length, uint64_t undo, uint64_t removed, uint64_t inserted)
        {
            return length + inserted <= BUFFER_MAXIMUM_LENGTH && undo + removed + inserted <= BUFFER_MAXIMUM_LENGTH;
        }

        bool _add_needs_compaction(uint64_t added, uint64_t inserted) { return added + inserted > BUFFER_MAXIMUM_LENGTH; }

        struct _added_piece_t
        {
            uint32_t start;
            uint32_t node;
        };

        static int _added_piece_compare(const void *first, const void *second)
        {
            uint32_t a = ((const _added_piece_t *)first)->start;
            uint32_t b = ((const _added_piece_t *)second)->start;
            return a < b ? -1 : a > b ? 1
                                      : 0;
        }

        // The add buffer rebuilt from what the text still uses (2b): every byte ever
        // inserted stays in it, by an edit, an undo or a redo, so a long session reaches its limit
        // over a text of any size. **In place**, with no second array - at 4 GiB a copy would be a
        // second 4 GiB: the live pieces in the order of their starts, each moved down to where the
        // ones before it end, which is never past where it was. Its line feeds go with it, rebased.
        // Only the pieces' starts and the feeds' offsets change: the text, its version, the journal
        // - which holds text offsets only - and every anchor, fold and diagnostic mapped through it
        // are as they were. A chunk a reader holds across it is as stale as one held across the
        // reserve that moves this array on any insert: valid until the next edit, as buffer_chunks
        // says, and this is part of one. The list of pieces is had whole before a byte moves - at
        // most one a node - since a piece left out of it would be written over by the ones moved
        // down past it: refused, nothing has moved, and the answer says so.
        bool _buffer_compact(buffer_t *buffer)
        {
            if (!buffer || !buffer->root)
            {
                return true;
            }
            list_t<_added_piece_t> pieces = {};
            list_init(&pieces, buffer->allocator);
            if (!list_reserve(&pieces, buffer->nodes.length))
            {
                set_error("buffer: the room to compact the add buffer's %u bytes was refused", buffer->add.length);
                return false;
            }
            for (uint32_t node = _minimum(*buffer, buffer->root); node; node = _successor(*buffer, node))
            {
                const piece_t &piece = _node(buffer, node)->piece;
                if (piece.added && piece.length)
                {
                    list_push(&pieces, _added_piece_t{piece.start, node});
                }
            }
            qsort(pieces.data, pieces.length, sizeof(_added_piece_t), _added_piece_compare);
            uint32_t bytes = 0;
            uint32_t feeds = 0;
            for (uint32_t index = 0; index < pieces.length; index++)
            {
                piece_t *piece = &_node(buffer, pieces.data[index].node)->piece;
                PYCO_ASSERT(piece->start >= bytes && piece->first_feed >= feeds); // pieces never share an added byte, so each moves down or stays
                memmove(buffer->add.data + bytes, buffer->add.data + piece->start, piece->length);
                for (uint32_t feed = 0; feed < piece->feeds; feed++)
                {
                    buffer->add_feeds.data[feeds + feed] = buffer->add_feeds.data[piece->first_feed + feed] - piece->start + bytes;
                }
                piece->start = bytes;
                piece->first_feed = feeds;
                bytes += piece->length;
                feeds += piece->feeds;
            }
            buffer->add.length = bytes;
            buffer->add_feeds.length = feeds;
            list_free(&pieces);
            return true;
        }

        // Refused before anything is touched when the text itself has no room. The add buffer is
        // compacted first when only it has none: what the text uses of it is at most the text's
        // length, so a text with room always leaves room there after (2b) - which is why
        // the gate asks the text and the undo pool, and not the add buffer. Past the add buffer's
        // limit, the reserve below once summed in 32 bits, wrapped, and the copy ran past the end.
        // The pieces of [from, to) taken out, the tree kept; the totals, the version and the journal
        // are the caller's.
        static void _erase_pieces(buffer_t *buffer, uint32_t from, uint32_t to)
        {
            uint32_t remaining = to - from;
            while (remaining)
            {
                _position_t position = _locate(*buffer, from);
                if (!position.node)
                {
                    break;
                }
                piece_t piece = _node(buffer, position.node)->piece;
                if (position.within >= piece.length)
                {
                    break;
                }
                uint32_t take = minimum(piece.length - position.within, remaining);
                if (position.within == 0 && take == piece.length)
                {
                    _remove_node(buffer, position.node);
                }
                else if (position.within == 0)
                {
                    uint32_t skipped = _feeds_before(*buffer, piece, piece.start + take);
                    piece_node_t *record = _node(buffer, position.node);
                    record->piece.start += take;
                    record->piece.length -= take;
                    record->piece.first_feed += skipped;
                    record->piece.feeds -= skipped;
                    _update_upward(buffer, position.node);
                }
                else if (position.within + take == piece.length)
                {
                    uint32_t kept = _feeds_before(*buffer, piece, piece.start + position.within);
                    piece_node_t *record = _node(buffer, position.node);
                    record->piece.length = position.within;
                    record->piece.feeds = kept;
                    _update_upward(buffer, position.node);
                }
                else
                {
                    uint32_t kept = _feeds_before(*buffer, piece, piece.start + position.within);
                    uint32_t dropped = _feeds_before(*buffer, piece, piece.start + position.within + take);
                    piece_t tail = {};
                    tail.start = piece.start + position.within + take;
                    tail.length = piece.length - position.within - take;
                    tail.first_feed = piece.first_feed + dropped;
                    tail.feeds = piece.feeds - dropped;
                    tail.added = piece.added;
                    piece_node_t *record = _node(buffer, position.node);
                    record->piece.length = position.within;
                    record->piece.feeds = kept;
                    _update_upward(buffer, position.node);
                    uint32_t rest = _new_node(buffer, tail);
                    _insert_after(buffer, position.node, rest);
                }
                remaining -= take;
            }
        }

        // `text` put in at `at`: appended to the add buffer, its line feeds counted, its piece placed.
        // -> the line feeds it holds. Room, its reservation, the totals, the version and the journal
        // are the caller's.
        static uint32_t _insert_text(buffer_t *buffer, uint32_t at, string_t text)
        {
            uint32_t add_start = buffer->add.length;
            uint32_t feed_start = buffer->add_feeds.length;
            PYCO_ASSERT(buffer->add.capacity - buffer->add.length >= text.length); // `_buffer_reserve`'s
            memcpy(buffer->add.data + buffer->add.length, text.data, text.length);
            buffer->add.length += text.length;
            _collect_feeds(&buffer->add_feeds, text, add_start);
            uint32_t feeds = buffer->add_feeds.length - feed_start;
            _insert_piece(buffer, at, add_start, text.length, feed_start, feeds);
            return feeds;
        }

        bool buffer_insert(buffer_t *buffer, uint32_t offset, string_t text)
        {
            if (!buffer || !text.length)
            {
                return true;
            }
            return buffer_replace(buffer, offset, offset, text);
        }

        bool buffer_erase(buffer_t *buffer, uint32_t begin, uint32_t end)
        {
            if (!buffer || !buffer->root)
            {
                return true;
            }
            return buffer_replace(buffer, begin, end, {});
        }

        // A list the buffer owns takes the buffer's allocator, whichever way it came to have none:
        // `= {}`, or buffer_free, which keeps the buffer's and zeroes theirs.
        template <typename T>
        static void _owned_by(list_t<T> *list, allocator_t *allocator)
        {
            list->allocator = list->allocator ? list->allocator : allocator;
        }

        bool _buffer_reserve(buffer_t *buffer, uint32_t edits, uint64_t bytes, uint64_t feeds)
        {
            if (!buffer->allocator)
            {
                buffer_set(buffer, {}, nullptr, false); // an empty set: it allocates nothing
            }
            if (bytes && _add_needs_compaction(buffer->add.length, bytes) && !_buffer_compact(buffer))
            {
                return false;
            }
            _owned_by(&buffer->add, buffer->allocator);
            _owned_by(&buffer->add_feeds, buffer->allocator);
            _owned_by(&buffer->nodes, buffer->allocator);
            _owned_by(&buffer->journal, buffer->allocator);
            // Past UINT32_MAX elements a request is more than any allocator gives, and asked as
            // UINT32_MAX it is refused as one: the bound needs no rule of its own.
            uint64_t nodes = (uint64_t)buffer->nodes.length + (buffer->nodes.length ? 0 : 1) + 2 * (uint64_t)edits; // the nil, before a first edit
            uint64_t journal = minimum<uint64_t>((uint64_t)buffer->journal.length + edits, EDIT_JOURNAL_ENTRIES);   // full, it halves before it pushes
            if (!list_reserve(&buffer->nodes, (uint32_t)minimum<uint64_t>(nodes, UINT32_MAX)) ||
                !list_reserve(&buffer->add, (uint32_t)minimum<uint64_t>(buffer->add.length + bytes, UINT32_MAX)) ||
                !list_reserve(&buffer->add_feeds, (uint32_t)minimum<uint64_t>(buffer->add_feeds.length + feeds, UINT32_MAX)) ||
                !list_reserve(&buffer->journal, (uint32_t)maximum<uint64_t>(journal, buffer->journal.length)))
            {
                set_error("buffer: the room for %u edit(s) putting in %llu bytes was refused", edits, (unsigned long long)bytes);
                return false;
            }
            return true;
        }

        void _buffer_trim_room(buffer_t *buffer)
        {
            list_shrink(&buffer->nodes);
            list_shrink(&buffer->journal);
            list_shrink(&buffer->add);
            list_shrink(&buffer->add_feeds);
            list_shrink(&buffer->original_feeds);
        }

        bool buffer_replace(buffer_t *buffer, uint32_t begin, uint32_t end, string_t text)
        {
            if (!buffer)
            {
                return true;
            }
            uint32_t from = buffer->root ? minimum(begin, buffer->length) : 0;
            uint32_t to = buffer->root ? maximum(from, minimum(end, buffer->length)) : 0;
            if (from == to && !text.length)
            {
                return true;
            }
            if (!_text_room(buffer->length - (to - from), 0, 0, text.length))
            {
                set_error("buffer_replace: %u bytes would carry the text past BUFFER_MAXIMUM_LENGTH", text.length);
                return false;
            }
            if (!_buffer_reserve(buffer, 1, text.length, _count_feeds(text)))
            {
                return false;
            }
            _nodes_ready(buffer);
            // One locate path, one version and **one journal record** for a replacement,
            // where it was an erase's and an insert's: a consumer maps through it once, a
            // position at the end of what was replaced lands after the new text - the answer the
            // editor's own batch gives - and the journal reaches twice as far.
            uint32_t line = buffer_line_of(*buffer, from); // before the edit: what the record names
            uint32_t removed_lines = to > from ? buffer_line_of(*buffer, to) - line : 0;
            if (to > from)
            {
                _erase_pieces(buffer, from, to);
            }
            uint32_t feeds = text.length ? _insert_text(buffer, from, text) : 0;
            _totals(buffer);
            buffer->version++;
            _journal(buffer, from, to - from, text.length, line, removed_lines, feeds);
            return true;
        }

        // ---- reading -----------------------------------------------------------------------

        buffer_cursor_t buffer_chunks(const buffer_t &buffer, uint32_t begin, uint32_t end)
        {
            buffer_cursor_t cursor = {};
            cursor.buffer = &buffer;
            cursor.end = minimum(end, buffer.length);
            uint32_t from = minimum(begin, cursor.end);
            cursor.offset = from;
            if (!buffer.root || from >= cursor.end)
            {
                return cursor;
            }
            _position_t position = _locate(buffer, from);
            cursor.node = position.node;
            cursor.within = position.within;
            return cursor;
        }

        bool buffer_next_chunk(buffer_cursor_t *cursor, string_t *chunk)
        {
            if (!cursor || !cursor->node || cursor->offset >= cursor->end)
            {
                return false;
            }
            const buffer_t &buffer = *cursor->buffer;
            const piece_t &piece = _node(buffer, cursor->node)->piece;
            uint32_t available = piece.length - cursor->within;
            uint32_t take = minimum(available, cursor->end - cursor->offset);
            if (chunk)
            {
                *chunk = {_source_bytes(buffer, piece) + piece.start + cursor->within, take};
            }
            cursor->offset += take;
            cursor->within += take;
            if (cursor->within >= piece.length)
            {
                cursor->node = _successor(buffer, cursor->node);
                cursor->within = 0;
            }
            return take != 0;
        }

        uint32_t buffer_read(const buffer_t &buffer, uint32_t begin, uint32_t end, char *bytes, uint32_t capacity)
        {
            uint32_t written = 0;
            buffer_cursor_t cursor = buffer_chunks(buffer, begin, end);
            string_t chunk = {};
            while (written < capacity && buffer_next_chunk(&cursor, &chunk))
            {
                uint32_t take = minimum(chunk.length, capacity - written);
                memcpy(bytes + written, chunk.data, take);
                written += take;
            }
            return written;
        }

        string_t buffer_text(const buffer_t &buffer, uint32_t begin, uint32_t end, allocator_t *allocator)
        {
            uint32_t to = minimum(end, buffer.length);
            uint32_t from = minimum(begin, to);
            uint32_t length = to - from;
            char *bytes = allocate_array<char>(allocator, length + 1);
            if (!bytes)
            {
                set_error("buffer_text: the room for %u bytes was refused", length);
                return {}; // a null text, told apart from an empty one, which is ""
            }
            uint32_t written = buffer_read(buffer, from, to, bytes, length);
            bytes[written] = 0;
            return {bytes, written};
        }

        char buffer_at(const buffer_t &buffer, uint32_t offset)
        {
            if (offset >= buffer.length)
            {
                return 0;
            }
            _position_t position = _locate(buffer, offset);
            if (!position.node)
            {
                return 0;
            }
            const piece_t &piece = _node(buffer, position.node)->piece;
            return _source_bytes(buffer, piece)[piece.start + position.within];
        }

        uint32_t buffer_line_offset(const buffer_t &buffer, uint32_t line)
        {
            if (!line)
            {
                return 0;
            }
            if (line >= buffer.lines)
            {
                return buffer.length;
            }
            uint32_t target = line - 1; // the line feed that ends the line before it
            uint32_t node = buffer.root;
            uint32_t bytes = 0;
            uint32_t feeds = 0;
            while (node)
            {
                const piece_node_t *record = _node(buffer, node);
                const piece_node_t *left = _node(buffer, record->left);
                if (target < feeds + left->feeds)
                {
                    node = record->left;
                    continue;
                }
                feeds += left->feeds;
                bytes += left->bytes;
                if (target < feeds + record->piece.feeds)
                {
                    const uint32_t *table = _source_feeds(buffer, record->piece);
                    uint32_t inside = table[record->piece.first_feed + (target - feeds)];
                    return bytes + (inside - record->piece.start) + 1;
                }
                feeds += record->piece.feeds;
                bytes += record->piece.length;
                node = record->right;
            }
            return buffer.length;
        }

        uint32_t buffer_line_of(const buffer_t &buffer, uint32_t offset)
        {
            if (!buffer.root)
            {
                return 0;
            }
            uint32_t at = minimum(offset, buffer.length);
            _position_t position = _locate(buffer, at);
            if (!position.node)
            {
                return 0;
            }
            const piece_t &piece = _node(buffer, position.node)->piece;
            return position.feeds + _feeds_before(buffer, piece, piece.start + position.within);
        }

        bool buffer_long_lines(const buffer_t &buffer, uint32_t length, list_t<uint32_t> *lines, uint32_t *pushed)
        {
            *pushed = 0;
            if (!buffer.root)
            {
                return true;
            }
            uint32_t line = 0;
            uint32_t line_begin = 0;
            uint32_t position = 0; // where the piece begins in the buffer
            for (uint32_t node = _minimum(buffer, buffer.root); node; node = _successor(buffer, node))
            {
                const piece_t &piece = _node(buffer, node)->piece;
                const uint32_t *feeds = _source_feeds(buffer, piece);
                for (uint32_t feed = 0; feed < piece.feeds; feed++)
                {
                    uint32_t at = position + (feeds[piece.first_feed + feed] - piece.start); // the line feed ending `line`
                    // The byte before a feed is asked only where it can decide: a line one longer
                    // than the bound whose last byte is the ending's carriage return is not longer.
                    if (at - line_begin > length && !(at - line_begin == length + 1 && buffer_at(buffer, at - 1) == '\r'))
                    {
                        if (!list_push(lines, line))
                        {
                            set_error("buffer_long_lines: the room for line %u was refused", line);
                            return false; // what was pushed before it is kept, and `pushed` counts it
                        }
                        (*pushed)++;
                    }
                    line++;
                    line_begin = at + 1;
                }
                position += piece.length;
            }
            if (buffer.length - line_begin > length) // the last line, which no feed ends
            {
                if (!list_push(lines, line))
                {
                    set_error("buffer_long_lines: the room for line %u was refused", line);
                    return false;
                }
                (*pushed)++;
            }
            return true;
        }

        string_t buffer_line(const buffer_t &buffer, uint32_t line, allocator_t *allocator)
        {
            uint32_t begin = buffer_line_offset(buffer, line);
            uint32_t end = line + 1 < buffer.lines ? buffer_line_offset(buffer, line + 1) : buffer.length;
            if (end > begin && buffer_at(buffer, end - 1) == '\n') // one ending, never two: a stray carriage return inside the text is content
            {
                end--;
            }
            if (end > begin && buffer_at(buffer, end - 1) == '\r')
            {
                end--;
            }
            return buffer_text(buffer, begin, end, allocator);
        }

        bool buffer_normalise(buffer_t *buffer, line_ending_t ending)
        {
            if (!buffer || !buffer->allocator)
            {
                return true;
            }
            // What the text will be, counted before anything is made: \r\n adds a byte per line,
            // which can carry a text inside the limit past it.
            uint64_t returns = 0;
            uint64_t feeds = 0;
            buffer_cursor_t counting = buffer_chunks(*buffer, 0, buffer->length);
            string_t chunk = {};
            while (buffer_next_chunk(&counting, &chunk))
            {
                const char *end = chunk.data + chunk.length;
                for (const char *at = (const char *)memchr(chunk.data, '\r', chunk.length); at; at = (const char *)memchr(at + 1, '\r', (size_t)(end - at - 1)))
                {
                    returns++;
                }
                for (const char *at = (const char *)memchr(chunk.data, '\n', chunk.length); at; at = (const char *)memchr(at + 1, '\n', (size_t)(end - at - 1)))
                {
                    feeds++;
                }
            }
            uint64_t rewritten_length = (uint64_t)buffer->length - returns + (ending == line_ending_t::carriage_return_line_feed ? feeds : 0);
            if (!_text_room(0, 0, 0, rewritten_length))
            {
                set_error("buffer_normalise: its endings would carry the text past BUFFER_MAXIMUM_LENGTH");
                return false;
            }
            // **One copy, written from the pieces where they lie** - not the text read
            // out, rewritten into a list and copied again by a set, three of a whole file at once -
            // and the copy is the new original, the set's build over it. A refusal of either leaves
            // the buffer as it was.
            buffer_t fresh = {};
            fresh.allocator = buffer->allocator; // its own, not the temporary arena: a whole file goes through here
            if (rewritten_length)
            {
                char *bytes = allocate_array<char>(fresh.allocator, (size_t)rewritten_length + 1);
                if (!bytes)
                {
                    set_error("buffer_normalise: the room for the rewritten text of %llu bytes was refused", (unsigned long long)rewritten_length);
                    return false;
                }
                uint32_t written = 0;
                buffer_cursor_t rewriting = buffer_chunks(*buffer, 0, buffer->length);
                while (buffer_next_chunk(&rewriting, &chunk))
                {
                    for (uint32_t index = 0; index < chunk.length; index++)
                    {
                        char character = chunk.data[index];
                        if (character == '\r')
                        {
                            continue; // every ending is written from its line feed
                        }
                        if (character == '\n' && ending == line_ending_t::carriage_return_line_feed)
                        {
                            bytes[written++] = '\r';
                        }
                        bytes[written++] = character;
                    }
                }
                PYCO_ASSERT(written == rewritten_length); // the count above is the text's
                bytes[written] = 0;
                fresh.original = {bytes, written};
                fresh.owns_original = true;
            }
            if (!_buffer_build(&fresh, "buffer_normalise"))
            {
                if (fresh.owns_original)
                {
                    free(fresh.allocator, (void *)fresh.original.data, fresh.original.length + 1);
                }
                return false;
            }
            _buffer_take(buffer, &fresh, ending);
            return true;
        }

        // ---- find ---------------------------------------------------------------------------

        // **The rules, once**: what `buffer_find` and `find` over a plain string both ask, so the two answer alike for the
        // same bytes. Only the walk is each one's own - chunks of a piece table, one span.
        static char _fold(char character) { return character >= 'A' && character <= 'Z' ? (char)(character - 'A' + 'a') : character; }

        // A byte a whole word may not have beside it: an ASCII word character, or any byte of a sequence outside ASCII -
        // a letter there, for this purpose.
        static bool _word_byte_value(char character)
        {
            if ((unsigned char)character >= 0x80)
            {
                return true;
            }
            return _is_word_character((uint32_t)(unsigned char)character);
        }

        // Where a match may start: forward, [from, last + 1); backwards, [0, from) with the last match kept. `last` is the
        // last start a match still fits from - the text's end, or `to` where a match must end at or before it. Worked in 64
        // bits: a `from` or a `to` is the caller's number. False when no match can fit at all.
        static bool _find_window(uint32_t length, uint32_t needle_length, uint32_t from, const find_options_t &options, uint32_t *begin, uint32_t *end)
        {
            if (!needle_length || needle_length > length)
            {
                return false;
            }
            uint64_t last = (uint64_t)length - needle_length;
            if (options.to)
            {
                // A match must end at or before `to`: the caller's bound on the work, so a query that occurs nowhere costs
                // one budget's worth of the file per frame rather than the whole of it.
                if (options.to < needle_length)
                {
                    return false;
                }
                last = minimum(last, (uint64_t)options.to - needle_length);
            }
            uint64_t stop = last + 1;
            uint64_t at = minimum((uint64_t)from, stop);
            if (options.starts_before)
            {
                stop = minimum(stop, (uint64_t)options.starts_before); // a match must begin before it
                at = minimum(at, stop);
            }
            *begin = options.backwards ? 0u : (uint32_t)at;
            *end = options.backwards ? (uint32_t)at : (uint32_t)stop;
            return true;
        }

        static bool _word_byte(const buffer_t &buffer, uint32_t offset) { return offset < buffer.length && _word_byte_value(buffer_at(buffer, offset)); }

        static bool _matches_at(const buffer_t &buffer, string_t needle, uint32_t at, const find_options_t &options)
        {
            if (at + needle.length > buffer.length)
            {
                return false;
            }
            buffer_cursor_t cursor = buffer_chunks(buffer, at, at + needle.length); // compared where it lies: a search allocates nothing
            string_t chunk = {};
            uint32_t matched = 0;
            while (buffer_next_chunk(&cursor, &chunk))
            {
                for (uint32_t index = 0; index < chunk.length; index++)
                {
                    char left = options.ignore_case ? _fold(chunk.data[index]) : chunk.data[index];
                    char right = options.ignore_case ? _fold(needle.data[matched]) : needle.data[matched];
                    if (left != right)
                    {
                        return false;
                    }
                    matched++;
                }
            }
            if (matched != needle.length)
            {
                return false;
            }
            if (options.whole_word)
            {
                if (at > 0 && _word_byte(buffer, at - 1))
                {
                    return false;
                }
                if (_word_byte(buffer, at + needle.length))
                {
                    return false;
                }
            }
            return true;
        }

        // **How common a byte is in code and prose**, a rank of our own written from byte classes - higher, more common: the
        // white space, then the commonest lowercase letters, code's punctuation, digits, the rarer lowercase letters,
        // uppercase, other punctuation, bytes past 0x7f, controls. A letter folded for `ignore_case` ranks as its lowercase,
        // its two cases being scanned for together.
        static uint32_t _byte_commonness(uint8_t byte, bool ignore_case)
        {
            if (ignore_case && byte >= 'A' && byte <= 'Z')
            {
                byte = (uint8_t)(byte - 'A' + 'a');
            }
            if (byte == ' ' || byte == '\t' || byte == '\n' || byte == '\r')
            {
                return 100;
            }
            if (byte >= 'a' && byte <= 'z')
            {
                const char *often = "etaoinsr";
                const char *seldom = "vkxjqz";
                return strchr(often, byte) ? 90 : (strchr(seldom, byte) ? 50 : 80);
            }
            if (strchr("_();,.=\"'{}-/*:", byte) && byte)
            {
                return 70;
            }
            if (byte >= '0' && byte <= '9')
            {
                return 60;
            }
            if (byte >= 'A' && byte <= 'Z')
            {
                return 40;
            }
            if (byte >= 0x80)
            {
                return 20;
            }
            return byte < 0x20 || byte == 0x7f ? 10 : 30;
        }

        // **The skip**, find's and buffer_find's alike: the needle's rarest byte by the rank above, at `skip` within it - the
        // earliest of the rarest - and the bytes `_scan_bytes` looks for: it twice, or a letter's two cases under
        // `ignore_case`. The needle has a byte: the window refuses an empty one first.
        static void _find_skip(string_t needle, bool ignore_case, uint32_t *skip, uint8_t *first, uint8_t *second)
        {
            *skip = 0;
            uint32_t rarest = UINT32_MAX;
            for (uint32_t index = 0; index < needle.length; index++)
            {
                uint32_t commonness = _byte_commonness((uint8_t)needle.data[index], ignore_case);
                if (commonness < rarest)
                {
                    rarest = commonness;
                    *skip = index;
                }
            }
            *first = (uint8_t)needle.data[*skip];
            *second = *first;
            if (ignore_case && ((*first >= 'a' && *first <= 'z') || (*first >= 'A' && *first <= 'Z')))
            {
                *first = (uint8_t)_fold((char)*first);
                *second = (uint8_t)(*first - 'a' + 'A');
            }
        }

        bool buffer_find(const buffer_t &buffer, string_t needle, uint32_t from, const find_options_t &options, uint32_t *at)
        {
            // Backwards is the same forward scan remembering the last match before `from`: a piece
            // table walks forward cheaply and a search backwards from the end of a large file is
            // rare enough not to earn a second walk.
            uint32_t begin = 0;
            uint32_t end = 0;
            if (!needle.data || !_find_window(buffer.length, needle.length, from, options, &begin, &end))
            {
                return false;
            }
            // `find`'s skip, a chunk at a time: the skip byte's places [begin + skip, end + skip) walked chunk by chunk
            // where they lie, each chunk scanned by `_scan_bytes` within itself, each hit's candidate checked whole by
            // `_matches_at`. The window keeps end + skip within the buffer, so no chunk is read past it.
            uint32_t skip = 0;
            uint8_t first = 0;
            uint8_t second = 0;
            _find_skip(needle, options.ignore_case, &skip, &first, &second);
            uint32_t found = 0;
            bool any = false;
            buffer_cursor_t cursor = buffer_chunks(buffer, begin + skip, end + skip);
            string_t chunk = {};
            uint32_t position = begin + skip; // the chunk's first byte's offset in the buffer
            while (buffer_next_chunk(&cursor, &chunk))
            {
                for (uint32_t within = 0; within < chunk.length;)
                {
                    uint32_t hit = _scan_bytes(chunk, within, chunk.length, first, second);
                    if (hit >= chunk.length)
                    {
                        break;
                    }
                    within = hit + 1;
                    uint32_t candidate = position + hit - skip;
                    if (!_matches_at(buffer, needle, candidate, options))
                    {
                        continue;
                    }
                    if (!options.backwards)
                    {
                        if (at)
                        {
                            *at = candidate;
                        }
                        return true;
                    }
                    found = candidate;
                    any = true;
                }
                position += chunk.length;
            }
            if (any && at)
            {
                *at = found;
            }
            return any;
        }

        // The needle at `at` of a span, by the rules above: `at + needle.length` is inside the span, as the window says.
        static bool _span_matches(string_t text, string_t needle, uint32_t at, const find_options_t &options)
        {
            for (uint32_t index = 0; index < needle.length; index++)
            {
                char left = options.ignore_case ? _fold(text.data[at + index]) : text.data[at + index];
                char right = options.ignore_case ? _fold(needle.data[index]) : needle.data[index];
                if (left != right)
                {
                    return false;
                }
            }
            if (options.whole_word)
            {
                if (at > 0 && _word_byte_value(text.data[at - 1]))
                {
                    return false;
                }
                uint32_t after = at + needle.length;
                if (after < text.length && _word_byte_value(text.data[after]))
                {
                    return false;
                }
            }
            return true;
        }

        bool find(string_t text, string_t needle, uint32_t from, const find_options_t &options, uint32_t *at)
        {
            uint32_t begin = 0;
            uint32_t end = 0;
            if (!text.data || !needle.data || !_find_window(text.length, needle.length, from, options, &begin, &end))
            {
                return false;
            }
            // **The skip**: candidates [begin, end) are found through the needle's rarest byte, at `skip` within it -
            // `_scan_bytes` over [begin + skip, end + skip), its two cases where folded - and each is then checked whole by
            // the rules above. The window keeps end + needle.length - 1 within the text (and `to`) and skip is under
            // needle.length, so the scan's span ends inside the text: no byte past it is read.
            uint32_t skip = 0;
            uint8_t first = 0;
            uint8_t second = 0;
            _find_skip(needle, options.ignore_case, &skip, &first, &second);
            uint32_t found = 0;
            bool any = false;
            uint32_t scan_end = end + skip;
            for (uint32_t position = begin + skip; position < scan_end;)
            {
                uint32_t hit = _scan_bytes(text, position, scan_end, first, second);
                if (hit >= scan_end)
                {
                    break;
                }
                uint32_t candidate = hit - skip;
                position = hit + 1;
                if (!_span_matches(text, needle, candidate, options))
                {
                    continue;
                }
                if (!options.backwards)
                {
                    if (at)
                    {
                        *at = candidate;
                    }
                    return true;
                }
                found = candidate; // backwards: the last before `from`, as buffer_find keeps it
                any = true;
            }
            if (any && at)
            {
                *at = found;
            }
            return any;
        }
    } // namespace text
} // namespace pyco
