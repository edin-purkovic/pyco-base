// pyco_base/src/diagram/vpsc.cpp - variable placement with separation constraints:
// the least weighted movement of a set of positions on one axis that holds every
// `right >= left + gap`. Dwyer, Marriott and Stuckey's VPSC ("Fast Node Overlap Removal", Graph
// Drawing 2005, LNCS 3843): blocks of variables held together by active constraints, each block at
// the weighted mean of where its variables want to be; `satisfy` merges blocks over the violated
// constraints in a topological order (the paper's satisfy_VPSC and merge_block, its figure 1), and
// `refine` splits a block at an active constraint whose Lagrange multiplier says its two sides would
// rather part, until none would (its solve_VPSC and comp_dfdv, figure 3). The router's nudging
// solves it per axis; the separation per axis too.
//
// This file's own: a scan for the least slack where the paper keeps priority queues, every choice by
// index, the fixed variables and the reference below. It was compared with libvpsc, the authors'
// implementation, and keeps three of its conventions where the paper says otherwise or nothing: the
// gradient's factor 2, a merge of two blocks of one size going into the right one, and a split
// chosen per block against a tolerance rather than at the least multiplier of all.
//
// **A variable of infinite weight is fixed.** It is solved at a great finite weight, which is what
// decides the constraints that hold - an infinite one leaves a block holding two with no multiplier
// to part them by - and every block holding one is then stood where its first one says. A fixed
// variable of a great finite weight moves by the pull on it over its weight, and so does everything
// held against it: one ulp of a wall's place would be a jog in a wire.
//
// **Where a variable is answered**: one that ends alone in its block - held by no constraint - at
// its desired place, to the bit; a fixed one where its block stands it, which is its desired place
// up to the reference's rounding where the fixed ones in its block agree, and elsewhere where they
// clash. That place is the clash's signal - the router's walls read it, at a hair of their own
// scale - so it is the answer and not a fault: a solver that answered every fixed variable at its
// desired place would hide that two of them disagree.
//
// **It is solved from a reference of the problem's own** - its first variable's place - so its
// sums are as large as its spread and not as its places: a problem far out is solved as it is near the
// origin, a wall's great weight times a place 2^36 grids out being past what float64 holds.
//
// **Every choice is by index** - the most violated constraint, the most negative multiplier, the
// order variables are visited in - so a caller that orders its variables and constraints by
// geometry has an answer that follows the geometry alone.

#include "internal.h"

namespace pyco
{
    namespace diagram
    {
        static constexpr float64_t _VPSC_SLACK = 1e-9;     // a constraint violated by less is met
        static constexpr float64_t _VPSC_LAGRANGE = -1e-7; // a multiplier under this splits its block
        static constexpr float64_t _VPSC_UNMET = -1e-6;    // the last check's tolerance
        static constexpr uint32_t _VPSC_NONE = 0xffffffffu;
        static constexpr float64_t _VPSC_FIXED_WEIGHT = 1e12; // a fixed variable's weight in the solve: what pulls on it moves it by under 1e-9

        static bool _vpsc_fixed(const _vpsc_variable_t &variable)
        {
            return isinf(variable.weight);
        }

        static float64_t _vpsc_weight(const _vpsc_variable_t &variable)
        {
            return _vpsc_fixed(variable) ? _VPSC_FIXED_WEIGHT : variable.weight;
        }

        // A block's variables are a list threaded through `next`, so a merge splices and a split
        // walks, and no block allocates.
        struct _vpsc_block_t
        {
            uint32_t head, tail, size;
            float64_t weighted; // the sum of weight * (desired - offset)
            float64_t weight;
            float64_t position;
            bool deleted;
        };

        struct _vpsc_t
        {
            allocator_t *allocator;
            const _vpsc_variable_t *variables;
            uint32_t variable_count;
            const _vpsc_constraint_t *constraints;
            uint32_t constraint_count;
            uint32_t *block_of;
            uint32_t *next; // the next variable of its block
            float64_t *offset;
            bool *active;
            float64_t *lagrange;
            // each variable's constraints in and out, as offsets into one array a direction
            uint32_t *in_first;
            uint32_t *in_list;
            uint32_t *out_first;
            uint32_t *out_list;
            list_t<_vpsc_block_t> blocks;
            float64_t reference; // where the problem is solved from: every place less it, and the answer plus it
            // refine's: a block touched - made, or merged into - since its multipliers were last walked,
            // and those blocks least index first. A block nothing touched has the multipliers it had, so
            // refine walks the touched ones alone and picks what a walk of every block would
            list_t<bool> dirty;
            list_t<uint32_t> heap;
            bool refining;
            bool refused; // a room was refused: nothing more is made, and the solve answers false
        };

        static void _vpsc_touch(_vpsc_t *solver, uint32_t block)
        {
            if (!solver->refining || solver->dirty.data[block])
            {
                return;
            }
            if (!list_reserve_more(&solver->heap, 1)) // the room before the sift writes at the end
            {
                solver->refused = true;
                return;
            }
            solver->dirty.data[block] = true;
            uint32_t at = solver->heap.length;
            list_push_reserved(&solver->heap) = block;
            while (at > 0 && solver->heap.data[(at - 1) / 2] > block)
            {
                solver->heap.data[at] = solver->heap.data[(at - 1) / 2];
                at = (at - 1) / 2;
            }
            solver->heap.data[at] = block;
        }

        // The touched block of least index, taken off the heap and made clean.
        static uint32_t _vpsc_untouch(_vpsc_t *solver)
        {
            list_t<uint32_t> *heap = &solver->heap;
            uint32_t least = heap->data[0];
            uint32_t last = heap->data[--heap->length];
            uint32_t at = 0;
            for (;;)
            {
                uint32_t child = at * 2 + 1;
                if (child >= heap->length)
                {
                    break;
                }
                if (child + 1 < heap->length && heap->data[child + 1] < heap->data[child])
                {
                    child++;
                }
                if (heap->data[child] >= last)
                {
                    break;
                }
                heap->data[at] = heap->data[child];
                at = child;
            }
            if (heap->length)
            {
                heap->data[at] = last;
            }
            solver->dirty.data[least] = false;
            return least;
        }

        // Where a variable wants to be, from the problem's reference.
        static float64_t _vpsc_desired(const _vpsc_t *solver, uint32_t variable)
        {
            return solver->variables[variable].desired - solver->reference;
        }

        static float64_t _vpsc_position(const _vpsc_t *solver, uint32_t variable)
        {
            return solver->blocks.data[solver->block_of[variable]].position + solver->offset[variable];
        }

        static float64_t _vpsc_slack(const _vpsc_t *solver, uint32_t constraint)
        {
            const _vpsc_constraint_t &c = solver->constraints[constraint];
            return _vpsc_position(solver, c.right) - _vpsc_position(solver, c.left) - c.gap;
        }

        // A block made of `variables`, at the weighted mean of where they want to be. `blocks` and `dirty` are read by
        // one index, and the variables' `block_of` names it: **their room is its callers'** - the
        // solve reserves one a variable before the first, and a split two before it gives its block up - so the pushes
        // here are into room had, and a push past it traps.
        static uint32_t _vpsc_block(_vpsc_t *solver, const uint32_t *variables, uint32_t count)
        {
            _vpsc_block_t block = {};
            block.head = _VPSC_NONE;
            block.tail = _VPSC_NONE;
            uint32_t made = solver->blocks.length;
            for (uint32_t index = 0; index < count; index++)
            {
                uint32_t variable = variables[index];
                const _vpsc_variable_t &v = solver->variables[variable];
                solver->next[variable] = _VPSC_NONE;
                if (block.tail == _VPSC_NONE)
                {
                    block.head = variable;
                }
                else
                {
                    solver->next[block.tail] = variable;
                }
                block.tail = variable;
                block.size++;
                block.weighted += _vpsc_weight(v) * (_vpsc_desired(solver, variable) - solver->offset[variable]);
                block.weight += _vpsc_weight(v);
                solver->block_of[variable] = made;
            }
            block.position = block.weighted / block.weight;
            list_push_reserved(&solver->blocks) = block;
            list_push_reserved(&solver->dirty) = false;
            _vpsc_touch(solver, made);
            return made;
        }

        static void _vpsc_block_free(_vpsc_t *solver, uint32_t block)
        {
            solver->blocks.data[block].deleted = true;
        }

        // The smaller of the constraint's two blocks moved onto the larger so that the constraint
        // is tight, and made active; the merged block at its weighted mean. The block it is in now.
        static uint32_t _vpsc_merge(_vpsc_t *solver, uint32_t constraint)
        {
            const _vpsc_constraint_t &c = solver->constraints[constraint];
            uint32_t left = solver->block_of[c.left];
            uint32_t right = solver->block_of[c.right];
            uint32_t into = right;
            uint32_t from = left;
            float64_t shift = solver->offset[c.right] - c.gap - solver->offset[c.left];
            if (solver->blocks.data[left].size > solver->blocks.data[right].size)
            {
                into = left;
                from = right;
                shift = solver->offset[c.left] + c.gap - solver->offset[c.right];
            }
            _vpsc_block_t *target = &solver->blocks.data[into];
            _vpsc_block_t *source = &solver->blocks.data[from];
            for (uint32_t variable = source->head; variable != _VPSC_NONE; variable = solver->next[variable])
            {
                solver->offset[variable] += shift;
                solver->block_of[variable] = into;
            }
            solver->next[target->tail] = source->head;
            target->tail = source->tail;
            target->size += source->size;
            target->weighted += source->weighted - shift * source->weight;
            target->weight += source->weight;
            target->position = target->weighted / target->weight;
            solver->active[constraint] = true;
            _vpsc_block_free(solver, from);
            _vpsc_touch(solver, into);
            return into;
        }

        // The inactive constraint coming into the block from another with the least slack.
        static uint32_t _vpsc_least_in(const _vpsc_t *solver, uint32_t block)
        {
            uint32_t best = _VPSC_NONE;
            float64_t best_slack = 0.0;
            const _vpsc_block_t &b = solver->blocks.data[block];
            for (uint32_t variable = b.head; variable != _VPSC_NONE; variable = solver->next[variable])
            {
                for (uint32_t at = solver->in_first[variable]; at < solver->in_first[variable + 1]; at++)
                {
                    uint32_t constraint = solver->in_list[at];
                    if (solver->active[constraint] || solver->block_of[solver->constraints[constraint].left] == block)
                    {
                        continue;
                    }
                    float64_t slack = _vpsc_slack(solver, constraint);
                    if (best == _VPSC_NONE || slack < best_slack || (slack == best_slack && constraint < best))
                    {
                        best = constraint;
                        best_slack = slack;
                    }
                }
            }
            return best;
        }

        static uint32_t _vpsc_least_out(const _vpsc_t *solver, uint32_t block)
        {
            uint32_t best = _VPSC_NONE;
            float64_t best_slack = 0.0;
            const _vpsc_block_t &b = solver->blocks.data[block];
            for (uint32_t variable = b.head; variable != _VPSC_NONE; variable = solver->next[variable])
            {
                for (uint32_t at = solver->out_first[variable]; at < solver->out_first[variable + 1]; at++)
                {
                    uint32_t constraint = solver->out_list[at];
                    if (solver->active[constraint] || solver->block_of[solver->constraints[constraint].right] == block)
                    {
                        continue;
                    }
                    float64_t slack = _vpsc_slack(solver, constraint);
                    if (best == _VPSC_NONE || slack < best_slack || (slack == best_slack && constraint < best))
                    {
                        best = constraint;
                        best_slack = slack;
                    }
                }
            }
            return best;
        }

        static uint32_t _vpsc_merge_left(_vpsc_t *solver, uint32_t block)
        {
            for (;;)
            {
                uint32_t constraint = _vpsc_least_in(solver, block);
                if (constraint == _VPSC_NONE || _vpsc_slack(solver, constraint) >= -_VPSC_SLACK)
                {
                    return block;
                }
                block = _vpsc_merge(solver, constraint);
            }
        }

        static uint32_t _vpsc_merge_right(_vpsc_t *solver, uint32_t block)
        {
            for (;;)
            {
                uint32_t constraint = _vpsc_least_out(solver, block);
                if (constraint == _VPSC_NONE || _vpsc_slack(solver, constraint) >= -_VPSC_SLACK)
                {
                    return block;
                }
                block = _vpsc_merge(solver, constraint);
            }
        }

        // A topological order of the variables by their constraints, each visited from the lowest
        // index first; false for a cycle.
        static bool _vpsc_order(_vpsc_t *solver, list_t<uint32_t> *order)
        {
            uint32_t n = solver->variable_count;
            uint32_t *incoming = allocate_array<uint32_t>(solver->allocator, n ? n : 1);
            // the ready list is kept sorted by a push and a shift: its room first, every variable on it once at most; and
            // the order's, every variable on it once at most, so a short order is a cycle and never a refusal
            list_t<uint32_t> ready = {};
            list_init(&ready, solver->allocator);
            if (!incoming || !list_reserve(&ready, n) || !list_reserve(order, n))
            {
                solver->refused = true;
                free(solver->allocator, incoming, sizeof(uint32_t) * (n ? n : 1));
                list_free(&ready);
                return false;
            }
            for (uint32_t variable = 0; variable < n; variable++)
            {
                incoming[variable] = solver->in_first[variable + 1] - solver->in_first[variable];
            }
            // Kahn's, the ready variables kept sorted by index so the order follows the indices
            for (uint32_t variable = n; variable > 0;)
            {
                variable--;
                if (!incoming[variable])
                {
                    list_push_reserved(&ready) = variable; // descending, so the last is the least
                }
            }
            while (ready.length)
            {
                uint32_t variable = ready.data[--ready.length];
                list_push_reserved(order) = variable;
                for (uint32_t at = solver->out_first[variable]; at < solver->out_first[variable + 1]; at++)
                {
                    uint32_t right = solver->constraints[solver->out_list[at]].right;
                    if (--incoming[right] == 0)
                    {
                        // kept descending
                        uint32_t place = ready.length;
                        list_push_reserved(&ready) = right;
                        while (place > 0 && ready.data[place - 1] < right)
                        {
                            ready.data[place] = ready.data[place - 1];
                            place--;
                        }
                        ready.data[place] = right;
                    }
                }
            }
            list_free(&ready);
            free(solver->allocator, incoming, sizeof(uint32_t) * (n ? n : 1));
            return order->length == n;
        }

        // d f / d position over the active tree of `variable`'s block, entered by `from`; each
        // active constraint's multiplier written on the way.
        static float64_t _vpsc_gradient(_vpsc_t *solver, uint32_t variable, uint32_t from)
        {
            const _vpsc_variable_t &v = solver->variables[variable];
            float64_t gradient = 2.0 * _vpsc_weight(v) * (_vpsc_position(solver, variable) - _vpsc_desired(solver, variable));
            for (uint32_t at = solver->out_first[variable]; at < solver->out_first[variable + 1]; at++)
            {
                uint32_t constraint = solver->out_list[at];
                if (constraint == from || !solver->active[constraint])
                {
                    continue;
                }
                float64_t multiplier = _vpsc_gradient(solver, solver->constraints[constraint].right, constraint);
                solver->lagrange[constraint] = multiplier;
                gradient += multiplier;
            }
            for (uint32_t at = solver->in_first[variable]; at < solver->in_first[variable + 1]; at++)
            {
                uint32_t constraint = solver->in_list[at];
                if (constraint == from || !solver->active[constraint])
                {
                    continue;
                }
                float64_t multiplier = -_vpsc_gradient(solver, solver->constraints[constraint].left, constraint);
                solver->lagrange[constraint] = multiplier;
                gradient -= multiplier;
            }
            return gradient;
        }

        // The variables an active tree reaches from `start` without crossing `cut`.
        static void _vpsc_reach(_vpsc_t *solver, uint32_t start, uint32_t cut, list_t<uint32_t> *out)
        {
            list_t<uint32_t> stack = {};
            list_init(&stack, solver->allocator);
            map_t<uint32_t, bool> seen = {};
            map_init(&seen, solver->allocator);
            // the start too: a side short of it is a side the split would make wrong
            if (!list_push(&stack, start) || !list_push(out, start) || !map_set(&seen, start, true))
            {
                solver->refused = true;
            }
            while (stack.length && !solver->refused)
            {
                uint32_t variable = stack.data[--stack.length];
                for (uint32_t direction = 0; direction < 2 && !solver->refused; direction++)
                {
                    const uint32_t *first = direction ? solver->in_first : solver->out_first;
                    const uint32_t *list = direction ? solver->in_list : solver->out_list;
                    for (uint32_t at = first[variable]; at < first[variable + 1]; at++)
                    {
                        uint32_t constraint = list[at];
                        if (constraint == cut || !solver->active[constraint])
                        {
                            continue;
                        }
                        uint32_t other = direction ? solver->constraints[constraint].left : solver->constraints[constraint].right;
                        if (!map_has(&seen, other))
                        {
                            if (!map_set(&seen, other, true) || !list_push(&stack, other) || !list_push(out, other))
                            {
                                solver->refused = true; // a side short of a variable: the split is not made
                                break;
                            }
                        }
                    }
                }
            }
            map_free(&seen);
            list_free(&stack);
        }

        // The block split at an active constraint whose two sides would part: the left side at its
        // own mean merged left, the right side merged right - the body of the paper's solve_VPSC.
        static void _vpsc_split(_vpsc_t *solver, uint32_t block, uint32_t constraint)
        {
            solver->active[constraint] = false;
            float64_t position = solver->blocks.data[block].position;
            list_t<uint32_t> left = {};
            list_t<uint32_t> right = {};
            list_init(&left, solver->allocator);
            list_init(&right, solver->allocator);
            _vpsc_reach(solver, solver->constraints[constraint].left, constraint, &left);
            _vpsc_reach(solver, solver->constraints[constraint].right, constraint, &right);
            // both blocks' room before the block is given up: refused, the block stands whole and the solve ends
            if (solver->refused || !list_reserve_more(&solver->blocks, 2) || !list_reserve_more(&solver->dirty, 2))
            {
                solver->refused = true;
                solver->active[constraint] = true;
                list_free(&left);
                list_free(&right);
                return;
            }
            _vpsc_block_free(solver, block);
            uint32_t left_block = _vpsc_block(solver, left.data, left.length);
            uint32_t right_block = _vpsc_block(solver, right.data, right.length);
            list_free(&left);
            list_free(&right);
            _vpsc_block_t *r = &solver->blocks.data[right_block];
            r->position = position; // where the block stood, while the left side finds its own place
            r->weighted = position * r->weight;
            _vpsc_merge_left(solver, left_block);
            right_block = solver->block_of[solver->constraints[constraint].right];
            r = &solver->blocks.data[right_block];
            r->weighted = 0.0;
            for (uint32_t variable = r->head; variable != _VPSC_NONE; variable = solver->next[variable])
            {
                r->weighted += _vpsc_weight(solver->variables[variable]) * (_vpsc_desired(solver, variable) - solver->offset[variable]);
            }
            r->position = r->weighted / r->weight;
            _vpsc_merge_right(solver, right_block);
        }

        // The solve over a solver whose arrays were had: satisfy, refine, and the places. False for a cycle, a
        // constraint left unmet, or a room refused - `positions` written only when no room was.
        static bool _vpsc_run(_vpsc_t *solver_pointer, float64_t *positions, list_t<uint32_t> *splits_made, list_t<uint32_t> *order_pointer)
        {
            _vpsc_t &solver = *solver_pointer;
            list_t<uint32_t> &order = *order_pointer;
            allocator_t *allocator = solver.allocator;
            const _vpsc_variable_t *variables = solver.variables;
            const _vpsc_constraint_t *constraints = solver.constraints;
            uint32_t constraint_count = solver.constraint_count;
            uint32_t n = solver.variable_count;
            uint32_t m = constraint_count ? constraint_count : 1;
            memset(solver.offset, 0, sizeof(float64_t) * n);
            memset(solver.active, 0, sizeof(bool) * m);
            memset(solver.lagrange, 0, sizeof(float64_t) * m);
            memset(solver.in_first, 0, sizeof(uint32_t) * (n + 1));
            memset(solver.out_first, 0, sizeof(uint32_t) * (n + 1));
            bool valid = true;
            for (uint32_t constraint = 0; constraint < constraint_count; constraint++)
            {
                const _vpsc_constraint_t &c = constraints[constraint];
                if (c.left >= n || c.right >= n || c.left == c.right)
                {
                    valid = false;
                    break;
                }
                solver.in_first[c.right + 1]++;
                solver.out_first[c.left + 1]++;
            }
            if (valid)
            {
                for (uint32_t variable = 0; variable < n; variable++)
                {
                    solver.in_first[variable + 1] += solver.in_first[variable];
                    solver.out_first[variable + 1] += solver.out_first[variable];
                }
                uint32_t *in_fill = allocate_array<uint32_t>(allocator, n);
                uint32_t *out_fill = allocate_array<uint32_t>(allocator, n);
                if (!in_fill || !out_fill)
                {
                    free(allocator, in_fill, sizeof(uint32_t) * n);
                    free(allocator, out_fill, sizeof(uint32_t) * n);
                    solver.refused = true; // said as refused, not as a problem unmet
                    return false;
                }
                memcpy(in_fill, solver.in_first, sizeof(uint32_t) * n);
                memcpy(out_fill, solver.out_first, sizeof(uint32_t) * n);
                for (uint32_t constraint = 0; constraint < constraint_count; constraint++)
                {
                    solver.in_list[in_fill[constraints[constraint].right]++] = constraint;
                    solver.out_list[out_fill[constraints[constraint].left]++] = constraint;
                }
                free(allocator, in_fill, sizeof(uint32_t) * n);
                free(allocator, out_fill, sizeof(uint32_t) * n);
            }
            for (uint32_t variable = 0; variable < n; variable++)
            {
                _vpsc_block(&solver, &variable, 1); // into the room the solve reserved
            }
            if (valid && !_vpsc_order(&solver, &order))
            {
                valid = false; // a cycle
            }
            if (valid)
            {
                // satisfy: every block, in the order, merged over what it violates coming in
                for (uint32_t index = 0; index < order.length; index++)
                {
                    uint32_t block = solver.block_of[order.data[index]];
                    if (!solver.blocks.data[block].deleted)
                    {
                        _vpsc_merge_left(&solver, block);
                    }
                }
                // refine: split where a multiplier says the two sides would part, until none would
                uint32_t splits = 0;
                // what keeps the loop finite: in exact arithmetic each split lowers the cost and the
                // loop ends, and in floating point a split and the merges after it may make the same
                // block again. Never met: the most a solve took was 29 splits where this allows 1800 -
                // the router's capacity case, its largest channel - and 10 where it allows 672 in the
                // routing fuzz. Met, the constraints still hold, and the answer is the one
                // the splits so far reached
                uint32_t limit = 64 + 8 * (n + constraint_count);
                solver.refining = true;
                for (uint32_t block = 0; block < solver.blocks.length; block++)
                {
                    if (!solver.blocks.data[block].deleted && solver.blocks.data[block].size > 1)
                    {
                        _vpsc_touch(&solver, block);
                    }
                }
                for (;;)
                {
                    // the block of least index with a multiplier that would part it: the touched ones
                    // in index order, every other's walked clean since it was last touched
                    uint32_t split_block = _VPSC_NONE;
                    uint32_t split_at = _VPSC_NONE;
                    while (split_block == _VPSC_NONE && solver.heap.length)
                    {
                        uint32_t block = _vpsc_untouch(&solver);
                        _vpsc_block_t *b = &solver.blocks.data[block];
                        if (b->deleted || b->size < 2)
                        {
                            continue;
                        }
                        // walked from the block's fixed variable where it holds one, so every multiplier is
                        // the sum over a side of free variables alone: from another root a side holding the
                        // fixed one sums its term too, its great weight times its place's rounding - a tenth
                        // or so, where a small push's true multiplier is a ten-thousandth - and that noise
                        // splits the block over a constraint it then leaves unmet
                        uint32_t root = b->head;
                        for (uint32_t variable = b->head; variable != _VPSC_NONE; variable = solver.next[variable])
                        {
                            if (_vpsc_fixed(variables[variable]))
                            {
                                root = variable;
                                break;
                            }
                        }
                        _vpsc_gradient(&solver, root, _VPSC_NONE);
                        float64_t least = 0.0;
                        for (uint32_t variable = b->head; variable != _VPSC_NONE; variable = solver.next[variable])
                        {
                            for (uint32_t at = solver.out_first[variable]; at < solver.out_first[variable + 1]; at++)
                            {
                                uint32_t constraint = solver.out_list[at];
                                if (!solver.active[constraint])
                                {
                                    continue;
                                }
                                float64_t multiplier = solver.lagrange[constraint];
                                if (multiplier < _VPSC_LAGRANGE && (split_at == _VPSC_NONE || multiplier < least || (multiplier == least && constraint < split_at)))
                                {
                                    least = multiplier;
                                    split_at = constraint;
                                }
                            }
                        }
                        if (split_at != _VPSC_NONE)
                        {
                            split_block = block;
                        }
                    }
                    if (split_block == _VPSC_NONE || splits++ > limit || solver.refused)
                    {
                        break;
                    }
                    if (splits_made)
                    {
                        list_push(splits_made, split_at);
                    }
                    _vpsc_split(&solver, split_block, split_at);
                }
            }
            if (solver.refused)
            {
                return false; // every block whole, but the solve was not finished: no places are answered
            }
            // every block holding a fixed variable stood where its first one says
            for (uint32_t block = 0; block < solver.blocks.length; block++)
            {
                _vpsc_block_t *b = &solver.blocks.data[block];
                for (uint32_t variable = b->head; !b->deleted && variable != _VPSC_NONE; variable = solver.next[variable])
                {
                    if (_vpsc_fixed(variables[variable]))
                    {
                        b->position = _vpsc_desired(&solver, variable) - solver.offset[variable];
                        break;
                    }
                }
            }
            // a variable no constraint holds - alone in its block - answered where it wants to be, to the
            // bit: the arithmetic from the reference, (desired - reference) + reference, is not the
            // desired place in float64. Every other where its block stands it
            for (uint32_t variable = 0; variable < n; variable++)
            {
                if (solver.blocks.data[solver.block_of[variable]].size == 1)
                {
                    positions[variable] = variables[variable].desired;
                }
                else
                {
                    positions[variable] = _vpsc_position(&solver, variable) + solver.reference;
                }
            }
            for (uint32_t constraint = 0; valid && constraint < constraint_count; constraint++)
            {
                if (_vpsc_slack(&solver, constraint) < _VPSC_UNMET)
                {
                    valid = false;
                }
            }

            return valid;
        }

        bool _vpsc_solve(allocator_t *allocator, const _vpsc_variable_t *variables, uint32_t variable_count, const _vpsc_constraint_t *constraints, uint32_t constraint_count, float64_t *positions,
                         list_t<uint32_t> *splits_made, bool *refused)
        {
            if (refused)
            {
                *refused = false;
            }
            if (!variable_count)
            {
                return true;
            }
            _vpsc_t solver = {};
            solver.allocator = allocator;
            solver.variables = variables;
            solver.variable_count = variable_count;
            solver.constraints = constraints;
            solver.constraint_count = constraint_count;
            solver.reference = variables[0].desired; // a place of the problem's own, so its sums are as small as its spread
            uint32_t n = variable_count;
            uint32_t m = constraint_count ? constraint_count : 1;
            solver.block_of = allocate_array<uint32_t>(allocator, n);
            solver.next = allocate_array<uint32_t>(allocator, n);
            solver.offset = allocate_array<float64_t>(allocator, n);
            solver.active = allocate_array<bool>(allocator, m);
            solver.lagrange = allocate_array<float64_t>(allocator, m);
            solver.in_first = allocate_array<uint32_t>(allocator, n + 1);
            solver.out_first = allocate_array<uint32_t>(allocator, n + 1);
            solver.in_list = allocate_array<uint32_t>(allocator, m);
            solver.out_list = allocate_array<uint32_t>(allocator, m);
            list_init(&solver.blocks, allocator);
            list_init(&solver.dirty, allocator);
            list_init(&solver.heap, allocator);
            list_t<uint32_t> order = {};
            list_init(&order, allocator); // its room asked by _vpsc_order
            // **Every room asked**: refused, false with nothing written to `positions` - the caller's
            // latch says why
            // - and a block for each variable, which nothing recovers from: a refused room ends the solve, never a second
            // way to the same room
            bool had = solver.block_of && solver.next && solver.offset && solver.active && solver.lagrange && solver.in_first && solver.out_first && solver.in_list && solver.out_list &&
                       list_reserve(&solver.blocks, n) && list_reserve(&solver.dirty, n);
            bool valid = had && _vpsc_run(&solver, positions, splits_made, &order);
            if (refused)
            {
                *refused = !had || solver.refused;
            }
            list_free(&order);
            list_free(&solver.heap);
            list_free(&solver.dirty);
            list_free(&solver.blocks);
            free(allocator, solver.block_of, sizeof(uint32_t) * n);
            free(allocator, solver.next, sizeof(uint32_t) * n);
            free(allocator, solver.offset, sizeof(float64_t) * n);
            free(allocator, solver.active, sizeof(bool) * m);
            free(allocator, solver.lagrange, sizeof(float64_t) * m);
            free(allocator, solver.in_first, sizeof(uint32_t) * (n + 1));
            free(allocator, solver.out_first, sizeof(uint32_t) * (n + 1));
            free(allocator, solver.in_list, sizeof(uint32_t) * m);
            free(allocator, solver.out_list, sizeof(uint32_t) * m);
            return valid;
        }
    } // namespace diagram
} // namespace pyco
