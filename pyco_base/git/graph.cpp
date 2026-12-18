// graph.cpp - which lane each commit of a log sits in, and the edges into, through and out of its row (pyco_git.h, "the
// graph"): git's graph.c in kind, a pure rule over the parents a log gives, page by page with the open lanes carried
// between pages. Bounded: at most GRAPH_COLUMNS lanes, a row's lanes one uint64_t's bits, nothing allocated.

#include "internal.h"
#include <string.h>

namespace pyco
{
    namespace git
    {
        static bool _graph_name(string_t name, uint32_t name_length) { return (name_length == 40 || name_length == 64) && _object_name_valid(name, name_length); }

        static bool _lane_free(const graph_state_t &state, uint32_t lane) { return state.waiting[lane][0] == 0; }

        static bool _lane_waits(const graph_state_t &state, uint32_t lane, string_t name) { return !_lane_free(state, lane) && memcmp(state.waiting[lane], name.data, name.length) == 0 && state.waiting[lane][name.length] == 0; }

        // Every byte of it zero: a state compares by memcmp.
        static void _lane_clear(graph_state_t *state, uint32_t lane) { memset(state->waiting[lane], 0, sizeof(state->waiting[lane])); }

        static void _lane_set(graph_state_t *state, uint32_t lane, string_t name)
        {
            _lane_clear(state, lane);
            memcpy(state->waiting[lane], name.data, name.length);
        }

        static uint64_t _open_lanes(const graph_state_t &state)
        {
            uint64_t open = 0;
            for (uint32_t lane = 0; lane < state.lane_count; lane++)
            {
                open |= _lane_free(state, lane) ? 0 : (1ull << lane);
            }
            return open;
        }

        // The leftmost free lane, or a new one; GRAPH_COLUMNS when every lane is in use.
        static uint32_t _lane_free_or_new(graph_state_t *state)
        {
            for (uint32_t lane = 0; lane < state->lane_count; lane++)
            {
                if (_lane_free(*state, lane))
                {
                    return lane;
                }
            }
            if (state->lane_count < GRAPH_COLUMNS)
            {
                return state->lane_count++;
            }
            return GRAPH_COLUMNS;
        }

        bool graph_rows(const log_commit_t *commits, uint32_t count, uint32_t name_length, graph_state_t *state, graph_row_t *out, uint32_t capacity)
        {
            // All or none: every name held to its form and the room asked before anything is written.
            const char *reason = !state                                   ? "no state"
                                 : count && (!commits || !out)            ? "commits counted and no array"
                                 : capacity < count                       ? "a capacity below the commits: a page's rows are all or none"
                                 : name_length != 40 && name_length != 64 ? "a name length that is no object format's"
                                 : state->lane_count > GRAPH_COLUMNS      ? "a state past GRAPH_COLUMNS"
                                                                          : nullptr;
            for (uint32_t index = 0; !reason && index < count; index++)
            {
                const log_commit_t &commit = commits[index];
                reason = _graph_name(commit.object_name, name_length) ? nullptr : "a commit's name not hex at the repository's length";
                for (uint32_t parent = 0; !reason && parent < commit.parent_count; parent++)
                {
                    reason = commit.parents && _graph_name(commit.parents[parent], name_length) ? nullptr : "a parent's name not hex at the repository's length";
                }
            }
            if (reason)
            {
                set_error("git::graph_rows: %s", reason);
                return false;
            }
            graph_state_t lanes = *state;
            for (uint32_t index = 0; index < count; index++)
            {
                const log_commit_t &commit = commits[index];
                graph_row_t row = {};
                row.above = _open_lanes(lanes);
                for (uint32_t lane = 0; lane < lanes.lane_count; lane++)
                {
                    if (_lane_waits(lanes, lane, commit.object_name))
                    {
                        row.into |= 1ull << lane;
                    }
                }
                row.through = row.above & ~row.into;
                if (row.into)
                {
                    row.column = 0;
                    while (!(row.into & (1ull << row.column)))
                    {
                        row.column++; // the leftmost lane waiting for it
                    }
                    for (uint32_t lane = 0; lane < lanes.lane_count; lane++)
                    {
                        if (row.into & (1ull << lane))
                        {
                            _lane_clear(&lanes, lane); // its children's lanes end here
                        }
                    }
                }
                else
                {
                    row.tip = true;
                    row.column = _lane_free_or_new(&lanes);
                }
                for (uint32_t parent = 0; parent < commit.parent_count; parent++)
                {
                    string_t name = commit.parents[parent];
                    uint32_t waiting = GRAPH_COLUMNS;
                    for (uint32_t lane = 0; lane < lanes.lane_count && waiting == GRAPH_COLUMNS; lane++)
                    {
                        waiting = _lane_waits(lanes, lane, name) ? lane : GRAPH_COLUMNS;
                    }
                    if (waiting != GRAPH_COLUMNS)
                    {
                        row.parents |= 1ull << waiting; // a lane already waits for it: the edge goes there
                        continue;
                    }
                    // The first parent keeps the commit's own lane; another takes a free or a new one.
                    uint32_t lane = parent == 0 && row.column < GRAPH_COLUMNS ? row.column : _lane_free_or_new(&lanes);
                    if (lane == GRAPH_COLUMNS)
                    {
                        row.cut = true; // no lane for it: a stub, and the parent comes as a tip
                        continue;
                    }
                    _lane_set(&lanes, lane, name);
                    row.parents |= 1ull << lane;
                }
                if (commit.cut & LOG_CUT_PARENTS)
                {
                    row.cut = true; // parents past LOG_PARENTS_MAXIMUM were never read: their edges are stubs, and they come as tips
                }
                // Free lanes at the right edge dropped: the graph narrows again.
                while (lanes.lane_count && _lane_free(lanes, lanes.lane_count - 1))
                {
                    lanes.lane_count--;
                }
                row.below = _open_lanes(lanes);
                out[index] = row;
            }
            *state = lanes;
            return true;
        }
    } // namespace git
} // namespace pyco
